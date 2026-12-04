#pragma once

/// @file
/// @brief Android OpenGL ES adapter for camera analysis frames.

#include <array>

#include <huxerui/camera_analysis.h>

namespace huxerui::android {

/// @brief Read-only texture view borrowed for an analysis encoder call.
struct AnalysisGlImage {
  /// Texture name valid on the current context for this encoder call.
  std::uint32_t texture_name;
  /// OpenGL ES target, such as GL_TEXTURE_EXTERNAL_OES or GL_TEXTURE_2D.
  std::uint32_t texture_target;
  /// Column-major matrix mapping normalized top-left image coordinates to sampling coordinates.
  std::array<float, 16> uv_transform;
  /// Whether the texture itself has a top-left sampling origin. The transform accounts for orientation.
  bool origin_top_left;
};

/// @brief Encodes reads of the borrowed texture on the current EGL context.
using AnalysisGlEncoder = std::function<void(const AnalysisGlImage&)>;

/// @brief Submits GPU reads on the calling thread's current EGL context.
///
/// A direct OES frame requires the capture context during its frame callback. A retained snapshot
/// can be imported on a compatible context. The adapter holds the input through the GPU reads.
/// @param frame Borrowed OpenGles analysis frame.
/// @param encode Invoked synchronously with the read-only image. Encode every input read on this context.
/// @param completed Optional result callback, normally called on a fence-wait worker. Assume no current EGL context.
/// @return Success when submission is accepted. A synchronous failure leaves completion unregistered.
camera::AnalysisResult<void> SubmitAnalysisGl(const camera::AnalysisGpuFrame& frame, const AnalysisGlEncoder& encode,
                                             camera::AnalysisGpuCompletion completed = {});

} // namespace huxerui::android
