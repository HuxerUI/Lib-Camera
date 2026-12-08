#pragma once

#include <functional>
#include <memory>

#include <huxerui/camera.h>

namespace huxerui::camera::detail {

class TexturePhotoCapture {
public:
  void Capture(std::shared_ptr<ExternalTexture> texture, PhotoOptions options,
               std::function<void(CameraResult<ImageAsset>)> completed);
  std::function<void()> AfterCleanup(std::function<void()> stopped) const;

private:
  struct Pending;
  static Task<void> Run(std::shared_ptr<Pending> pending, Task<std::optional<Bitmap>> snapshot,
                        PhotoOptions options, std::function<void(CameraResult<ImageAsset>)> completed);

  std::weak_ptr<Pending> pending_;
};

} // namespace huxerui::camera::detail
