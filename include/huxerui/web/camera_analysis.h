#pragma once

/// @file
/// @brief WebGPU adapter for browser camera analysis frames.

#include <emscripten/val.h>

#include <huxerui/camera_analysis.h>

namespace huxerui::web {

/// @brief Encodes reads of a GPUExternalTexture into the supplied GPUCommandEncoder.
using AnalysisWebGpuEncoder = std::function<void(const emscripten::val& encoder,
                                                const emscripten::val& external_texture)>;

/// @brief Imports the VideoFrame and submits WebGPU reads from the browser main thread.
///
/// The command encoder and external texture are scoped to the encoder call. The adapter finishes
/// and submits the commands, then keeps the VideoFrame open until the queue completes them.
/// @param frame Borrowed WebGpuVideoFrame analysis frame.
/// @param device WebGPU GPUDevice in the realm that owns the frame.
/// @param encode Invoked synchronously to record reads of the external texture.
/// @param completed Optional result callback invoked in the frame's browser realm.
/// @return Success when submission is accepted. A synchronous failure leaves completion unregistered.
camera::AnalysisResult<void> SubmitAnalysisVideoFrame(const camera::AnalysisGpuFrame& frame,
                                                      const emscripten::val& device,
                                                      const AnalysisWebGpuEncoder& encode,
                                                      camera::AnalysisGpuCompletion completed = {});

} // namespace huxerui::web
