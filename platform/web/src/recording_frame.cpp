#include "camera_recording_frame.h"

#include <huxerui/web/external_texture.h>

namespace huxerui::camera::detail {

media::CodecResult<RecordingVideoSource> AcquireRecordingFrame(
    const std::shared_ptr<ExternalTexture>& texture, media::MediaTimestamp pts) {
  using namespace media;
  const auto* source = dynamic_cast<const web::VideoFrameTexture*>(texture.get());
  if (!source) {
    return CodecResult<VideoFrame>::Failure(
        {CodecErrorCode::Unsupported, "Expected a published Web VideoFrameTexture for recording."});
  }
  const auto frame = source->AcquireFrame();
  if (frame.isNull() || frame.isUndefined()) {
    return CodecResult<VideoFrame>::Failure({CodecErrorCode::InvalidState, "No published browser frame to record."});
  }
  const auto width = frame["displayWidth"].as<std::uint32_t>();
  const auto height = frame["displayHeight"].as<std::uint32_t>();
  frame.call<void>("close");
  return MakeVideoFrame(texture, {.width = width, .height = height, .visible = {0, 0, width, height},
                                 .pixel_format = VideoPixelFormat::Opaque}, pts);
}

} // namespace huxerui::camera::detail
