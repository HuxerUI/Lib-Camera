#pragma once

#include <d3d11.h>
#include <mfidl.h>
#include <wrl/client.h>

#include <huxerui/windows/external_texture.h>

namespace huxerui::camera::detail {

struct WindowsAnalysisImage {
  std::shared_ptr<const windows::D3D11Frame> snapshot;
  Microsoft::WRL::ComPtr<IMFSample> sample;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
  std::uint32_t subresource = 0;
};

} // namespace huxerui::camera::detail
