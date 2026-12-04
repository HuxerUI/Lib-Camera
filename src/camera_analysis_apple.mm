#include "camera_analysis_apple.h"

#include <array>
#include <cstring>

#import <TargetConditionals.h>

#if TARGET_OS_IOS
#include <huxerui/ios/camera_analysis.h>
#else
#include <huxerui/macos/camera_analysis.h>
#endif

namespace huxerui::camera::detail {
namespace {

#if TARGET_OS_IOS
using ios::AnalysisMetalEncoder;
using ios::AnalysisMetalPlane;
#else
using macos::AnalysisMetalEncoder;
using macos::AnalysisMetalPlane;
#endif

constexpr std::uint64_t video_stream = 1;

bool IsNv12(OSType format) {
  return format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
      format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
}

std::vector<AnalysisCandidate> Candidates(OSType type, bool metal) {
  std::vector<AnalysisCandidate> result;
  const bool planar = IsNv12(type);
  const auto pixel_format = planar ? AnalysisPixelFormat::NV12 : AnalysisPixelFormat::BGRA8;
  if (planar) {
    result.push_back({AnalysisInput::DirectLuma,
        {AnalysisAccess::Cpu, AnalysisPixelFormat::Luma8, {}, AnalysisRetention::Retainable, {}}});
    result.push_back({AnalysisInput::CopiedLuma,
        {AnalysisAccess::Cpu, AnalysisPixelFormat::Luma8, {}, AnalysisRetention::Retainable, {.cpu_copy = true}}});
  } else if (type == kCVPixelFormatType_32BGRA) {
    result.push_back({AnalysisInput::ConvertedLuma,
        {AnalysisAccess::Cpu, AnalysisPixelFormat::Luma8, {}, AnalysisRetention::Retainable, {.cpu_copy = true, .conversion = true}}});
  } else {
    return result;
  }
  result.push_back({{}, {AnalysisAccess::Cpu, pixel_format, {}, AnalysisRetention::Retainable, {}}});
  if (metal) {
    result.push_back({AnalysisInput::DirectGpu,
        {AnalysisAccess::Gpu, pixel_format, AnalysisGpuInterop::Metal, AnalysisRetention::Retainable, {}}});
  }
  return result;
}

class ReadPixelBuffer {
public:
  explicit ReadPixelBuffer(CVPixelBufferRef buffer)
      : buffer_(CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess ? buffer : nullptr) {}
  ~ReadPixelBuffer() {
    if (buffer_) CVPixelBufferUnlockBaseAddress(buffer_, kCVPixelBufferLock_ReadOnly);
  }

  explicit operator bool() const { return buffer_ != nullptr; }
  ReadPixelBuffer(const ReadPixelBuffer&) = delete;
  ReadPixelBuffer& operator=(const ReadPixelBuffer&) = delete;

private:
  CVPixelBufferRef buffer_;
};

using PixelBuffer = std::shared_ptr<std::remove_pointer_t<CVPixelBufferRef>>;

AnalysisPlaneView Plane(CVPixelBufferRef buffer, bool planar, std::size_t index, std::size_t pixel_stride) {
  const auto* base = static_cast<const std::byte*>(planar ? CVPixelBufferGetBaseAddressOfPlane(buffer, index)
                                                       : CVPixelBufferGetBaseAddress(buffer));
  const auto width = planar ? CVPixelBufferGetWidthOfPlane(buffer, index) : CVPixelBufferGetWidth(buffer);
  const auto height = planar ? CVPixelBufferGetHeightOfPlane(buffer, index) : CVPixelBufferGetHeight(buffer);
  const auto stride = planar ? CVPixelBufferGetBytesPerRowOfPlane(buffer, index) : CVPixelBufferGetBytesPerRow(buffer);
  if (!base || !width || !height || stride < width * pixel_stride) return {};
  return {{base, stride * (height - 1) + width * pixel_stride}, 0, static_cast<std::ptrdiff_t>(stride), pixel_stride,
          static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), 8, 0};
}

void SetCpu(AnalysisFrameData& frame, const AnalysisCandidate& candidate, const PixelBuffer& buffer,
            AnalysisImageInfo image, bool planar) {
  image.format = candidate.representation.format;
  if (candidate.input == AnalysisInput::CopiedLuma || candidate.input == AnalysisInput::ConvertedLuma) {
    const ReadPixelBuffer read(buffer.get());
    if (!read) return;
    const auto plane = Plane(buffer.get(), planar, 0, planar ? 1 : 4);
    if (plane.bytes.empty()) return;
    if (!planar) {
      SetAnalysisColorLuma(frame, std::move(image), plane.bytes.data(), plane.row_stride, false);
      return;
    }
    auto copy = std::make_shared<std::vector<std::byte>>(static_cast<std::size_t>(image.pixel_width) * image.pixel_height);
    for (std::uint32_t row = 0; row < image.pixel_height; ++row)
      std::memcpy(copy->data() + row * image.pixel_width, plane.bytes.data() + row * plane.row_stride, image.pixel_width);
    SetAnalysisBytes(frame, std::move(image), std::move(copy), 1);
    return;
  }

  frame.map_cpu = [buffer, image, planar](const AnalysisCpuVisitor& visit) {
    const ReadPixelBuffer read(buffer.get());
    if (!read) return AnalysisResult<void>::Failure({AnalysisErrorCode::Busy, "Cannot map the camera pixel buffer."});
    std::array<AnalysisPlaneView, 2> planes;
    planes[0] = Plane(buffer.get(), planar, 0, planar ? 1 : 4);
    const auto count = image.format == AnalysisPixelFormat::NV12 ? 2u : 1u;
    if (count == 2) planes[1] = Plane(buffer.get(), true, 1, 2);
    if (planes[0].bytes.empty() || (count == 2 && planes[1].bytes.empty()))
      return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, "The camera pixel buffer has no readable planes."});
    visit(image, std::span(planes).first(count));
    return AnalysisResult<void>::Success();
  };
}

} // namespace

void ConfigureAppleAnalysis(AVCaptureVideoDataOutput* output, const std::shared_ptr<FramePipeline>& frames) {
  if (!frames || !frames->Analysis() || !frames->AllowsAnalysisSourceFormat()) return;
  std::vector<AnalysisSource> alternatives;
  for (const OSType type : {kCVPixelFormatType_32BGRA, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                            kCVPixelFormatType_420YpCbCr8BiPlanarFullRange}) {
    if (![output.availableVideoCVPixelFormatTypes containsObject:@(type)]) continue;
    alternatives.push_back({type, {}, AnalysisDispatch::Worker, Candidates(type, true)});
  }
  if (const auto selected = frames->Analysis()->PreferredSource(frames->AnalysisRun(), alternatives)) {
    const auto type = static_cast<OSType>(*selected);
    output.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey: @(type)};
  }
}

void OfferAppleAnalysis(FramePipeline& frames, CVPixelBufferRef buffer, CaptureFormat format,
                        const PreviewOutput& preview, std::chrono::nanoseconds capture_time) noexcept {
  auto* analysis = frames.Analysis();
  if (!analysis) return;
  try {
    const auto type = CVPixelBufferGetPixelFormatType(buffer);
    const auto planar = IsNv12(type);
    analysis->Configure(frames.AnalysisRun(), {{video_stream, format, AnalysisDispatch::Worker,
                                               Candidates(type, CVPixelBufferGetIOSurface(buffer) != nullptr)}});
    analysis->Offer(frames.AnalysisRun(), video_stream, capture_time, [&](auto& frame, auto candidates) {
      const PixelBuffer retained(CVPixelBufferRetain(buffer), CVPixelBufferRelease);
      auto image = AnalysisImage(planar ? AnalysisPixelFormat::NV12 : AnalysisPixelFormat::BGRA8,
                                 format.pixel_width, format.pixel_height, preview.rotation, preview.mirrored);
      image.preview_mapping = frames.PreviewMapping(preview, format.pixel_width, format.pixel_height);
      if (planar) image.range = type == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
          ? media::ColorRange::Full : media::ColorRange::Limited;
      for (const auto& candidate : candidates) {
        if (candidate.representation.access == AnalysisAccess::Cpu) SetCpu(frame, candidate, retained, image, planar);
        else frame.gpu = AnalysisGpuData{image, AnalysisGpuInterop::Metal, retained};
      }
    });
  } catch (...) {
    // The capture output remains usable when analysis cannot acquire a sample.
  }
}

AnalysisResult<void> SubmitMetal(const AnalysisGpuFrame& frame, id<MTLCommandQueue> queue,
                                 const AnalysisMetalEncoder& encode, AnalysisGpuCompletion completed) {
  if (frame.Interop() != AnalysisGpuInterop::Metal || !queue || !encode)
    return AnalysisResult<void>::Failure({AnalysisErrorCode::InvalidArgument, "A Metal analysis frame, queue, and encoder are required."});

  const auto hold = AnalysisGpuAccess::HoldForSubmission(frame);
  if (!hold) return AnalysisResult<void>::Failure({AnalysisErrorCode::Busy, "The analysis frame already has a GPU submission."});
  const auto& data = AnalysisGpuAccess::Get(frame);
  auto buffer = static_cast<CVPixelBufferRef>(const_cast<void*>(data.resource.get()));
  CVMetalTextureCacheRef raw_cache = nullptr;
  if (CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, queue.device, nullptr, &raw_cache) != kCVReturnSuccess)
    return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, "Cannot create a Metal camera texture cache."});
  const auto release = [](const void* object) { if (object) CFRelease(object); };
  const std::shared_ptr<const void> cache(raw_cache, release);
  const bool planar = data.image.format == AnalysisPixelFormat::NV12;
  const auto plane_count = planar ? 2u : 1u;
  std::vector<std::shared_ptr<const void>> textures;
  std::vector<AnalysisMetalPlane> planes;
  for (unsigned index = 0; index < plane_count; ++index) {
    const auto width = planar ? CVPixelBufferGetWidthOfPlane(buffer, index) : CVPixelBufferGetWidth(buffer);
    const auto height = planar ? CVPixelBufferGetHeightOfPlane(buffer, index) : CVPixelBufferGetHeight(buffer);
    const auto format = planar ? (index ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm) : MTLPixelFormatBGRA8Unorm;
    CVMetalTextureRef texture = nullptr;
    if (CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, raw_cache, buffer, nullptr,
                                                 format, width, height, index, &texture) != kCVReturnSuccess)
      return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, "Cannot import the camera sample into Metal."});
    textures.emplace_back(texture, release);
    planes.push_back({CVMetalTextureGetTexture(texture), index});
  }

  id<MTLCommandBuffer> command = [queue commandBuffer];
  if (!command) return AnalysisResult<void>::Failure({AnalysisErrorCode::Busy, "Cannot allocate a Metal analysis command buffer."});
  try {
    encode(command, planes);
  } catch (...) {
    if (completed) dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
      try {
        completed(AnalysisResult<void>::Failure({AnalysisErrorCode::CallbackFailed, "The Metal analysis encoder failed."}));
      } catch (...) {}
    });
    return AnalysisResult<void>::Success();
  }

  // Keep both the camera buffer and its Core Video texture wrappers through command completion.
  [command addCompletedHandler:^(id<MTLCommandBuffer> finished) {
    const auto retained = hold;
    const auto images = textures;
    if (!completed) return;
    try {
      if (finished.status == MTLCommandBufferStatusCompleted) completed(AnalysisResult<void>::Success());
      else completed(AnalysisResult<void>::Failure({AnalysisErrorCode::CaptureFailed, "The Metal analysis command failed."}));
    } catch (...) {}
  }];
  [command commit];
  return AnalysisResult<void>::Success();
}

} // namespace huxerui::camera::detail

#if TARGET_OS_IOS
namespace huxerui::ios {
camera::AnalysisResult<void> SubmitAnalysisMetal(const camera::AnalysisGpuFrame& frame, id<MTLCommandQueue> queue,
                                                const AnalysisMetalEncoder& encode,
                                                camera::AnalysisGpuCompletion completed) {
  return camera::detail::SubmitMetal(frame, queue, encode, std::move(completed));
}
} // namespace huxerui::ios

#else
namespace huxerui::macos {
camera::AnalysisResult<void> SubmitAnalysisMetal(const camera::AnalysisGpuFrame& frame, id<MTLCommandQueue> queue,
                                                const AnalysisMetalEncoder& encode,
                                                camera::AnalysisGpuCompletion completed) {
  return camera::detail::SubmitMetal(frame, queue, encode, std::move(completed));
}
} // namespace huxerui::macos
#endif
