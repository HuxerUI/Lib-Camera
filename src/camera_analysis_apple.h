#pragma once

#import <AVFoundation/AVFoundation.h>

#include "camera_internal.h"

namespace huxerui::camera::detail {

void ConfigureAppleAnalysis(AVCaptureVideoDataOutput* output, const std::shared_ptr<FramePipeline>& frames);
void OfferAppleAnalysis(FramePipeline& frames, CVPixelBufferRef buffer, CaptureFormat format,
                        const PreviewOutput& preview, std::chrono::nanoseconds capture_time) noexcept;

} // namespace huxerui::camera::detail
