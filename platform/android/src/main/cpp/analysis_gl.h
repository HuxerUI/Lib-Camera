#pragma once

#include <EGL/egl.h>

#include <huxerui/android/camera_analysis.h>
#include <huxerui/android/external_texture.h>

namespace huxerui::camera::detail {

struct AndroidAnalysisImage {
  android::AnalysisGlImage image;
  EGLContext capture_context = EGL_NO_CONTEXT;
  std::shared_ptr<const android::GlFrame> snapshot;
};

bool HasAnalysisGlFence();

} // namespace huxerui::camera::detail
