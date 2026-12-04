#include <huxerui/windows/camera_analysis.h>
#include <huxerui/windows/external_texture.h>

#include <d3d11_4.h>
#include <wrl/client.h>

#include <thread>

#include "camera_analysis_internal.h"
#include "analysis_d3d11.h"

namespace huxerui::windows {
namespace {

using Microsoft::WRL::ComPtr;
using camera::AnalysisErrorCode;
using camera::AnalysisResult;

class ContextAccess {
public:
  explicit ContextAccess(ID3D11Multithread& context) : context_(context) { context_.Enter(); }
  ~ContextAccess() { context_.Leave(); }
  ContextAccess(const ContextAccess&) = delete;
  ContextAccess& operator=(const ContextAccess&) = delete;

private:
  ID3D11Multithread& context_;
};

} // namespace

ID3D11Device* AnalysisD3D11Device(const camera::AnalysisGpuFrame& frame) {
  if (frame.Interop() != camera::AnalysisGpuInterop::D3D11) return nullptr;
  const auto& resource = *static_cast<const camera::detail::WindowsAnalysisImage*>(
      camera::detail::AnalysisGpuAccess::Get(frame).resource.get());
  if (!resource.texture) return nullptr;
  ComPtr<ID3D11Device> device;
  resource.texture->GetDevice(&device);
  return device.Get();
}

AnalysisResult<void> SubmitAnalysisD3D11(const camera::AnalysisGpuFrame& frame, ID3D11DeviceContext& context,
                                         const AnalysisD3D11Encoder& encode, camera::AnalysisGpuCompletion completed) {
  if (!encode || frame.Interop() != camera::AnalysisGpuInterop::D3D11 ||
      context.GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
    return AnalysisResult<void>::Failure({AnalysisErrorCode::InvalidArgument,
        "A D3D11 analysis frame, immediate context, and encoder are required."});

  ComPtr<ID3D11Multithread> access;
  if (FAILED(context.QueryInterface(IID_PPV_ARGS(&access))) || !access->GetMultithreadProtected())
    return AnalysisResult<void>::Failure({AnalysisErrorCode::WrongThread, "D3D11 analysis requires multithread protection."});
  const auto hold = camera::detail::AnalysisGpuAccess::HoldForSubmission(frame);
  if (!hold) return AnalysisResult<void>::Failure({AnalysisErrorCode::Busy, "The analysis frame already has a GPU submission."});
  const auto& sample = camera::detail::AnalysisGpuAccess::Get(frame);
  const auto& resource = *static_cast<const camera::detail::WindowsAnalysisImage*>(sample.resource.get());

  ComPtr<ID3D11Device> device;
  context.GetDevice(&device);
  D3D11_TEXTURE2D_DESC description{};
  description.Width = sample.image.pixel_width;
  description.Height = sample.image.pixel_height;
  description.MipLevels = 1;
  description.ArraySize = 1;
  description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  description.SampleDesc.Count = 1;
  description.Usage = D3D11_USAGE_DEFAULT;
  description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  auto image = resource.texture;
  if (image && AnalysisD3D11Device(frame) != device.Get())
    return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, "Use the camera sample's D3D11 device."});
  ComPtr<ID3D11Query> completion;
  const D3D11_QUERY_DESC query{D3D11_QUERY_EVENT, 0};
  if ((!image && FAILED(device->CreateTexture2D(&description, nullptr, &image))) ||
      FAILED(device->CreateQuery(&query, &completion)))
    return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, "Cannot allocate D3D11 analysis resources."});

  bool encoded = true;
  {
    const ContextAccess lock(*access.Get());
    try {
      if (resource.snapshot && !resource.snapshot->TryCopyTo(context, *image.Get()))
        return AnalysisResult<void>::Failure({AnalysisErrorCode::Busy, "The D3D11 analysis snapshot is busy."});
    } catch (const std::exception& error) {
      return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, error.what()});
    }
    try {
      encode(*image.Get(), resource.subresource);
    } catch (...) {
      encoded = false;
    }
    context.End(completion.Get());
    context.Flush();
  }

  // Keep the camera sample or snapshot and the texture alive while polling for completion.
  const auto wait = [hold, image, access, completion, device, context = ComPtr<ID3D11DeviceContext>(&context),
                     encoded, completed = std::move(completed)] {
    HRESULT result;
    for (;;) {
      {
        const ContextAccess lock(*access.Get());
        result = context->GetData(completion.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
      }
      if (result != S_FALSE || FAILED(device->GetDeviceRemovedReason())) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!completed) return;
    try {
      if (result != S_OK)
        completed(AnalysisResult<void>::Failure({AnalysisErrorCode::DeviceLost, "The D3D11 analysis command failed."}));
      else if (!encoded)
        completed(AnalysisResult<void>::Failure({AnalysisErrorCode::CallbackFailed, "The analysis encoder failed."}));
      else completed(AnalysisResult<void>::Success());
    } catch (...) {}
  };

  try {
    std::thread(wait).detach();
  } catch (...) {
    wait();
  }
  return AnalysisResult<void>::Success();
}

} // namespace huxerui::windows
