#pragma once

/// @file
/// @brief macOS Metal adapter for camera analysis frames in Objective-C++.

#include <huxerui/camera_analysis.h>

#if defined(__OBJC__)
#import <Metal/Metal.h>

namespace huxerui::macos {

/// @brief Read-only Metal texture borrowed for an analysis encoder call.
struct AnalysisMetalPlane {
  /// Texture for this plane, valid for encoding reads into the supplied command buffer.
  id<MTLTexture> texture;
  /// Zero-based plane index in the negotiated image layout.
  std::uint32_t plane_index;
};

/// @brief Encodes reads into the supplied command buffer. The adapter commits the buffer.
using AnalysisMetalEncoder = std::function<void(id<MTLCommandBuffer>, std::span<const AnalysisMetalPlane>)>;

/// @brief Imports the camera image and submits Metal analysis work.
///
/// The adapter holds the imported textures and camera image until the command buffer completes.
/// @param frame Borrowed Metal analysis frame.
/// @param queue Command queue on the Metal device used to import the image.
/// @param encode Invoked synchronously with the command buffer and read-only textures. End encoding before returning.
/// @param completed Optional result callback on the Metal completion context, or a dispatch queue if encoding fails.
/// @return Success when submission is accepted. A synchronous failure leaves completion unregistered.
camera::AnalysisResult<void> SubmitAnalysisMetal(const camera::AnalysisGpuFrame& frame, id<MTLCommandQueue> queue,
                                                const AnalysisMetalEncoder& encode,
                                                camera::AnalysisGpuCompletion completed = {});

} // namespace huxerui::macos
#endif
