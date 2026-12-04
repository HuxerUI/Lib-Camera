#pragma once

/// @file
/// @brief Linux DMA-BUF and EGL adapter for camera analysis frames.

#include <array>

#include <huxerui/camera_analysis.h>

namespace huxerui::linux {

/// @brief Read-only OpenGL ES texture view borrowed for an analysis encoder call.
struct AnalysisGlImage {
  /// Imported texture name valid on the current context for this encoder call.
  std::uint32_t texture_name;
  /// OpenGL ES texture target used to sample the imported image.
  std::uint32_t texture_target;
  /// Column-major matrix mapping normalized top-left image coordinates to sampling coordinates.
  std::array<float, 16> uv_transform;
  /// Whether the texture itself has a top-left sampling origin. The transform accounts for orientation.
  bool origin_top_left;
};

/// @brief Encodes reads of the imported textures. The current adapter supplies one external texture.
using AnalysisDmaBufEncoder = std::function<void(std::span<const AnalysisGlImage>)>;

/// @brief Imports and submits reads of a camera buffer on the current EGL context.
///
/// Requires a context that supports DMA-BUF import, external textures, and EGL fences. The camera
/// buffer remains borrowed until the reads finish. Builds without EGL DMA-BUF support return Unavailable.
/// @param frame Borrowed DmaBufEgl analysis frame.
/// @param encode Invoked synchronously with the read-only imported textures.
/// @param completed Optional result callback, normally called on a fence-wait worker. Assume no current EGL context.
/// @return Success when submission is accepted. A synchronous failure leaves completion unregistered.
camera::AnalysisResult<void> SubmitAnalysisDmaBufEgl(const camera::AnalysisGpuFrame& frame,
                                                     const AnalysisDmaBufEncoder& encode,
                                                     camera::AnalysisGpuCompletion completed = {});

} // namespace huxerui::linux
