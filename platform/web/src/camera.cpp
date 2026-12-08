#include "camera_internal.h"
#include "camera_texture_photo.h"

#include <emscripten.h>
#include <emscripten/val.h>
#if defined(__EMSCRIPTEN_PTHREADS__)
#include <emscripten/threading.h>
#endif

#include <map>
#include <utility>

#include <huxerui/web/camera_analysis.h>
#include <huxerui/web/external_texture.h>

namespace huxerui::camera::detail {
namespace {

using emscripten::EM_VAL;
using emscripten::val;

EM_JS(EM_VAL, CreateBrowserCapture, (unsigned id, const char* facing, const char* device_id,
                                     unsigned width, unsigned height, double fps), {
  const state = {stopped: false, stream: null, video: null, callback: null};
  const side = UTF8ToString(facing);
  const device = UTF8ToString(device_id);
  const constraints = {audio: false, video: {}};
  if (side) constraints.video.facingMode = {exact: side};
  if (device) constraints.video.deviceId = {exact: device};
  if (width && height) {
    constraints.video.width = {ideal: width};
    constraints.video.height = {ideal: height};
  }
  if (fps > 0) constraints.video.frameRate = {ideal: fps};

  state.stop = () => {
    if (state.stopped) return;
    state.stopped = true;
    const video = state.video;
    if (video && state.callback !== null) {
      if (video.cancelVideoFrameCallback) video.cancelVideoFrameCallback(state.callback);
      else cancelAnimationFrame(state.callback);
    }
    if (state.stream) state.stream.getTracks().forEach(track => track.stop());
    if (video) {
      video.pause();
      video.srcObject = null;
    }
  };

  Promise.resolve().then(async () => {
    if (!globalThis.isSecureContext || !navigator.mediaDevices?.getUserMedia || typeof VideoFrame !== "function")
      throw new DOMException("The browser has no supported camera frame path.", "NotSupportedError");
    if (state.stopped) return;
    const stream = await navigator.mediaDevices.getUserMedia(constraints);
    if (state.stopped) {
      stream.getTracks().forEach(track => track.stop());
      return;
    }
    state.stream = stream;
    const track = stream.getVideoTracks()[0];
    if (!track) throw new DOMException("The browser returned no camera track.", "NotFoundError");
    track.addEventListener("ended", () => {
      if (!state.stopped) Module._huxerui_camera_web_error(id, Emval.toHandle("DeviceDisconnected"));
    }, {once: true});
    const settings = track.getSettings();
    const actualFacing = settings.facingMode ?? (navigator.mediaDevices.getSupportedConstraints().facingMode ? side : "");
    let last = -1;
    let canvas = null;
    const readPixels = (frame, destination) => {
      try {
        if (!canvas) canvas = document.createElement("canvas");
        if (canvas.width !== frame.displayWidth) canvas.width = frame.displayWidth;
        if (canvas.height !== frame.displayHeight) canvas.height = frame.displayHeight;
        const context = canvas.getContext("2d", {willReadFrequently: true});
        if (!context) return false;
        context.drawImage(frame, 0, 0, canvas.width, canvas.height);
        destination.set(context.getImageData(0, 0, canvas.width, canvas.height).data);
        return true;
      } catch (_) {
        return false;
      }
    };

    const video = document.createElement("video");
    state.video = video;
    video.muted = true;
    video.playsInline = true;
    video.srcObject = stream;
    await video.play();

    const schedule = () => {
      if (state.stopped) return;
      state.callback = video.requestVideoFrameCallback ? video.requestVideoFrameCallback(next) : requestAnimationFrame(next);
    };
    const next = (now, metadata) => {
      if (state.stopped) return;
      try {
        const timestamp = metadata?.mediaTime ?? video.currentTime;
        if (video.videoWidth && video.videoHeight && timestamp !== last) {
          last = timestamp;
          const frame = new VideoFrame(video, {timestamp: Math.round(timestamp * 1e6)});
          try {
            // captureTime is relative to the page clock. mediaTime belongs to this video element.
            const captureTime = Number.isFinite(metadata?.captureTime) ? metadata.captureTime : -1;
            Module._huxerui_camera_web_sample(id, Emval.toHandle(frame), Emval.toHandle(readPixels),
                settings.frameRate || 0, Emval.toHandle(settings.deviceId || ""), Emval.toHandle(actualFacing), captureTime);
          } finally {
            frame.close();
          }
        }
        schedule();
      } catch (error) {
        if (!state.stopped) Module._huxerui_camera_web_error(id, Emval.toHandle(error.name || "CaptureFailed"));
      }
    };
    schedule();
  }).catch(error => {
    if (!state.stopped) Module._huxerui_camera_web_error(id, Emval.toHandle(error.name || "CaptureFailed"));
  });
  return Emval.toHandle(state);
});

EM_JS(void, EnumerateBrowserCameras, (unsigned id), {
  Promise.resolve().then(() => navigator.mediaDevices?.enumerateDevices?.() || []).then(devices => {
    const cameras = devices.filter(device => device.kind === "videoinput" && device.deviceId)
        .map(device => [device.deviceId, device.label || "Camera"]);
    Module._huxerui_camera_web_devices(id, Emval.toHandle(cameras));
  }, () => Module._huxerui_camera_web_devices(id, Emval.toHandle(null)));
});

EM_JS(void, AwaitBrowserAnalysis, (unsigned id, EM_VAL queue), {
  Promise.resolve().then(() => Emval.toValue(queue).onSubmittedWorkDone()).then(
      () => Module._huxerui_camera_web_gpu_complete(id, 1),
      () => Module._huxerui_camera_web_gpu_complete(id, 0));
});

EM_JS(int, EncodeBrowserAnalysis, (EM_VAL queue, EM_VAL buffer), {
  try {
    Emval.toValue(queue).submit([Emval.toValue(buffer)]);
    return 1;
  } catch (_) {
    return 0;
  }
});

EM_JS(EM_VAL, CloneBrowserAnalysisFrame, (EM_VAL frame), {
  try {
    return Emval.toHandle(Emval.toValue(frame).clone());
  } catch (_) {
    return Emval.toHandle(null);
  }
});

EM_JS(EM_VAL, CreateBrowserExternalTexture, (EM_VAL device, EM_VAL frame), {
  try {
    return Emval.toHandle(Emval.toValue(device).importExternalTexture({source: Emval.toValue(frame)}));
  } catch (_) {
    return Emval.toHandle(null);
  }
});

constexpr std::uint64_t stream_id = 1;
const AnalysisCandidate browser_luma{{},
    {AnalysisAccess::Cpu, AnalysisPixelFormat::Luma8, {}, AnalysisRetention::Retainable,
     {.cpu_copy = true, .readback = true, .conversion = true}}};
const AnalysisCandidate browser_color{{},
    {AnalysisAccess::Cpu, AnalysisPixelFormat::RGBA8, {}, AnalysisRetention::Retainable,
     {.cpu_copy = true, .readback = true, .conversion = true}}};
const AnalysisCandidate browser_gpu{AnalysisInput::DirectGpu,
    {AnalysisAccess::Gpu, AnalysisPixelFormat::Opaque, AnalysisGpuInterop::WebGpuVideoFrame, AnalysisRetention::Retainable, {}}};

struct BrowserFrame {
  val frame;
};

void CloseBrowserFrame(BrowserFrame* frame) {
  if (!frame) return;
#if defined(__EMSCRIPTEN_PTHREADS__)
  if (!emscripten_is_main_runtime_thread()) {
    emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_VI, reinterpret_cast<void*>(CloseBrowserFrame), frame);
    return;
  }
#endif
  frame->frame.call<void>("close");
  delete frame;
}

class BrowserCapture;
std::map<unsigned, std::weak_ptr<BrowserCapture>> captures;
std::map<unsigned, CallbackCompletion<CameraDevicesResult>> enumeration;

// Keep the frame and queue in the browser realm until the WebGPU completion callback.
struct BrowserSubmission {
  std::shared_ptr<const void> hold;
  val queue;
  AnalysisGpuCompletion completed;
};
std::map<unsigned, BrowserSubmission> submissions;
unsigned next_id = 0;

class BrowserCapture final {
public:
  BrowserCapture(unsigned id, std::shared_ptr<FramePipeline> frames, CameraBackend::StatusCallback changed)
      : id_(id), frames_(std::move(frames)), changed_(std::move(changed)) {}

  ~BrowserCapture() { Stop(); }

  std::shared_ptr<ExternalTexture> PhotoTexture() const { return texture_; }

  void Start(std::optional<Facing> facing, const std::optional<std::string>& device, const CapturePreferences& preferred) {
    state_ = val::take_ownership(CreateBrowserCapture(id_, facing ? (*facing == Facing::Front ? "user" : "environment") : "",
        device ? device->c_str() : "", preferred.pixel_width, preferred.pixel_height, preferred.fps.value_or(0)));
  }

  void Stop() {
    captures.erase(id_);
    if (!state_.isUndefined()) {
      state_.call<void>("stop");
      state_ = val::undefined();
    }
    if (texture_) texture_->Finish();
    producer_.processor = {};
    texture_.reset();
  }

  void Error(std::string_view type) {
    CameraErrorCode code = CameraErrorCode::CaptureFailed;
    if (type == "NotAllowedError" || type == "SecurityError") code = CameraErrorCode::PermissionDenied;
    else if (type == "NotFoundError" || type == "OverconstrainedError") code = CameraErrorCode::DeviceNotFound;
    else if (type == "NotSupportedError") code = CameraErrorCode::Unavailable;
    else if (type == "DeviceDisconnected") code = CameraErrorCode::DeviceDisconnected;
    changed_({.state = SessionState::Failed, .error = CameraError{code, std::string(type)}}, full_texture_crop);
    Stop();
  }

  void Sample(const val& frame, const val& read_pixels, double fps, std::string device_id,
              std::optional<Facing> facing, double capture_time_ms) {
    const auto width = frame["displayWidth"].as<std::uint32_t>();
    const auto height = frame["displayHeight"].as<std::uint32_t>();
    if (!width || !height || width > 8192 || height > 8192) return;
    const auto timestamp = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double, std::micro>(frame["timestamp"].as<double>()));
    const auto size = Size{static_cast<float>(width), static_cast<float>(height)};
    if (!texture_ || texture_->IntrinsicSize() != size) {
      if (texture_) texture_->Finish();
      texture_ = std::make_shared<web::VideoFrameTexture>(size);
      producer_.processor = {};
    }
    texture_->Publish(frame);

    CaptureFormat capture{width, height, fps > 0 ? std::optional{FrameRateRange{fps, fps}} : std::nullopt};
    if (frames_ && frames_->Analysis()) {
      AnalysisSource source{stream_id, capture, AnalysisDispatch::BrowserMain, {browser_luma, browser_color}};
      if (!val::global("navigator")["gpu"].isUndefined()) source.candidates.push_back(browser_gpu);
      frames_->ConfigureAnalysisSource(std::move(source));
      frames_->Analysis()->Offer(frames_->AnalysisRun(), stream_id, {}, [&](auto& offered, auto candidates) {
        for (const auto& candidate : candidates) {
          auto image = AnalysisImage(candidate.representation.format, width, height);
          image.preview_mapping = frames_->PreviewMapping({.texture = texture_}, width, height);
          if (candidate.representation.access == AnalysisAccess::Gpu) {
            // Analysis owns a clone because the browser capture callback closes the source frame.
            auto clone = val::take_ownership(CloneBrowserAnalysisFrame(frame.as_handle()));
            if (clone.isNull()) return;
            auto browser_frame = std::shared_ptr<BrowserFrame>(new BrowserFrame{std::move(clone)}, CloseBrowserFrame);
            offered.gpu = AnalysisGpuData{image, AnalysisGpuInterop::WebGpuVideoFrame, std::move(browser_frame)};
            continue;
          }
          const auto rgba = std::make_shared<std::vector<std::byte>>(static_cast<std::size_t>(width) * height * 4);
          const auto view = val(emscripten::typed_memory_view(rgba->size(), reinterpret_cast<std::uint8_t*>(rgba->data())));
          if (!read_pixels(frame, view).as<bool>()) return;
          if (image.format == AnalysisPixelFormat::Luma8)
            SetAnalysisColorLuma(offered, image, rgba->data(), static_cast<std::ptrdiff_t>(width) * 4, true);
          else SetAnalysisBytes(offered, image, rgba, 4);
        }
      });
    }

    ProcessedFrame result{.output = {.texture = texture_}};
    if (frames_) {
      std::optional<std::chrono::nanoseconds> synchronized_time;
      if (capture_time_ms >= 0) {
        synchronized_time = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::duration<double, std::milli>(capture_time_ms));
      }
      auto processed = frames_->Process(producer_, result.output, timestamp, width, height, synchronized_time);
      if (!processed.Succeeded()) {
        changed_({.state = SessionState::Failed, .error = processed.Error()}, full_texture_crop);
        Stop();
        return;
      }
      result = std::move(processed).Value();
    }
    if (result.output.texture && (result != published_ || capture != capture_)) {
      published_ = std::move(result);
      capture_ = capture;
      changed_({.state = SessionState::Running, .actual_facing = facing, .preview = published_->output,
                .capture_format = capture,
                .actual_device_id = device_id.empty() ? std::nullopt : std::optional{std::move(device_id)},
                .preview_geometry_revision = published_->preview_geometry_revision},
               published_->source_crop);
    }
  }

private:
  unsigned id_;
  std::shared_ptr<FramePipeline> frames_;
  CameraBackend::StatusCallback changed_;
  val state_ = val::undefined();
  std::shared_ptr<web::VideoFrameTexture> texture_;
  FrameProducer producer_;
  std::optional<ProcessedFrame> published_;
  std::optional<CaptureFormat> capture_;
};

class WebCamera final : public CameraBackend {
public:
  bool AuthorizesOnStart() const override { return true; }

  Task<CameraDevicesResult> EnumerateDevices() override {
    co_return co_await AwaitCallback<CameraDevicesResult>([](CallbackCompletion<CameraDevicesResult> completion) {
      const auto id = ++next_id;
      enumeration.emplace(id, std::move(completion));
      EnumerateBrowserCameras(id);
      return [id] { enumeration.erase(id); };
    });
  }

  void Start(std::optional<Facing> facing, std::optional<std::string> device_id,
             CapturePreferences preferred, StatusCallback changed) override {
    Stop({});
    const unsigned id = ++next_id;
    capture_ = std::make_shared<BrowserCapture>(id, frame_pipeline_, std::move(changed));
    captures.emplace(id, capture_);
    capture_->Start(facing, device_id, preferred);
  }

  void Stop(std::function<void()> completed) override {
    completed = photos_.AfterCleanup(std::move(completed));
    if (auto capture = std::exchange(capture_, {})) capture->Stop();
    if (completed) completed();
  }

  void CapturePhoto(PhotoOptions options, std::function<void(CameraResult<ImageAsset>)> completed) override {
    photos_.Capture(capture_ ? capture_->PhotoTexture() : nullptr, options, std::move(completed));
  }

private:
  std::shared_ptr<BrowserCapture> capture_;
  TexturePhotoCapture photos_;
};

} // namespace

extern "C" EMSCRIPTEN_KEEPALIVE void huxerui_camera_web_error(unsigned id, EM_VAL reason) {
  auto type = val::take_ownership(reason).as<std::string>();
  auto found = captures.find(id);
  if (found != captures.end()) if (auto capture = found->second.lock()) capture->Error(type);
}

extern "C" EMSCRIPTEN_KEEPALIVE void huxerui_camera_web_sample(unsigned id, EM_VAL sample, EM_VAL read_pixels,
                                                              double fps, EM_VAL device, EM_VAL facing_mode,
                                                              double capture_time_ms) {
  auto frame = val::take_ownership(sample);
  auto reader = val::take_ownership(read_pixels);
  auto device_id = val::take_ownership(device);
  auto facing_value = val::take_ownership(facing_mode);
  auto found = captures.find(id);
  if (found == captures.end()) return;
  if (auto capture = found->second.lock()) {
    try {
      const auto name = facing_value.as<std::string>();
      std::optional<Facing> facing;
      if (name == "user") facing = Facing::Front;
      else if (name == "environment") facing = Facing::Back;
      capture->Sample(frame, reader, fps, device_id.as<std::string>(), facing, capture_time_ms);
    } catch (...) {
      capture->Error("CaptureFailed");
    }
  }
}

extern "C" EMSCRIPTEN_KEEPALIVE void huxerui_camera_web_devices(unsigned id, EM_VAL result) {
  auto browser = val::take_ownership(result);
  auto pending = enumeration.extract(id);
  if (pending.empty()) return;
  if (browser.isNull()) {
    pending.mapped().Complete(CameraDevicesResult::Failure({CameraErrorCode::Unavailable, "Cannot enumerate browser cameras."}));
    return;
  }
  std::vector<CameraDevice> devices;
  const auto size = browser["length"].as<unsigned>();
  for (unsigned index = 0; index < size; ++index)
    devices.push_back({browser[index][0u].as<std::string>(), browser[index][1u].as<std::string>(), {}});
  pending.mapped().Complete(CameraDevicesResult::Success(std::move(devices)));
}

extern "C" EMSCRIPTEN_KEEPALIVE void huxerui_camera_web_gpu_complete(unsigned id, int success) {
  auto submission = submissions.extract(id);
  if (submission.empty() || !submission.mapped().completed) return;
  try {
    if (success) submission.mapped().completed(AnalysisResult<void>::Success());
    else submission.mapped().completed(AnalysisResult<void>::Failure({AnalysisErrorCode::DeviceLost, "The WebGPU analysis command failed."}));
  } catch (...) {}
}

AnalysisResult<void> SubmitBrowserGpu(const AnalysisGpuFrame& frame, const val& device,
                                      const web::AnalysisWebGpuEncoder& encode, AnalysisGpuCompletion completed) {
#if defined(__EMSCRIPTEN_PTHREADS__)
  if (!emscripten_is_main_runtime_thread())
    return AnalysisResult<void>::Failure({AnalysisErrorCode::WrongThread, "Browser camera frames require their owning realm."});
#endif
  if (frame.Interop() != AnalysisGpuInterop::WebGpuVideoFrame || device.isNull() || device.isUndefined() || !encode)
    return AnalysisResult<void>::Failure({AnalysisErrorCode::InvalidArgument, "A browser analysis frame, device, and encoder are required."});

  const auto hold = AnalysisGpuAccess::HoldForSubmission(frame);
  if (!hold) return AnalysisResult<void>::Failure({AnalysisErrorCode::Busy, "The analysis frame already has a GPU submission."});
  const auto& resource = *static_cast<const BrowserFrame*>(AnalysisGpuAccess::Get(frame).resource.get());
  const auto image = val::take_ownership(CreateBrowserExternalTexture(device.as_handle(), resource.frame.as_handle()));
  if (image.isNull())
    return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, "Cannot import the camera frame into WebGPU."});
  const auto queue = device["queue"];
  const auto encoder = device.call<val>("createCommandEncoder");
  const auto id = ++next_id;
  try {
    encode(encoder, image);
  } catch (...) {
    if (completed) {
      submissions.emplace(id, BrowserSubmission{hold, queue, [completed = std::move(completed)](AnalysisResult<void>) {
        completed(AnalysisResult<void>::Failure({AnalysisErrorCode::CallbackFailed, "The WebGPU analysis encoder failed."}));
      }});
      AwaitBrowserAnalysis(id, queue.as_handle());
    }
    return AnalysisResult<void>::Success();
  }
  const auto buffer = encoder.call<val>("finish");
  if (!EncodeBrowserAnalysis(queue.as_handle(), buffer.as_handle()))
    return AnalysisResult<void>::Failure({AnalysisErrorCode::DeviceLost, "Cannot submit the WebGPU analysis command."});
  submissions.emplace(id, BrowserSubmission{hold, queue, std::move(completed)});
  AwaitBrowserAnalysis(id, queue.as_handle());
  return AnalysisResult<void>::Success();
}

void InstallPlatformCamera(ApplicationContext& context) {
  context.RegisterPlatformModule<std::shared_ptr<CameraBackend>>(
      camera_module_name, [](UiWindow&) -> std::shared_ptr<CameraBackend> { return std::make_shared<WebCamera>(); });
}

} // namespace huxerui::camera::detail

namespace huxerui::web {

camera::AnalysisResult<void> SubmitAnalysisVideoFrame(const camera::AnalysisGpuFrame& frame, const emscripten::val& device,
                                                      const AnalysisWebGpuEncoder& encode,
                                                      camera::AnalysisGpuCompletion completed) {
  return camera::detail::SubmitBrowserGpu(frame, device, encode, std::move(completed));
}

} // namespace huxerui::web
