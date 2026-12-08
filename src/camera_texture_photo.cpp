#include "camera_texture_photo.h"

#include <mutex>
#include <utility>

#include <huxerui/external_texture.h>

namespace huxerui::camera::detail {
namespace {

Task<CameraResult<ImageAsset>> EncodePhoto(Task<std::optional<Bitmap>> snapshot, PhotoOptions options) {
  try {
    auto bitmap = co_await std::move(snapshot);
    if (!bitmap) {
      co_return CameraResult<ImageAsset>::Failure({CameraErrorCode::NotReady, "No camera frame is available yet."});
    }
    if (options.mirror == MirrorMode::On) {
      const auto width = bitmap->PixelWidth();
      const Transform2D mirror{.m11 = -1.0F, .translate_x = static_cast<float>(width)};
      *bitmap = bitmap->Transform(mirror, width, bitmap->PixelHeight(), ImageSampling::Nearest);
    }
    auto jpeg = co_await bitmap->EncodeAsync({.format = ImageFormat::Jpeg, .jpeg_quality = options.jpeg_quality});
    co_return CameraResult<ImageAsset>::Success(ImageAsset::FromEncoded(std::move(jpeg)));
  } catch (const std::exception& error) {
    co_return CameraResult<ImageAsset>::Failure({CameraErrorCode::CaptureFailed, error.what()});
  }
}

} // namespace

struct TexturePhotoCapture::Pending {
  std::mutex mutex;
  bool finished = false;
  std::function<void()> stopped;
};

void TexturePhotoCapture::Capture(std::shared_ptr<ExternalTexture> texture, PhotoOptions options,
                                  std::function<void(CameraResult<ImageAsset>)> completed) {
  if (!texture) {
    completed(CameraResult<ImageAsset>::Failure({CameraErrorCode::NotReady, "No camera frame is available yet."}));
    return;
  }
  if (!pending_.expired()) {
    completed(CameraResult<ImageAsset>::Failure(
        {CameraErrorCode::OperationInProgress, "A photo capture is already in progress."}));
    return;
  }
  if (options.flash_mode != FlashMode::Off) {
    completed(CameraResult<ImageAsset>::Failure({CameraErrorCode::Unavailable, "The requested flash mode is unavailable."}));
    return;
  }
  auto pending = std::make_shared<Pending>();
  auto snapshot = texture->SnapshotAsync();
  UseApplicationTaskScope().Launch(Run(pending, std::move(snapshot), options, std::move(completed)));
  pending_ = pending;
}

std::function<void()> TexturePhotoCapture::AfterCleanup(std::function<void()> stopped) const {
  auto pending = pending_.lock();
  if (!pending || !stopped) return stopped;
  return [pending = std::move(pending), stopped = std::move(stopped)]() mutable {
    {
      std::lock_guard lock(pending->mutex);
      if (!pending->finished) {
        pending->stopped = std::move(stopped);
        return;
      }
    }
    stopped();
  };
}

Task<void> TexturePhotoCapture::Run(std::shared_ptr<Pending> pending, Task<std::optional<Bitmap>> snapshot,
                                    PhotoOptions options, std::function<void(CameraResult<ImageAsset>)> completed) {
  completed(co_await EncodePhoto(std::move(snapshot), options));
  std::function<void()> stopped;
  {
    std::lock_guard lock(pending->mutex);
    pending->finished = true;
    stopped = std::move(pending->stopped);
  }
  if (stopped) stopped();
}

} // namespace huxerui::camera::detail
