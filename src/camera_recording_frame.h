#pragma once

#include <huxerui/camera.h>
#include <huxerui/media_codec.h>

#if defined(__linux__) && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
#include <huxerui/linux/external_texture.h>
#endif

namespace huxerui::camera::detail {

#if defined(__linux__) && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
struct RecordingVideoSource {
  std::shared_ptr<const linux::GdkFrame> frame;
  media::MediaTimestamp pts;
};

/// Publishes premultiplied RGBA pixels with immutable storage shared by preview and recording.
void PublishLinuxRgbaFrame(linux::GdkTexture& texture, int width, int height, std::span<const std::byte> rgba);

/// Converts a retained GDK texture to NV12 on the recording worker.
media::CodecResult<media::VideoFrame> ConvertRecordingFrame(const RecordingVideoSource& source);
#else
using RecordingVideoSource = media::VideoFrame;
#endif

/// @brief Acquires a retained frame in a format accepted by the platform video encoder.
///
/// Call on the frame queue before the next texture publication. The retained frame can be moved to the
/// recording worker and submitted after capture advances.
/// @param texture Texture with a completed publication for this frame.
/// @param pts Presentation timestamp associated with the publication.
/// @return A retained encoder input frame or a codec error describing why acquisition failed.
media::CodecResult<RecordingVideoSource> AcquireRecordingFrame(
    const std::shared_ptr<ExternalTexture>& texture, media::MediaTimestamp pts);

} // namespace huxerui::camera::detail
