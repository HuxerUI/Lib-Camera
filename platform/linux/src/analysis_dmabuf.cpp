#include <huxerui/linux/camera_analysis.h>

#include "analysis_dmabuf.h"
#include "camera_analysis_internal.h"

#if defined(HUXERUI_CAMERA_DMA_BUF_EGL)
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include <string_view>
#include <thread>
#endif

namespace huxerui::linux {

camera::AnalysisResult<void> SubmitAnalysisDmaBufEgl(const camera::AnalysisGpuFrame& frame,
                                                     const AnalysisDmaBufEncoder& encode,
                                                     camera::AnalysisGpuCompletion completed) {
  using camera::AnalysisErrorCode;
  using camera::AnalysisResult;
#if !defined(HUXERUI_CAMERA_DMA_BUF_EGL)
  static_cast<void>(frame);
  static_cast<void>(encode);
  static_cast<void>(completed);
  return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, "The library was built without EGL DMA-BUF import."});
#else
  if (!encode || frame.Interop() != camera::AnalysisGpuInterop::DmaBufEgl)
    return AnalysisResult<void>::Failure({AnalysisErrorCode::InvalidArgument, "A DMA-BUF analysis frame and encoder are required."});
  const auto display = eglGetCurrentDisplay();
  if (display == EGL_NO_DISPLAY || eglGetCurrentContext() == EGL_NO_CONTEXT)
    return AnalysisResult<void>::Failure({AnalysisErrorCode::WrongThread, "DMA-BUF analysis requires a current EGL context."});

  const auto* egl_extensions = eglQueryString(display, EGL_EXTENSIONS);
  const auto* gl_extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
  const auto has = [](const char* extensions, std::string_view name) {
    return extensions && std::string_view(extensions).find(name) != std::string_view::npos;
  };
  auto create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
  auto destroy_image = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
  auto bind_image = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
  auto create_fence = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(eglGetProcAddress("eglCreateSyncKHR"));
  auto wait_fence = reinterpret_cast<PFNEGLCLIENTWAITSYNCKHRPROC>(eglGetProcAddress("eglClientWaitSyncKHR"));
  auto destroy_fence = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(eglGetProcAddress("eglDestroySyncKHR"));
  if (!has(egl_extensions, "EGL_EXT_image_dma_buf_import") || !has(egl_extensions, "EGL_KHR_fence_sync") ||
      !has(gl_extensions, "GL_OES_EGL_image_external") || !create_image || !destroy_image || !bind_image ||
      !create_fence || !wait_fence || !destroy_fence)
    return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, "The EGL context cannot import and synchronize DMA-BUF."});

  const auto hold = camera::detail::AnalysisGpuAccess::HoldForSubmission(frame);
  if (!hold) return AnalysisResult<void>::Failure({AnalysisErrorCode::Busy, "The analysis frame already has a GPU submission."});
  const auto& data = camera::detail::AnalysisGpuAccess::Get(frame);
  const auto& buffer = *static_cast<const camera::detail::AnalysisDmaBuf*>(data.resource.get());
  std::vector<EGLint> attributes{
      EGL_WIDTH, static_cast<EGLint>(data.image.pixel_width), EGL_HEIGHT, static_cast<EGLint>(data.image.pixel_height),
      EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(buffer.fourcc), EGL_DMA_BUF_PLANE0_FD_EXT, buffer.fd,
      EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0, EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(buffer.stride)};
  if (buffer.nv12) {
    const auto offset = static_cast<EGLint>(buffer.stride * static_cast<std::uint64_t>(data.image.pixel_height));
    const std::initializer_list<EGLint> chroma{
        EGL_DMA_BUF_PLANE1_FD_EXT, buffer.fd, EGL_DMA_BUF_PLANE1_OFFSET_EXT, offset,
        EGL_DMA_BUF_PLANE1_PITCH_EXT, static_cast<EGLint>(buffer.stride)};
    attributes.insert(attributes.end(), chroma);
  }
  attributes.push_back(EGL_NONE);
  const auto image = create_image(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
  if (image == EGL_NO_IMAGE_KHR)
    return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, "Cannot import the camera DMA-BUF."});
  GLuint texture = 0;
  GLint previous = 0;
  glGetIntegerv(GL_TEXTURE_BINDING_EXTERNAL_OES, &previous);
  glGenTextures(1, &texture);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  bind_image(GL_TEXTURE_EXTERNAL_OES, image);
  const auto error = glGetError();
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, static_cast<GLuint>(previous));
  if (!texture || error != GL_NO_ERROR) {
    if (texture) glDeleteTextures(1, &texture);
    destroy_image(display, image);
    return AnalysisResult<void>::Failure({AnalysisErrorCode::Unavailable, "Cannot bind the imported DMA-BUF texture."});
  }

  bool encoded = true;
  const AnalysisGlImage input{texture, GL_TEXTURE_EXTERNAL_OES, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, true};
  try {
    encode(std::span(&input, 1));
  } catch (...) {
    encoded = false;
  }
  glDeleteTextures(1, &texture);
  const auto fence = create_fence(display, EGL_SYNC_FENCE_KHR, nullptr);
  if (fence == EGL_NO_SYNC_KHR) glFinish();
  else glFlush();

  // Hold the EGL image and driver buffer through the fence before allowing the buffer to be requeued.
  const auto finish = [hold, display, fence, image, wait_fence, destroy_fence, destroy_image,
                       encoded, completed = std::move(completed)] {
    const bool ready = fence == EGL_NO_SYNC_KHR || wait_fence(display, fence, 0, EGL_FOREVER_KHR) == EGL_CONDITION_SATISFIED_KHR;
    if (fence != EGL_NO_SYNC_KHR) destroy_fence(display, fence);
    destroy_image(display, image);
    if (!completed) return;
    try {
      if (!ready) completed(AnalysisResult<void>::Failure({AnalysisErrorCode::DeviceLost, "The EGL analysis fence failed."}));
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
#endif
}

} // namespace huxerui::linux
