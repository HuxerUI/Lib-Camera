#include "camera_internal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>

namespace huxerui::camera::detail {

std::tuple<double, double, double> CaptureFormatRank(const CapturePreferences& preferred, const CaptureFormat& format) {
  double size_distance = 0;
  if (preferred.pixel_width && preferred.pixel_height) {
    const auto [short_side, long_side] = std::minmax(format.pixel_width, format.pixel_height);
    const auto [preferred_short, preferred_long] = std::minmax(preferred.pixel_width, preferred.pixel_height);
    size_distance = std::abs(std::log(static_cast<double>(short_side) / preferred_short)) +
                    std::abs(std::log(static_cast<double>(long_side) / preferred_long));
  }
  if (!preferred.fps) return {size_distance, 0, 0};
  if (!format.frame_rate || format.frame_rate->min_fps <= 0 ||
      format.frame_rate->max_fps < format.frame_rate->min_fps ||
      !std::isfinite(format.frame_rate->min_fps) || !std::isfinite(format.frame_rate->max_fps)) {
    return {size_distance, std::numeric_limits<double>::infinity(), 0};
  }
  const auto [min_fps, max_fps] = *format.frame_rate;
  const auto target = *preferred.fps;
  return {size_distance, std::abs(target - std::clamp(target, min_fps, max_fps)), max_fps - min_fps};
}

Rect CropForOutput(Rect crop, std::uint32_t source_width, std::uint32_t source_height,
                   std::uint32_t output_width, std::uint32_t output_height) {
  crop = crop.Intersection(full_texture_crop);
  if (crop.IsEmpty()) {
    throw CameraError{CameraErrorCode::ConfigurationFailed, "The camera output crop is empty."};
  }
  const auto aspect = (static_cast<double>(output_width) * source_height) /
                      (static_cast<double>(output_height) * source_width);
  const auto width = std::min(crop.width, static_cast<float>(crop.height * aspect));
  const auto height = std::min(crop.height, static_cast<float>(crop.width / aspect));
  return {crop.x + (crop.width - width) / 2, crop.y + (crop.height - height) / 2, width, height};
}

FramePipeline::FramePipeline(const CameraOptions& options, std::shared_ptr<AnalysisHub> analysis,
                             std::uint64_t analysis_run)
    : factory_(options.frame_processor_factory), analysis_(std::move(analysis)), analysis_run_(analysis_run),
      output_width_(options.output_pixel_width), output_height_(options.output_pixel_height) {}

std::pair<std::uint32_t, std::uint32_t> FramePipeline::ProducerSize(std::uint32_t width, std::uint32_t height) const noexcept {
  if (!factory_ && !analysis_ && output_width_ && output_height_ &&
      static_cast<std::uint64_t>(width) * output_height_ == static_cast<std::uint64_t>(height) * output_width_) {
    return {output_width_, output_height_};
  }
  return {width, height};
}

CameraResult<ProcessedFrame> FramePipeline::Process(
    FrameProducer& producer, PreviewOutput input, std::chrono::nanoseconds capture_time,
    std::uint32_t pixel_width, std::uint32_t pixel_height,
    std::optional<std::chrono::nanoseconds> synchronized_time) {
  try {
    const auto recording = PrepareRecordingFrame(capture_time, synchronized_time);
    auto& processor = producer.processor;
    if (factory_) {
      if (!processor) {
        processor = (*factory_)(pixel_width, pixel_height);
        if (!processor) {
          return CameraResult<ProcessedFrame>::Failure(
              {CameraErrorCode::CaptureFailed, "The camera frame processor factory returned an empty processor."});
        }
      }
      auto result = processor(input, {capture_time, recording ? std::optional{recording->pts} : std::nullopt});
      if (!result.Succeeded()) return CameraResult<ProcessedFrame>::Failure(result.Error());
      input = std::move(result).Value();
    }
    if (!input.texture || !std::isfinite(input.crop.x) || !std::isfinite(input.crop.y) ||
        !std::isfinite(input.crop.width) || !std::isfinite(input.crop.height) ||
        input.crop.IsEmpty() || input.rotation < PreviewRotation::R0 || input.rotation > PreviewRotation::R270) {
      return CameraResult<ProcessedFrame>::Failure({CameraErrorCode::ConfigurationFailed, "Invalid processed camera frame."});
    }
    Rect source_crop = full_texture_crop;
    if (output_width_) {
      const auto crop = producer.resizer.Resize(input, output_width_, output_height_);
      if (!crop) return CameraResult<ProcessedFrame>::Success({});
      if (!factory_) source_crop = *crop;
    }
    const auto mapping = PreviewMapping(input, pixel_width, pixel_height);
    if (recording) OfferRecordingFrame(input, *recording);
    return CameraResult<ProcessedFrame>::Success({std::move(input), source_crop,
        mapping ? std::optional{mapping->geometry_revision} : std::nullopt});
  } catch (const CameraError& error) {
    return CameraResult<ProcessedFrame>::Failure(error);
  } catch (const std::exception& error) {
    return CameraResult<ProcessedFrame>::Failure({CameraErrorCode::CaptureFailed, error.what()});
  } catch (...) {
    return CameraResult<ProcessedFrame>::Failure({CameraErrorCode::CaptureFailed, "The camera frame processor failed."});
  }
}

std::optional<AnalysisPreviewMapping> FramePipeline::PreviewMapping(
    const PreviewOutput& input, std::uint32_t width, std::uint32_t height) {
  if (!analysis_ || factory_ || output_width_ || !width || !height || !input.texture ||
      input.crop != full_texture_crop) return {};
  static std::atomic<std::uint64_t> next_revision = 0;
  std::lock_guard lock(analysis_mutex_);
  const std::pair size{width, height};
  if (analysis_preview_ != input || analysis_preview_size_ != size) {
    analysis_preview_ = input;
    analysis_preview_size_ = size;
    analysis_preview_revision_ = ++next_revision;
  }
  return AnalysisPreviewMapping{analysis_preview_revision_,
      Transform2D{.m11 = 1.0F / static_cast<float>(width), .m22 = 1.0F / static_cast<float>(height)}};
}

void FramePipeline::ConfigureAnalysisSource(AnalysisSource source) {
  if (!analysis_) return;
  std::lock_guard lock(analysis_mutex_);
  const auto current = std::ranges::find(analysis_sources_, source.id, &AnalysisSource::id);
  if (current == analysis_sources_.end()) analysis_sources_.push_back(std::move(source));
  else if (*current != source) *current = std::move(source);
  analysis_->Configure(analysis_run_, analysis_sources_);
}

void FramePipeline::SetRecording(std::shared_ptr<VideoRecording> recording) {
  std::lock_guard lock(mutex_);
  recording_ = std::move(recording);
}

} // namespace huxerui::camera::detail
