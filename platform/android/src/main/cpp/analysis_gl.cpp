#include "analysis_gl.h"

#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#include <string_view>
#include <thread>

#include "camera_analysis_internal.h"

namespace huxerui::camera::detail {
namespace {

struct FenceFunctions {
  PFNEGLCREATESYNCKHRPROC create;
  PFNEGLCLIENTWAITSYNCKHRPROC wait;
  PFNEGLDESTROYSYNCKHRPROC destroy;

  explicit operator bool() const { return create && wait && destroy; }
};

FenceFunctions FindFenceFunctions() {
  const auto display = eglGetCurrentDisplay();
  const auto* extensions = display == EGL_NO_DISPLAY ? nullptr : eglQueryString(display, EGL_EXTENSIONS);
  if (!extensions || std::string_view(extensions).find("EGL_KHR_fence_sync") == std::string_view::npos) return {};
  return {
      reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(eglGetProcAddress("eglCreateSyncKHR")),
      reinterpret_cast<PFNEGLCLIENTWAITSYNCKHRPROC>(eglGetProcAddress("eglClientWaitSyncKHR")),
      reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(eglGetProcAddress("eglDestroySyncKHR")),
  };
}

} // namespace

bool HasAnalysisGlFence() { return static_cast<bool>(FindFenceFunctions()); }

AnalysisResult<void> SubmitGl(const AnalysisGpuFrame& frame, const android::AnalysisGlEncoder& encode,
                              AnalysisGpuCompletion completed) {
  if (frame.Interop() != AnalysisGpuInterop::OpenGles || !encode)
    return AnalysisResult<void>::Failure({AnalysisErrorCode::InvalidArgument, "An OpenGL ES analysis frame and encoder are required."});
  const auto context = eglGetCurrentContext();
  const auto& resource = *static_cast<const AndroidAnalysisImage*>(AnalysisGpuAccess::Get(frame).resource.get());
  if (context == EGL_NO_CONTEXT || (resource.capture_context != EGL_NO_CONTEXT && context != resource.capture_context))
    return AnalysisResult<void>::Failure({AnalysisErrorCode::WrongThread, "The analysis frame requires a compatible EGL context."});

  const auto fences = FindFenceFunctions();
  if (!fences) return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, "EGL fence synchronization is unavailable."});
  const auto display = eglGetCurrentDisplay();
  const auto hold = AnalysisGpuAccess::HoldForSubmission(frame);
  if (!hold) return AnalysisResult<void>::Failure({AnalysisErrorCode::Busy, "The analysis frame already has a GPU submission."});
  auto image = resource.image;
  if (resource.snapshot) {
    try {
      image.texture_name = resource.snapshot->ImportCurrent();
    } catch (const std::exception& error) {
      return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, error.what()});
    }
  }

  bool encoded = true;
  try {
    encode(image);
  } catch (...) {
    encoded = false;
  }
  // Delete the imported texture name on this context and keep the backing image through the fence.
  if (resource.snapshot) glDeleteTextures(1, &image.texture_name);
  const auto fence = fences.create(display, EGL_SYNC_FENCE_KHR, nullptr);
  if (fence == EGL_NO_SYNC_KHR) glFinish();
  else glFlush();

  const auto finish = [hold, display, fence, fences, encoded, completed = std::move(completed)] {
    const auto waited = fence == EGL_NO_SYNC_KHR || fences.wait(display, fence, 0, EGL_FOREVER_KHR) == EGL_CONDITION_SATISFIED_KHR;
    if (fence != EGL_NO_SYNC_KHR) fences.destroy(display, fence);
    if (!completed) return;
    try {
      if (!waited) completed(AnalysisResult<void>::Failure({AnalysisErrorCode::DeviceLost, "The EGL analysis fence failed."}));
      else if (!encoded) completed(AnalysisResult<void>::Failure({AnalysisErrorCode::CallbackFailed, "The analysis encoder failed."}));
      else completed(AnalysisResult<void>::Success());
    } catch (...) {}
  };
  try {
    std::thread(finish).detach();
  } catch (...) {
    finish();
  }
  return AnalysisResult<void>::Success();
}

} // namespace huxerui::camera::detail

namespace huxerui::android {
camera::AnalysisResult<void> SubmitAnalysisGl(const camera::AnalysisGpuFrame& frame, const AnalysisGlEncoder& encode,
                                             camera::AnalysisGpuCompletion completed) {
  return camera::detail::SubmitGl(frame, encode, std::move(completed));
}
} // namespace huxerui::android
