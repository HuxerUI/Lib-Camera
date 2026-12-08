#include "camera_recording_frame.h"

#include <algorithm>

#include <gdk/gdk.h>

namespace huxerui::camera::detail {

using namespace media;

void PublishLinuxRgbaFrame(linux::GdkTexture& texture, int width, int height, std::span<const std::byte> rgba) {
  const std::unique_ptr<GBytes, decltype(&g_bytes_unref)> bytes(g_bytes_new(rgba.data(), rgba.size()), g_bytes_unref);
  const std::unique_ptr<::GdkTexture, decltype(&g_object_unref)> frame(gdk_memory_texture_new(
      width, height, GDK_MEMORY_R8G8B8A8_PREMULTIPLIED, bytes.get(), static_cast<std::size_t>(width) * 4), g_object_unref);
  texture.Publish(frame.get());
}

CodecResult<RecordingVideoSource> AcquireRecordingFrame(
    const std::shared_ptr<ExternalTexture>& texture, MediaTimestamp pts) {
  const auto* source = dynamic_cast<const linux::GdkTexture*>(texture.get());
  auto frame = source ? source->AcquireFrame() : nullptr;
  if (!frame) {
    return CodecResult<RecordingVideoSource>::Failure(
        {CodecErrorCode::Unsupported, "Expected a published Linux GdkTexture for recording."});
  }
  const auto width = gdk_texture_get_width(frame->Texture());
  const auto height = gdk_texture_get_height(frame->Texture());
  if (width > 8192 || height > 8192 || width % 2 || height % 2) {
    return CodecResult<RecordingVideoSource>::Failure(
        {CodecErrorCode::Unsupported, "Linux recording requires even frame dimensions up to 8192 pixels."});
  }
  return CodecResult<RecordingVideoSource>::Success({std::move(frame), pts});
}

CodecResult<VideoFrame> ConvertRecordingFrame(const RecordingVideoSource& source) {
  auto* texture = source.frame->Texture();
  const auto width = static_cast<std::uint32_t>(gdk_texture_get_width(texture));
  const auto height = static_cast<std::uint32_t>(gdk_texture_get_height(texture));
  const auto luma_size = std::size_t{width} * height;
  gsize stride = std::size_t{width} * 4;
  constexpr auto rgba_format = GDK_MEMORY_R8G8B8A8_PREMULTIPLIED;
  const std::unique_ptr<GdkTextureDownloader, decltype(&gdk_texture_downloader_free)> downloader(
      gdk_texture_downloader_new(texture), gdk_texture_downloader_free);
  gdk_texture_downloader_set_format(downloader.get(), rgba_format);
  std::unique_ptr<GBytes, decltype(&g_bytes_unref)> retained_pixels(nullptr, g_bytes_unref);
  Bytes downloaded_pixels;
  const std::byte* pixels;
  if (GDK_IS_MEMORY_TEXTURE(texture) && gdk_texture_get_format(texture) == rgba_format) {
    retained_pixels.reset(gdk_texture_downloader_download_bytes(downloader.get(), &stride));
    pixels = static_cast<const std::byte*>(g_bytes_get_data(retained_pixels.get(), nullptr));
  } else {
    downloaded_pixels.resize(luma_size * 4);
    gdk_texture_downloader_download_into(downloader.get(), reinterpret_cast<guchar*>(downloaded_pixels.data()), stride);
    pixels = downloaded_pixels.data();
  }
  auto storage = std::make_shared<Bytes>(luma_size + luma_size / 2);
  const auto sample = [](int value, int low, int high) {
    return static_cast<std::byte>(std::clamp(value, low, high));
  };
  // Convert premultiplied RGB over black to limited-range BT.709 with one chroma pair per 2x2 block.
  for (std::uint32_t y = 0; y < height; y += 2) {
    for (std::uint32_t x = 0; x < width; x += 2) {
      int cb = 0;
      int cr = 0;
      for (std::uint32_t dy = 0; dy < 2; ++dy) {
        for (std::uint32_t dx = 0; dx < 2; ++dx) {
          const auto* pixel = pixels + (y + dy) * stride + (x + dx) * 4;
          const auto red = std::to_integer<int>(pixel[0]);
          const auto green = std::to_integer<int>(pixel[1]);
          const auto blue = std::to_integer<int>(pixel[2]);
          (*storage)[std::size_t{y + dy} * width + x + dx] =
              sample(16 + ((47 * red + 157 * green + 16 * blue + 128) >> 8), 16, 235);
          cb += -26 * red - 86 * green + 112 * blue;
          cr += 112 * red - 102 * green - 10 * blue;
        }
      }
      const auto chroma = luma_size + std::size_t{y / 2} * width + x;
      (*storage)[chroma] = sample(128 + ((cb + 512) >> 10), 16, 240);
      (*storage)[chroma + 1] = sample(128 + ((cr + 512) >> 10), 16, 240);
    }
  }
  const BufferReference bytes(*storage, storage);
  const VideoFormat format{.width = width, .height = height, .visible = {0, 0, width, height},
      .pixel_format = VideoPixelFormat::NV12, .primaries = ColorPrimaries::BT709, .transfer = ColorTransfer::SRGB,
      .matrix = ColorMatrix::BT709, .range = ColorRange::Limited};
  return CodecResult<VideoFrame>::Success(VideoFrame(format, source.pts, {},
      {{bytes.Slice(0, luma_size), width, 1}, {bytes.Slice(luma_size, luma_size / 2), width, 2}}));
}

} // namespace huxerui::camera::detail
