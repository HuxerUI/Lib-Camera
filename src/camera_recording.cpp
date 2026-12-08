#include "camera_internal.h"
#include "camera_session.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <numeric>
#include <span>
#include <utility>

#ifndef __EMSCRIPTEN__
#include <condition_variable>
#include <thread>
#endif

#include <huxerui/media_container.h>

#include "camera_recording_frame.h"
#include "camera_recording_audio.h"

#if defined(__ANDROID__)
#include <huxerui/android/external_texture.h>
#elif defined(_WIN32)
#include <huxerui/windows/external_texture.h>
#endif

namespace huxerui::camera::detail {

using namespace huxerui::media;

#if defined(__ANDROID__) || defined(_WIN32)
CodecResult<VideoFrame> AcquireRecordingFrame(const std::shared_ptr<ExternalTexture>& texture, MediaTimestamp pts) {
#if defined(__ANDROID__)
  using Texture = android::GlTexture;
  constexpr auto pixel_format = VideoPixelFormat::Opaque;
#else
  using Texture = windows::D3D11Texture;
  constexpr auto pixel_format = VideoPixelFormat::NV12;
#endif
  const auto* source = dynamic_cast<const Texture*>(texture.get());
  const auto snapshot = source ? source->AcquireFrame() : nullptr;
  if (!snapshot) {
    return CodecResult<VideoFrame>::Failure({CodecErrorCode::Unsupported, "Expected a published GPU video texture."});
  }
  const auto width = static_cast<std::uint32_t>(snapshot->PixelWidth());
  const auto height = static_cast<std::uint32_t>(snapshot->PixelHeight());
  return MakeVideoFrame(texture, {.width = width, .height = height, .visible = {0, 0, width, height},
                                 .pixel_format = pixel_format}, pts);
}
#endif

namespace {

constexpr std::uint32_t recording_timescale = 1'000'000;

struct RecordingFrame {
  RecordingVideoSource source;
  Rect crop;
  PreviewRotation rotation;
};

using OpenMuxer = std::function<MediaMuxer(std::span<const MediaTrack>)>;
using RecordingCompletion = std::function<void(std::shared_ptr<VideoRecording>, CameraResult<void>)>;

CameraError MicrophoneError(const audio::CaptureError& error) {
  auto code = CameraErrorCode::CaptureFailed;
  switch (error.code) {
    case audio::CaptureErrorCode::PermissionRequired: code = CameraErrorCode::PermissionRequired; break;
    case audio::CaptureErrorCode::PermissionDenied: code = CameraErrorCode::PermissionDenied; break;
    case audio::CaptureErrorCode::Unavailable: code = CameraErrorCode::Unavailable; break;
    case audio::CaptureErrorCode::NotReady: code = CameraErrorCode::NotReady; break;
    case audio::CaptureErrorCode::ReaderInUse: code = CameraErrorCode::OperationInProgress; break;
    case audio::CaptureErrorCode::Interrupted:
    case audio::CaptureErrorCode::NoAudio: code = CameraErrorCode::Interrupted; break;
    default: break;
  }
  return {code, "Microphone: " + error.message};
}

template <class T, class E> T Require(Result<T, E> result) {
  if (!result.Succeeded()) {
    auto code = CameraErrorCode::CaptureFailed;
    if constexpr (std::is_same_v<E, CodecError>) {
      if (result.Error().code == CodecErrorCode::Unsupported) code = CameraErrorCode::Unavailable;
    }
    if constexpr (std::is_same_v<E, audio::CaptureError>) throw MicrophoneError(result.Error());
    throw CameraError{code, result.Error().message};
  }
  if constexpr (!std::is_void_v<T>) return std::move(result).Value();
}

VideoRectangle VisibleRectangle(VideoRectangle visible, const Rect& crop) {
  const auto coordinate = [](float value, std::uint32_t size) {
    return static_cast<std::uint32_t>(std::lround(std::clamp(value, 0.0F, 1.0F) * size));
  };
  const auto left = coordinate(crop.x, visible.width);
  const auto top = coordinate(crop.y, visible.height);
  const auto right = coordinate(crop.x + crop.width, visible.width);
  const auto bottom = coordinate(crop.y + crop.height, visible.height);
  if (right <= left || bottom <= top) {
    throw CameraError{CameraErrorCode::ConfigurationFailed, "The recording crop is empty."};
  }
  return {visible.x + left, visible.y + top, right - left, bottom - top};
}

OpenMuxer MakeOutput(File destination) {
  return [destination = std::move(destination)](std::span<const MediaTrack> tracks) {
    auto stream = Require(destination.OpenRandomAccess(FileAccessMode::WriteOnly, FileOpenMode::CreateNew));
    return Require(MediaMuxer::Open(std::move(stream), ContainerFormat::Mp4, tracks));
  };
}

template <class Stream> OpenMuxer MakeOutput(Stream destination) {
  return [stream = std::make_shared<Stream>(std::move(destination))](std::span<const MediaTrack> tracks) {
    constexpr auto layout = std::is_same_v<Stream, OutputStream> ? ContainerLayout::Fragmented : ContainerLayout::Default;
    return Require(MediaMuxer::Open(std::move(*stream), ContainerFormat::Mp4, tracks, {.layout = layout}));
  };
}

struct RecordingTrack {
  std::optional<MediaTrack> description;
  std::optional<ContainerPacket> packet;
  std::optional<AudioEncodeSummary> audio_summary;
  bool drained = false;
  bool ended = false;
};

/// Retains the next packet for each track until the muxer accepts it.
class RecordingMuxer {
public:
  RecordingMuxer(const OpenMuxer& open, bool fragmented, std::size_t track_count)
      : open_(open), fragmented_(fragmented), track_count_(track_count) {}

  RecordingTrack video;
  RecordingTrack audio;
  bool finished = false;

  bool Write(std::atomic<std::int64_t>& duration, bool has_video_lookahead) {
    const std::array tracks{&video, &audio};
    const auto active = std::span(tracks).first(track_count_);
    bool progress = false;
    if (!muxer_) {
      for (const auto* track : active) {
        if (track->drained && !track->packet) {
          throw CameraError{CameraErrorCode::Interrupted, "Recording stopped before both requested tracks had media."};
        }
      }
      if (!video.description || (!video.packet && !has_video_lookahead)) return false;
      if (track_count_ == 2 && (!video.packet || !audio.description || !audio.packet)) return false;
      if (fragmented_ && track_count_ == 2) {
        const auto dts = *audio.packet->dts;
        if (dts.ticks < 0) {
          // Shift both tracks on a grid exactly representable by both MP4 track clocks.
          const auto scale = std::gcd(recording_timescale, dts.timescale);
          offset_ = {static_cast<std::int64_t>(std::ceil(-static_cast<long double>(dts.ticks) * scale / dts.timescale)),
                     scale};
        }
      }
      std::array<MediaTrack, 2> descriptions;
      for (std::size_t index = 0; index < track_count_; ++index) descriptions[index] = *active[index]->description;
      muxer_.emplace(open_(std::span(descriptions).first(track_count_)));
      progress = true;
    }
    for (auto* track : active) {
      if (track->packet) {
        auto packet = *track->packet;
        if (offset_.ticks) {
          packet.pts->ticks += offset_.Rescale(packet.pts->timescale)->ticks;
          packet.dts->ticks += offset_.Rescale(packet.dts->timescale)->ticks;
        }
        if (!Require(muxer_->TryWrite(packet))) {
          if (track == &video) {
            duration.store(track->packet->pts->ticks + track->packet->duration->ticks, std::memory_order_relaxed);
          }
          track->packet.reset();
          progress = true;
        }
      }
      if (track->drained && !track->packet && !track->ended) {
        const auto id = track->description->id;
        if (track->audio_summary && !fragmented_) {
          Require(muxer_->EndTrack(id, track->audio_summary->priming_samples, track->audio_summary->padding_samples));
        } else {
          Require(muxer_->EndTrack(id));
        }
        track->ended = true;
        progress = true;
      }
    }
    if (std::ranges::all_of(active, [](const auto* track) { return track->ended; })) {
      Require(muxer_->Finish());
      finished = true;
    }
    return progress;
  }

private:
  const OpenMuxer& open_;
  const bool fragmented_;
  const std::size_t track_count_;
  std::optional<MediaMuxer> muxer_;
  MediaTimestamp offset_{0, 1};
};

} // namespace

class VideoRecording : public std::enable_shared_from_this<VideoRecording> {
public:
  VideoRecording(OpenMuxer output, bool fragmented, RecordingCompletion complete,
                 std::optional<audio::AudioReader> microphone, std::optional<FrameRateRange> frame_rate)
      : output_(std::move(output)), fragmented_(fragmented), complete_(std::move(complete)),
        microphone_(std::move(microphone)) {
    if (microphone_) timeline_.emplace(RecordingClockNow());
    if (frame_rate && frame_rate->max_fps >= 1.0 && frame_rate->max_fps <= 240.0) {
      // The configured rate is a codec hint. Capture timestamps still determine presentation.
      constexpr std::uint32_t scale = 1'000;
      const auto numerator = static_cast<std::uint32_t>(std::llround(frame_rate->max_fps * scale));
      const auto divisor = std::gcd(numerator, scale);
      frame_rate_numerator_ = numerator / divisor;
      frame_rate_denominator_ = scale / divisor;
    }
    nominal_frame_duration_ = std::chrono::microseconds(
        std::int64_t{recording_timescale} * frame_rate_denominator_ / frame_rate_numerator_);
  }

#ifdef __EMSCRIPTEN__
  void Start(TaskScope scope) {
    recording_tasks_ = std::move(scope);
    recording_tasks_.Launch(RunWeb(shared_from_this()));
  }
#else
  ~VideoRecording() {
    if (!worker_.joinable()) return;
    // The worker retains the recording until finalization, even if its UI owner closes.
    if (worker_.get_id() == std::this_thread::get_id()) worker_.detach();
    else worker_.join();
  }

  void Start() {
    worker_ = std::thread([self = shared_from_this()] {
      self->Complete(self->Run());
    });
  }
#endif

  bool Finished() const noexcept { return finished_; }

  std::chrono::microseconds Duration() const noexcept {
    return std::chrono::microseconds(duration_ticks_.load(std::memory_order_relaxed));
  }

  bool SetPaused(bool paused) {
    std::lock_guard lock(mutex_);
    if (stopping_ || paused_ == paused) return false;
    if (timeline_) {
      try {
        const auto time = RecordingClockNow();
        if (paused) timeline_->Pause(time);
        else timeline_->Resume(time);
      } catch (const CameraError& error) {
        failure_ = error;
        stopping_ = true;
        Signal();
        return false;
      } catch (const std::exception& error) {
        failure_ = CameraError{CameraErrorCode::CaptureFailed, error.what()};
        stopping_ = true;
        Signal();
        return false;
      }
    }
    paused_ = paused;
    if (!paused) ++generation_;
    return true;
  }

  void Stop() noexcept {
    std::lock_guard lock(mutex_);
    if (stopping_) return;
    stopping_ = true;
    if (microphone_) {
      try {
        const auto cutoff = timeline_->Stop(RecordingClockNow());
        audio_cutoff_ = cutoff;
#ifdef __EMSCRIPTEN__
        web_finish_timeout_ = recording_tasks_.Launch(CheckWebAudioCutoff(weak_from_this()));
#else
        audio_finish_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(5);
#endif
        auto result = microphone_->FinishInput(MediaTimestamp{cutoff.count(), capture_timescale});
        if (!result.Succeeded() && result.Error().code == audio::CaptureErrorCode::InvalidArgument) {
          // A paused recording may already have read past its cutoff. The timeline still clips those samples.
          result = microphone_->FinishInput();
        }
        Require(std::move(result));
      } catch (const CameraError& error) {
        failure_ = error;
      } catch (const std::exception& error) {
        failure_ = CameraError{CameraErrorCode::CaptureFailed, error.what()};
      }
    }
    Signal();
  }

  std::optional<RecordingFrameTiming> PrepareFrame(std::chrono::nanoseconds capture_time,
      std::optional<std::chrono::nanoseconds> synchronized_time) {
    std::lock_guard lock(mutex_);
    if (stopping_ || paused_) return {};
    if (microphone_) {
      if (!synchronized_time) {
        failure_ = CameraError{CameraErrorCode::Unavailable, "The camera does not supply a microphone-compatible capture clock."};
        stopping_ = true;
        Signal();
        return {};
      }
      const auto time = timeline_->Map(*synchronized_time);
      if (!time) return {};
      capture_time = *time;
    }

    const auto captured = std::chrono::duration_cast<std::chrono::microseconds>(capture_time);
    auto origin = !timeline_ && !last_video_pts_ ? captured : video_origin_;
    auto pts = captured - origin;
    if (last_video_pts_) {
      if (pts <= *last_video_pts_) return {};
      if (!timeline_ && generation_ != video_generation_) {
        // Limit the sample spanning a pause in a video-only recording to one nominal frame interval.
        pts = std::min(pts, *last_video_pts_ + nominal_frame_duration_);
        origin = captured - pts;
      }
    }
    return RecordingFrameTiming{shared_from_this(), pts, origin, last_video_pts_, generation_};
  }

  void Offer(const PreviewOutput& output, const RecordingFrameTiming& timing) {
    {
      std::lock_guard lock(mutex_);
      // Skip the snapshot when the recorder falls behind and keep preview moving.
      if (!CanQueueFrame(timing)) return;
    }
    try {
      auto frame = Require(AcquireRecordingFrame(output.texture, {timing.pts.count(), recording_timescale}));
      std::lock_guard lock(mutex_);
      if (!CanQueueFrame(timing)) return;
      pending_ = RecordingFrame{std::move(frame), output.crop, output.rotation};
      last_video_pts_ = timing.pts;
      video_origin_ = timing.origin;
      video_generation_ = timing.generation;
      Signal();
    } catch (const CameraError& error) {
      Fail(error, timing);
    } catch (const std::exception& error) {
      Fail({CameraErrorCode::CaptureFailed, error.what()}, timing);
    }
  }

private:
  void Complete(CameraResult<void> result) {
#ifdef __EMSCRIPTEN__
    web_audio_task_.Cancel();
    web_finish_timeout_.Cancel();
#endif
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
      pending_.reset();
      microphone_.reset();
      pending_audio_.reset();
    }
    output_ = {};
    finished_ = true;
    complete_(shared_from_this(), std::move(result));
  }

  bool CanQueueFrame(const RecordingFrameTiming& timing) const {
    return !stopping_ && !paused_ && !pending_ &&
           timing.generation == generation_ && timing.previous_pts == last_video_pts_;
  }

  void Signal() {
#ifdef __EMSCRIPTEN__
    if (auto waiter = std::exchange(web_waiter_, {})) {
      waiter->Complete();
      return;
    }
    ready_ = true;
#else
    ready_ = true;
    work_.notify_one();
#endif
  }

  void NotifyAudioSpace() {
#ifndef __EMSCRIPTEN__
    audio_space_.notify_one();
#endif
  }

  void Wake() {
    std::lock_guard lock(mutex_);
    Signal();
  }

  void Fail(CameraError error, const RecordingFrameTiming& timing) {
    std::lock_guard lock(mutex_);
    if (!CanQueueFrame(timing)) return;
    failure_ = std::move(error);
    stopping_ = true;
    Signal();
  }

  void AcceptMicrophoneBlock(std::optional<audio::CapturedAudio> block) {
    if (!block) {
      if (!audio_cutoff_ || !audio_capture_end_ || *audio_capture_end_ + last_audio_sample_ < *audio_cutoff_) {
        throw CameraError{CameraErrorCode::Interrupted, "The microphone ended before the recording cutoff."};
      }
      audio_eof_ = true;
      Signal();
      return;
    }
    if (block->clock != RecordingCaptureClock()) {
      throw CameraError{CameraErrorCode::ConfigurationFailed, "Recording requires capture-timed PCM on the shared clock."};
    }
    const auto start = block->frame.pts.Rescale(capture_timescale);
    const auto duration = block->frame.Duration().Rescale(capture_timescale);
    if (!start || !duration || start->ticks < 0) {
      throw CameraError{CameraErrorCode::CaptureFailed, "The microphone returned invalid capture timing."};
    }
#ifdef __EMSCRIPTEN__
    if (!audio_capture_end_) {
      using namespace std::chrono_literals;
      const auto age = RecordingClockNow() - std::chrono::nanoseconds(start->ticks);
      // Some browsers expose microphone timestamps in an absolute monotonic epoch instead of page time.
      if (age < -100ms || age > 2s) {
        throw CameraError{CameraErrorCode::Unavailable, "Browser microphone timestamps are outside the page capture clock."};
      }
    }
#endif
    audio_capture_end_ = std::chrono::nanoseconds(start->ticks + duration->ticks);
    last_audio_sample_ = std::chrono::nanoseconds(capture_timescale / block->frame.format.sample_rate + 1);
    pending_audio_ = std::move(block->frame);
    Signal();
  }

#ifndef __EMSCRIPTEN__
  CameraResult<void> Run() {
    try {
      if (microphone_) {
        std::jthread reader([this](std::stop_token stop) { ReadMicrophone(stop); });
        Encode();
        return CameraResult<void>::Success();
      }
      Encode();
      return CameraResult<void>::Success();
    } catch (const CameraError& error) {
      return CameraResult<void>::Failure(error);
    } catch (const std::exception& error) {
      return CameraResult<void>::Failure({CameraErrorCode::CaptureFailed, error.what()});
    }
  }

  void ReadMicrophone(std::stop_token stop) {
    try {
      while (!stop.stop_requested()) {
        auto block = Require(microphone_->Read(stop));
        std::unique_lock lock(mutex_);
        if (!audio_space_.wait(lock, stop, [&] { return !pending_audio_; })) return;
        AcceptMicrophoneBlock(std::move(block));
        if (audio_eof_) return;
      }
    } catch (const CameraError& error) {
      if (!stop.stop_requested()) FailMicrophone(error);
    } catch (const std::exception& error) {
      if (!stop.stop_requested()) FailMicrophone({CameraErrorCode::CaptureFailed, error.what()});
    }
  }
#endif

  void FailMicrophone(CameraError error) {
    std::lock_guard lock(mutex_);
    if (!failure_) failure_ = std::move(error);
    stopping_ = true;
    Signal();
  }

  static ContainerPacket VideoPacket(const EncodedPacket& packet, std::int64_t duration) {
    // H.264 Baseline has no reordered frames, so decode time equals presentation time.
    return {1, packet.data, packet.pts, packet.pts, MediaTimestamp{duration, recording_timescale}, packet.key_frame};
  }

  struct Encoding {
    explicit Encoding(VideoRecording& owner)
        : owner(owner), muxer(owner.output_, owner.fragmented_, owner.microphone_ ? 2 : 1),
          duration(owner.nominal_frame_duration_.count()),
          wakeup([weak = owner.weak_from_this()] { if (auto recording = weak.lock()) recording->Wake(); }) {}

    bool Advance() {
      bool progress = false;
      std::optional<RecordingFrame> queued;
      bool stopping;
      bool audio_eof;
      std::optional<std::int64_t> video_end;
      {
        std::lock_guard lock(owner.mutex_);
        if (owner.failure_) throw *owner.failure_;
        if (!input) queued = std::exchange(owner.pending_, std::nullopt);
        stopping = owner.stopping_;
        audio_eof = owner.audio_eof_;
        if (audio_input.empty() && owner.pending_audio_) {
          owner.timeline_->RetainAudio(*owner.pending_audio_, audio_input);
          owner.pending_audio_.reset();
          owner.NotifyAudioSpace();
          progress = true;
        }
        if (owner.audio_cutoff_) {
          video_end = std::chrono::duration_cast<std::chrono::microseconds>(owner.timeline_->Duration()).count();
        }
      }
      if (queued) {
#if defined(__linux__) && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
        input.emplace(Require(ConvertRecordingFrame(queued->source)));
#else
        input.emplace(std::move(queued->source));
#endif
        if (!encoder) {
          crop = queued->crop;
          rotation = queued->rotation;
        }
      }
      while (encoder && !muxer.video.packet && !muxer.video.drained) {
        auto output = Require(encoder->TryRead());
        if (!output) break;
        progress = true;
        if (auto* format = std::get_if<VideoEncodeFormat>(&*output)) {
          if (encoded_format && *encoded_format != *format) {
            throw CameraError{CameraErrorCode::ConfigurationFailed, "The video encoder changed its output format."};
          }
          if (!encoded_format) {
            muxer.video.description = MediaTrack{.id = 1, .kind = TrackKind::Video, .timescale = recording_timescale,
                .descriptions = {{.codec = format->codec, .framing = PacketFraming::LengthPrefixedNals,
                    .initialization_data = format->initialization_data, .coded_width = format->width,
                    .coded_height = format->height, .visible = VisibleRectangle(format->visible, crop)}},
                .rotation = static_cast<VideoRotation>(rotation)};
            encoded_format = std::move(*format);
          }
        } else if (auto* next = std::get_if<EncodedPacket>(&*output)) {
          if (!encoded_format) throw std::logic_error("The video encoder returned a packet before its format.");
          if (lookahead) {
            // Skipped capture frames extend the previous sample's presentation.
            duration = next->pts.ticks - lookahead->pts.ticks;
            muxer.video.packet = VideoPacket(*lookahead, duration);
          }
          lookahead = std::move(*next);
        } else {
          if (lookahead) {
            if (video_end) duration = std::max<std::int64_t>(1, *video_end - lookahead->pts.ticks);
            muxer.video.packet = VideoPacket(*lookahead, duration);
            lookahead.reset();
          }
          muxer.video.drained = true;
        }
      }
      while (audio_encoder && !muxer.audio.packet && !muxer.audio.drained) {
        auto output = Require(audio_encoder->TryRead());
        if (!output) break;
        progress = true;
        if (auto* format = std::get_if<AudioEncodeFormat>(&*output)) {
          muxer.audio.description = MediaTrack{.id = 2, .kind = TrackKind::Audio, .timescale = format->sample_rate,
              .descriptions = {{.codec = CodecId::Aac, .framing = PacketFraming::CodecPacket,
                  .initialization_data = std::move(format->initialization_data), .sample_rate = format->sample_rate,
                  .channel_count = audio_format->ChannelCount()}}};
        } else if (auto* packet = std::get_if<EncodedPacket>(&*output)) {
          muxer.audio.packet = ContainerPacket{.track_id = 2, .data = std::move(packet->data),
              .pts = packet->pts, .dts = packet->dts.value_or(packet->pts), .duration = packet->duration,
              .sync_sample = packet->key_frame};
        } else if (auto* summary = std::get_if<AudioEncodeSummary>(&*output)) {
          muxer.audio.audio_summary = std::move(*summary);
        } else {
          muxer.audio.drained = true;
        }
      }
      progress |= muxer.Write(owner.duration_ticks_, lookahead.has_value());
      if (muxer.finished) return false;
      if (input) {
        auto& frame = *input;
        if (!encoder) {
          input_format = frame.format;
          encoder.emplace(Require(VideoEncoder::Create({.input = input_format,
              .frame_rate_numerator = owner.frame_rate_numerator_, .frame_rate_denominator = owner.frame_rate_denominator_,
              .profile = H264Profile::Baseline,
              .wakeup = wakeup, .input_storage = frame.Storage()})));
        }
        if (frame.format != input_format) {
          owner.Stop();
          input.reset();
          return true;
        }
        if (Require(encoder->TrySubmit(frame)) == SubmitStatus::Accepted) {
          input.reset();
          progress = true;
        }
      } else if (stopping && !draining) {
        if (!encoder) throw CameraError{CameraErrorCode::Interrupted, "Recording stopped before the first video frame."};
        Require(encoder->Finish());
        draining = true;
        progress = true;
      }
      if (!audio_input.empty()) {
        auto& frame = audio_input.front();
        if (!audio_encoder) {
          audio_format = frame.format;
          audio_encoder.emplace(Require(AudioEncoder::Create({.input = *audio_format, .wakeup = wakeup})));
          next_audio_sample = frame.pts.Rescale(frame.format.sample_rate)->ticks;
        }
        // The first sample keeps its shared-clock offset. AAC then advances on a contiguous sample grid.
        frame.pts = {*next_audio_sample, audio_format->sample_rate};
        if (Require(audio_encoder->TrySubmit(frame)) == SubmitStatus::Accepted) {
          *next_audio_sample += frame.sample_count;
          audio_input.pop_front();
          progress = true;
        }
      } else if (audio_eof && !audio_draining) {
        if (!audio_encoder) {
          throw CameraError{CameraErrorCode::Interrupted, "Recording stopped before the first audio sample."};
        }
        Require(audio_encoder->Finish());
        audio_draining = true;
        progress = true;
      }
      return progress;
    }

    VideoRecording& owner;
    std::optional<AudioEncoder> audio_encoder;
    std::optional<AudioFormat> audio_format;
    std::deque<AudioFrame> audio_input;
    std::optional<std::int64_t> next_audio_sample;
    bool audio_draining = false;
    RecordingMuxer muxer;
    std::optional<VideoEncoder> encoder;
    std::optional<VideoEncodeFormat> encoded_format;
    std::optional<VideoFrame> input;
    std::optional<EncodedPacket> lookahead;
    VideoFormat input_format;
    Rect crop;
    PreviewRotation rotation = PreviewRotation::R0;
    std::int64_t duration;
    bool draining = false;
    std::function<void()> wakeup;
  };

#ifdef __EMSCRIPTEN__
  static Task<void> RunWeb(std::shared_ptr<VideoRecording> recording) {
    try {
      Encoding state(*recording);
      while (!state.muxer.finished) {
        recording->StartWebAudioRead();
        constexpr unsigned max_steps_per_turn = 8;
        unsigned steps = 0;
        while (steps < max_steps_per_turn && state.Advance()) ++steps;
        if (state.muxer.finished) break;
        recording->StartWebAudioRead();
        if (steps == max_steps_per_turn) recording->Wake();
        co_await recording->WaitForWebWork();
      }
    } catch (const CameraError& error) {
      recording->Complete(CameraResult<void>::Failure(error));
      co_return;
    } catch (const std::exception& error) {
      recording->Complete(CameraResult<void>::Failure({CameraErrorCode::CaptureFailed, error.what()}));
      co_return;
    }
    recording->Complete(CameraResult<void>::Success());
  }

  Task<void> WaitForWebWork() {
    return AwaitCallback<void>([weak = weak_from_this()](CallbackCompletion<void> completion) -> std::function<void()> {
      if (auto self = weak.lock()) {
        if (!std::exchange(self->ready_, false)) {
          self->web_waiter_ = std::move(completion);
          return [weak] { if (auto recording = weak.lock()) recording->web_waiter_.reset(); };
        }
      }
      completion.Complete();
      return {};
    });
  }

  void StartWebAudioRead() {
    if (!microphone_ || web_audio_reading_ || pending_audio_ || audio_eof_ || failure_) return;
    web_audio_reading_ = true;
    web_audio_task_ = recording_tasks_.Launch(ReadWebAudio(shared_from_this()));
  }

  static Task<void> ReadWebAudio(std::shared_ptr<VideoRecording> recording) {
    try {
      auto block = Require(co_await recording->microphone_->ReadAsync());
      recording->web_audio_reading_ = false;
      recording->AcceptMicrophoneBlock(std::move(block));
    } catch (const CameraError& error) {
      recording->FailMicrophone(error);
    } catch (const std::exception& error) {
      recording->FailMicrophone({CameraErrorCode::CaptureFailed, error.what()});
    }
  }

  static Task<void> CheckWebAudioCutoff(std::weak_ptr<VideoRecording> weak) {
    co_await Delay(std::chrono::seconds(5));
    if (auto recording = weak.lock(); recording && !recording->audio_eof_) {
      recording->FailMicrophone({CameraErrorCode::Interrupted, "The microphone did not reach the recording cutoff."});
    }
  }
#else
  void Encode() {
    Encoding state(*this);
    while (!state.muxer.finished) {
      {
        std::unique_lock lock(mutex_);
        while (!ready_) {
          if (audio_cutoff_ && !audio_eof_) {
            if (!work_.wait_until(lock, audio_finish_deadline_, [&] { return ready_; })) {
              throw CameraError{CameraErrorCode::Interrupted, "The microphone did not reach the recording cutoff."};
            }
          } else {
            work_.wait(lock, [&] { return ready_; });
          }
        }
        ready_ = false;
      }
      while (state.Advance()) {}
    }
  }
#endif

  OpenMuxer output_;
  const bool fragmented_;
  RecordingCompletion complete_;
  std::mutex mutex_;
#ifndef __EMSCRIPTEN__
  std::condition_variable work_;
#endif
  std::optional<RecordingFrame> pending_;
  std::optional<CameraError> failure_;
  std::optional<audio::AudioReader> microphone_;
  std::optional<RecordingTimeline> timeline_;
#ifndef __EMSCRIPTEN__
  std::condition_variable_any audio_space_;
  std::chrono::steady_clock::time_point audio_finish_deadline_;
#endif
  std::optional<AudioFrame> pending_audio_;
  std::optional<std::chrono::nanoseconds> audio_cutoff_;
  std::optional<std::chrono::nanoseconds> audio_capture_end_;
  std::chrono::nanoseconds last_audio_sample_{};
  bool audio_eof_ = false;
  std::uint64_t generation_ = 0;
  std::optional<std::chrono::microseconds> last_video_pts_;
  std::chrono::microseconds video_origin_{};
  std::uint64_t video_generation_ = 0;
  bool ready_ = false;
  bool stopping_ = false;
  bool paused_ = false;
  std::uint32_t frame_rate_numerator_ = 30;
  std::uint32_t frame_rate_denominator_ = 1;
  std::chrono::microseconds nominal_frame_duration_{};
  std::atomic<std::int64_t> duration_ticks_ = 0;
  std::atomic<bool> finished_ = false;
#ifdef __EMSCRIPTEN__
  TaskScope recording_tasks_;
  TaskHandle web_audio_task_;
  TaskHandle web_finish_timeout_;
  std::optional<CallbackCompletion<void>> web_waiter_;
  bool web_audio_reading_ = false;
#else
  std::thread worker_;
#endif
};

template <class Destination>
Task<CameraResult<void>> RecordVideoTask(std::shared_ptr<CameraSessionData> owner, Destination destination,
                                        std::optional<audio::AudioCaptureSession> microphone) {
  return AwaitCallback<CameraResult<void>>(
      [owner = std::move(owner), destination = std::move(destination), microphone = std::move(microphone)](
          CallbackCompletion<CameraResult<void>> complete) mutable -> std::function<void()> {
        if (owner->closed || !owner->engaged || !owner->frames || owner->status->state != SessionState::Running) {
          complete.Complete(CameraResult<void>::Failure({CameraErrorCode::NotReady, "Start the camera before recording."}));
          return {};
        }
        if (owner->recording && !owner->recording->Finished()) {
          complete.Complete(CameraResult<void>::Failure({CameraErrorCode::OperationInProgress,
                                                          "A video recording is already in progress."}));
          return {};
        }
        try {
          std::optional<audio::AudioReader> reader;
          if (microphone) {
            const auto status = microphone->Status();
            if (status.error) throw MicrophoneError(*status.error);
            reader.emplace(Require(microphone->OpenReader()));
          }
          auto recording = std::make_shared<VideoRecording>(MakeOutput(std::move(destination)),
              std::is_same_v<Destination, OutputStream>,
              [weak = owner->weak_from_this(), scope = owner->tasks, complete](auto finished, auto result) {
                const auto duration = result.Succeeded() ? finished->Duration() : std::chrono::microseconds{};
                // Update shared session state even when the calling task was canceled.
                scope.Post([weak, finished = std::move(finished), duration] {
                  if (auto owner = weak.lock(); owner && owner->recording == finished) {
                    owner->completed_recording_duration = duration;
                    owner->recording.reset();
                    if (owner->frames) owner->frames->SetRecording({});
                    CameraStatus value = owner->status;
                    value.recording_video = false;
                    value.recording_paused = false;
                    owner->status = std::move(value);
                    if (owner->desired.analysis != owner->opened.analysis) owner->Reconcile();
                  }
                });
                complete.Complete(std::move(result));
              }, std::move(reader),
              owner->status->capture_format ? owner->status->capture_format->frame_rate : std::nullopt);
          std::function<void()> cancel = [weak = std::weak_ptr(recording)] {
            if (auto recording = weak.lock()) recording->Stop();
          };
#ifdef __EMSCRIPTEN__
          recording->Start(UseApplicationTaskScope());
#else
          recording->Start();
#endif
          owner->recording = recording;
          owner->frames->SetRecording(recording);
          CameraStatus value = owner->status;
          value.recording_video = true;
          value.recording_paused = false;
          owner->status = std::move(value);
          return cancel;
        } catch (const CameraError& error) {
          complete.Complete(CameraResult<void>::Failure(error));
          return {};
        } catch (const std::exception& error) {
          owner->StopRecording();
          complete.Complete(CameraResult<void>::Failure({CameraErrorCode::CaptureFailed, error.what()}));
          return {};
        }
      });
}

std::optional<RecordingFrameTiming> FramePipeline::PrepareRecordingFrame(std::chrono::nanoseconds capture_time,
    std::optional<std::chrono::nanoseconds> synchronized_time) {
  std::shared_ptr<VideoRecording> recording;
  {
    std::lock_guard lock(mutex_);
    recording = recording_;
  }
  if (recording) return recording->PrepareFrame(capture_time, synchronized_time);
  return {};
}

void FramePipeline::OfferRecordingFrame(const PreviewOutput& output, const RecordingFrameTiming& timing) {
  timing.recording->Offer(output, timing);
}

std::chrono::microseconds CameraSessionData::RecordedDuration() const noexcept {
  if (closed) return {};
  if (recording) return recording->Duration();
  return completed_recording_duration;
}

void CameraSessionData::SetRecordingPaused(bool paused) {
  if (closed || !recording || !recording->SetPaused(paused)) return;
  CameraStatus value = status;
  value.recording_paused = paused;
  status = std::move(value);
}

void CameraSessionData::StopRecording() {
  if (recording) recording->Stop();
  if (status->recording_paused) {
    CameraStatus value = status;
    value.recording_paused = false;
    status = std::move(value);
  }
}

Task<CameraResult<void>> RecordVideo(std::shared_ptr<CameraSessionData> owner, File destination,
                                    std::optional<audio::AudioCaptureSession> microphone) {
  return RecordVideoTask(std::move(owner), std::move(destination), std::move(microphone));
}

Task<CameraResult<void>> RecordVideo(std::shared_ptr<CameraSessionData> owner, RandomAccessStream destination,
                                    std::optional<audio::AudioCaptureSession> microphone) {
  return RecordVideoTask(std::move(owner), std::move(destination), std::move(microphone));
}

Task<CameraResult<void>> RecordVideo(std::shared_ptr<CameraSessionData> owner, OutputStream destination,
                                    std::optional<audio::AudioCaptureSession> microphone) {
  return RecordVideoTask(std::move(owner), std::move(destination), std::move(microphone));
}

} // namespace huxerui::camera::detail
