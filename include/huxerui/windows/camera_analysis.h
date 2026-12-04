#pragma once

/// @file
/// @brief Windows Direct3D 11 adapter for camera analysis frames.

#include <huxerui/camera_analysis.h>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace huxerui::windows {

/// @brief Encodes reads of a texture and its subresource during the encoder call.
using AnalysisD3D11Encoder = std::function<void(ID3D11Texture2D&, std::uint32_t subresource_index)>;

/// @brief Borrows the D3D11 device that owns a directly delivered camera texture.
/// @param frame Borrowed analysis frame.
/// @return The device valid for the frame's lifetime, or null for snapshots and other adapter types.
ID3D11Device* AnalysisD3D11Device(const camera::AnalysisGpuFrame& frame);

/// @brief Submits GPU reads on a multithread-protected D3D11 immediate context.
///
/// Direct textures require the device returned by AnalysisD3D11Device(). A snapshot requires a
/// context that can import the shared texture. The adapter holds the input through the GPU reads.
/// @param frame Borrowed D3D11 analysis frame.
/// @param context Immediate context with ID3D11Multithread protection enabled.
/// @param encode Invoked synchronously under context protection with the read-only texture and subresource index.
/// @param completed Optional result callback, normally called on a GPU completion worker.
/// @return Success when submission is accepted. A synchronous failure leaves completion unregistered.
camera::AnalysisResult<void> SubmitAnalysisD3D11(const camera::AnalysisGpuFrame& frame, ID3D11DeviceContext& context,
                                                const AnalysisD3D11Encoder& encode,
                                                camera::AnalysisGpuCompletion completed = {});

} // namespace huxerui::windows
