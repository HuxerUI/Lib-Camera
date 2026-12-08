#include "camera_internal.h"
#include "camera_recording_frame.h"
#include "camera_texture_photo.h"
#include "analysis_dmabuf.h"

#include <linux/videodev2.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <thread>
#include <utility>

#include <huxerui/linux/external_texture.h>

namespace huxerui::camera::detail {
namespace {

constexpr std::uint64_t video_stream = 1;
const AnalysisCandidate direct_luma{AnalysisInput::DirectLuma,
    {AnalysisAccess::Cpu, AnalysisPixelFormat::Luma8, {}, AnalysisRetention::Scoped, {}}, true};
const AnalysisCandidate copied_luma{AnalysisInput::CopiedLuma,
    {AnalysisAccess::Cpu, AnalysisPixelFormat::Luma8, {}, AnalysisRetention::Retainable, {.cpu_copy = true}}};
const AnalysisCandidate direct_nv12{{},
    {AnalysisAccess::Cpu, AnalysisPixelFormat::NV12, {}, AnalysisRetention::Scoped, {}}, true};
const AnalysisCandidate direct_yuy2{{},
    {AnalysisAccess::Cpu, AnalysisPixelFormat::YUY2, {}, AnalysisRetention::Scoped, {}}, true};

std::vector<AnalysisCandidate> CpuCandidates(std::uint32_t format, bool can_borrow) {
  std::vector<AnalysisCandidate> candidates{copied_luma};
  if (can_borrow) {
    candidates.push_back(direct_luma);
    if (format == V4L2_PIX_FMT_NV12) candidates.push_back(direct_nv12);
    if (format == V4L2_PIX_FMT_YUYV) candidates.push_back(direct_yuy2);
  }
  return candidates;
}

std::optional<AnalysisCandidate> DmaBufCandidate(std::uint32_t format) {
#if defined(HUXERUI_CAMERA_DMA_BUF_EGL)
  if (format == V4L2_PIX_FMT_NV12 || format == V4L2_PIX_FMT_YUYV) {
    const auto pixel_format = format == V4L2_PIX_FMT_NV12 ? AnalysisPixelFormat::NV12 : AnalysisPixelFormat::YUY2;
    return AnalysisCandidate{AnalysisInput::DirectGpu,
        {AnalysisAccess::Gpu, pixel_format, AnalysisGpuInterop::DmaBufEgl, AnalysisRetention::Scoped, {}}, true};
  }
#else
  static_cast<void>(format);
#endif
  return {};
}

int Control(int device, unsigned long operation, void* argument) {
  int result;
  do {
    result = ioctl(device, operation, argument);
  } while (result < 0 && errno == EINTR);
  return result;
}

struct Device {
  int fd = -1;
  ~Device() { if (fd >= 0) close(fd); }
  Device() = default;
  explicit Device(int value) : fd(value) {}
  Device(const Device&) = delete;
  Device& operator=(const Device&) = delete;
};

std::optional<CameraDevice> Describe(const std::filesystem::path& path) {
  Device device(open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
  if (device.fd < 0) return {};
  v4l2_capability capabilities{};
  if (Control(device.fd, VIDIOC_QUERYCAP, &capabilities) < 0) return {};
  const auto flags = capabilities.capabilities & V4L2_CAP_DEVICE_CAPS
      ? capabilities.device_caps : capabilities.capabilities;
  if (!(flags & V4L2_CAP_VIDEO_CAPTURE) || !(flags & V4L2_CAP_STREAMING)) return {};
  const auto label = std::string(reinterpret_cast<const char*>(capabilities.card),
      strnlen(reinterpret_cast<const char*>(capabilities.card), sizeof(capabilities.card)));
  return CameraDevice{path.string(), label.empty() ? path.filename().string() : label, {}};
}

std::vector<CameraDevice> Devices() {
  std::vector<CameraDevice> devices;
  std::error_code error;
  for (std::filesystem::directory_iterator iterator("/dev", error), end; !error && iterator != end; iterator.increment(error)) {
    const auto& path = iterator->path();
    auto name = path.filename().string();
    if (!name.starts_with("video") || name.size() == 5 ||
        !std::ranges::all_of(std::string_view(name).substr(5), [](char value) { return value >= '0' && value <= '9'; }))
      continue;
    if (auto device = Describe(path)) devices.push_back(std::move(*device));
  }
  std::ranges::sort(devices, {}, &CameraDevice::id);
  return devices;
}

struct Mapping {
  void* data = MAP_FAILED;
  std::size_t length = 0;
  int export_fd = -1;
};

class CaptureBuffers final {
public:
  explicit CaptureBuffers(int fd) : device(fd) {}
  ~CaptureBuffers() {
    if (streaming) {
      auto type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      Control(device.fd, VIDIOC_STREAMOFF, &type);
    }
    for (const auto& mapping : mappings) {
      if (mapping.export_fd >= 0) close(mapping.export_fd);
      if (mapping.data != MAP_FAILED) munmap(mapping.data, mapping.length);
    }
  }

  bool Start() {
    v4l2_requestbuffers request{};
    request.count = 6;
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    request.memory = V4L2_MEMORY_MMAP;
    if (Control(device.fd, VIDIOC_REQBUFS, &request) < 0 || request.count < 2) return false;
    mappings.resize(request.count);
    returned.resize(request.count);
    for (std::uint32_t index = 0; index < request.count; ++index) {
      v4l2_buffer buffer{};
      buffer.index = index;
      buffer.type = request.type;
      buffer.memory = request.memory;
      if (Control(device.fd, VIDIOC_QUERYBUF, &buffer) < 0) return false;
      auto& mapping = mappings[index];
      mapping.length = buffer.length;
      mapping.data = mmap(nullptr, buffer.length, PROT_READ | PROT_WRITE, MAP_SHARED, device.fd, buffer.m.offset);
      if (mapping.data == MAP_FAILED || !Queue(index)) return false;
    }
    auto type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    streaming = Control(device.fd, VIDIOC_STREAMON, &type) == 0;
    return streaming;
  }

  bool Export() {
#if defined(HUXERUI_CAMERA_DMA_BUF_EGL)
    for (std::uint32_t index = 0; index < mappings.size(); ++index) {
      v4l2_exportbuffer export_buffer{};
      export_buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      export_buffer.index = index;
      export_buffer.flags = O_CLOEXEC | O_RDONLY;
      if (Control(device.fd, VIDIOC_EXPBUF, &export_buffer) < 0) {
        for (auto& mapping : mappings) {
          if (mapping.export_fd >= 0) close(std::exchange(mapping.export_fd, -1));
        }
        return false;
      }
      mappings[index].export_fd = export_buffer.fd;
    }
    return true;
#else
    return false;
#endif
  }

  bool CanBorrow() {
    std::lock_guard lock(mutex);
    // Keep two buffers available to the capture loop while loans are outstanding.
    return borrowed + 2 < mappings.size();
  }

  void Borrow() {
    std::lock_guard lock(mutex);
    ++borrowed;
  }

  void Return(std::uint32_t index) {
    // CPU and GPU readers can release on other threads. The capture loop issues QBUF.
    std::lock_guard lock(mutex);
    returned[index] = true;
    --borrowed;
    changed.notify_all();
  }

  void Drain() {
    std::unique_lock lock(mutex);
    changed.wait(lock, [&] { return borrowed == 0; });
  }

  bool QueueReturned() {
    for (std::uint32_t index = 0; index < returned.size(); ++index) {
      bool pending;
      {
        std::lock_guard lock(mutex);
        pending = returned[index];
        returned[index] = false;
      }
      if (pending && !Queue(index)) return false;
    }
    return true;
  }

  bool Queue(std::uint32_t index) {
    v4l2_buffer buffer{};
    buffer.index = index;
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buffer.memory = V4L2_MEMORY_MMAP;
    return Control(device.fd, VIDIOC_QBUF, &buffer) == 0;
  }

  Device device;
  std::vector<Mapping> mappings;

private:
  std::mutex mutex;
  std::condition_variable changed;
  std::vector<bool> returned;
  std::size_t borrowed = 0;
  bool streaming = false;
};

struct BufferLoan {
  std::shared_ptr<CaptureBuffers> owner;
  std::uint32_t index;
  ~BufferLoan() { owner->Return(index); }
};

std::optional<FrameRateRange> ConfigureRate(int device, std::optional<double> preferred) {
  v4l2_streamparm parameters{};
  parameters.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (Control(device, VIDIOC_G_PARM, &parameters) < 0) return {};
  auto& capture = parameters.parm.capture;
  if (preferred && (capture.capability & V4L2_CAP_TIMEPERFRAME)) {
    capture.timeperframe = {1000, static_cast<std::uint32_t>(std::clamp(*preferred * 1000, 1.0, 1'000'000.0))};
    if (Control(device, VIDIOC_S_PARM, &parameters) < 0 && Control(device, VIDIOC_G_PARM, &parameters) < 0)
      return {};
  }
  if (!capture.timeperframe.numerator || !capture.timeperframe.denominator) return {};
  const double fps = static_cast<double>(capture.timeperframe.denominator) / capture.timeperframe.numerator;
  return FrameRateRange{fps, fps};
}

std::optional<v4l2_pix_format> NegotiateFormat(int device, const CapturePreferences& preferences,
                                               std::uint32_t format, unsigned long operation) {
  v4l2_format request{};
  request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  request.fmt.pix.width = preferences.pixel_width ? preferences.pixel_width : 1280;
  request.fmt.pix.height = preferences.pixel_height ? preferences.pixel_height : 720;
  request.fmt.pix.pixelformat = format;
  request.fmt.pix.field = V4L2_FIELD_NONE;
  if (Control(device, operation, &request) < 0 || request.fmt.pix.pixelformat != format) return {};
  const auto& pixels = request.fmt.pix;
  const auto row_bytes = pixels.width * (format == V4L2_PIX_FMT_YUYV ? 2ull : 1ull);
  if (!pixels.width || !pixels.height || pixels.width > 8192 || pixels.height > 8192 ||
      pixels.bytesperline < row_bytes || (format == V4L2_PIX_FMT_YUYV && pixels.width % 2) ||
      (format == V4L2_PIX_FMT_NV12 && (pixels.width % 2 || pixels.height % 2))) return {};
  return pixels;
}

std::optional<v4l2_pix_format> ConfigureFormat(int device, const CapturePreferences& preferences,
                                               AnalysisHub* analysis, std::uint64_t run) {
  const auto formats = analysis ? std::array{V4L2_PIX_FMT_NV12, V4L2_PIX_FMT_GREY, V4L2_PIX_FMT_YUYV}
                                : std::array{V4L2_PIX_FMT_YUYV, V4L2_PIX_FMT_NV12, V4L2_PIX_FMT_GREY};
  if (analysis) {
    std::vector<AnalysisSource> alternatives;
    // Compare formats before allocating buffers. Drivers without TRY_FMT can negotiate through S_FMT.
    for (auto format : formats) {
      auto pixels = NegotiateFormat(device, preferences, format, VIDIOC_TRY_FMT);
      if (!pixels) pixels = NegotiateFormat(device, preferences, format, VIDIOC_S_FMT);
      if (!pixels) continue;
      auto candidates = CpuCandidates(format, true);
      if (auto gpu = DmaBufCandidate(format)) candidates.push_back(*gpu);
      alternatives.push_back({format, {pixels->width, pixels->height, {}}, AnalysisDispatch::Worker,
                              std::move(candidates)});
    }
    if (const auto preferred = analysis->PreferredSource(run, alternatives)) {
      if (auto pixels = NegotiateFormat(device, preferences, static_cast<std::uint32_t>(*preferred), VIDIOC_S_FMT))
        return pixels;
    }
  }
  for (auto format : formats) {
    if (auto pixels = NegotiateFormat(device, preferences, format, VIDIOC_S_FMT)) return pixels;
  }
  return {};
}

void ConvertPreview(std::span<const std::byte> input, const v4l2_pix_format& format, std::vector<std::byte>& output) {
  const auto* bytes = reinterpret_cast<const unsigned char*>(input.data());
  const bool nv12 = format.pixelformat == V4L2_PIX_FMT_NV12;
  const bool packed = format.pixelformat == V4L2_PIX_FMT_YUYV;
  const bool full = format.quantization == V4L2_QUANTIZATION_FULL_RANGE;
  const auto luma_size = static_cast<std::size_t>(format.bytesperline) * format.height;
  auto* dest = output.data();
  for (std::uint32_t y = 0; y < format.height; ++y) {
    const auto* row = bytes + static_cast<std::size_t>(format.bytesperline) * y;
    const auto* uv = nv12 ? bytes + luma_size + static_cast<std::size_t>(format.bytesperline) * (y / 2) : nullptr;
    for (std::uint32_t x = 0; x < format.width; ++x, dest += 4) {
      const int sample = row[packed ? 2 * x : x];
      if (!packed && !nv12) {
        dest[0] = dest[1] = dest[2] = static_cast<std::byte>(sample);
      } else {
        const auto pair = x & ~1u;
        const int u = (nv12 ? uv[pair] : row[2 * pair + 1]) - 128;
        const int v = (nv12 ? uv[pair + 1] : row[2 * pair + 3]) - 128;
        const int luma = full ? 256 * sample : 298 * std::max(sample - 16, 0);
        dest[0] = static_cast<std::byte>(std::clamp((luma + (full ? 359 : 409) * v + 128) >> 8, 0, 255));
        dest[1] = static_cast<std::byte>(std::clamp((luma - (full ? 88 : 100) * u - (full ? 183 : 208) * v + 128) >> 8, 0, 255));
        dest[2] = static_cast<std::byte>(std::clamp((luma + (full ? 454 : 516) * u + 128) >> 8, 0, 255));
      }
      dest[3] = std::byte{255};
    }
  }
}

class CaptureRun final {
public:
  CaptureRun(CameraBackend::StatusCallback changed, std::shared_ptr<FramePipeline> frames)
      : changed_(std::move(changed)), frames_(std::move(frames)) {}

  std::shared_ptr<ExternalTexture> PhotoTexture() {
    std::lock_guard lock(mutex_);
    return stopping_ ? nullptr : photo_texture_;
  }

  void Stop(std::function<void()> completed) {
    std::unique_lock lock(mutex_);
    stopping_ = true;
    if (!finished_) {
      if (completed) completed_.push_back(std::move(completed));
      return;
    }
    lock.unlock();
    if (completed) completed();
  }

  void Run(std::optional<std::string> requested_id, CapturePreferences preferred) {
    try {
      Capture(std::move(requested_id), preferred);
    } catch (const CameraError& error) {
      Publish({.state = SessionState::Failed, .error = error});
    } catch (const std::exception& error) {
      Publish({.state = SessionState::Failed, .error = CameraError{CameraErrorCode::CaptureFailed, error.what()}});
    }
    std::vector<std::function<void()>> completed;
    {
      std::lock_guard lock(mutex_);
      finished_ = true;
      photo_texture_.reset();
      completed.swap(completed_);
    }
    for (const auto& callback : completed) callback();
  }

private:
  void Publish(CameraStatus status, Rect crop = full_texture_crop) {
    if (!stopping_) changed_(std::move(status), crop);
  }

  void Capture(std::optional<std::string> requested, const CapturePreferences& preferred) {
    if (!requested) {
      const auto devices = Devices();
      if (devices.empty()) throw CameraError{CameraErrorCode::DeviceNotFound, "No V4L2 camera is available."};
      requested = devices.front().id;
    } else if (std::filesystem::path(*requested).parent_path() != "/dev" ||
               !std::filesystem::path(*requested).filename().string().starts_with("video")) {
      throw CameraError{CameraErrorCode::DeviceNotFound, "The camera ID is not a V4L2 device."};
    }
    auto buffers = std::make_shared<CaptureBuffers>(open(requested->c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
    if (buffers->device.fd < 0) {
      const auto failure = errno == EACCES || errno == EPERM ? CameraErrorCode::PermissionDenied :
          errno == EBUSY ? CameraErrorCode::DeviceBusy : CameraErrorCode::DeviceNotFound;
      throw CameraError{failure, "Cannot open the V4L2 camera."};
    }
    auto* analysis = frames_ ? frames_->Analysis() : nullptr;
    const auto run = frames_ ? frames_->AnalysisRun() : 0;
    const int fd = buffers->device.fd;
    const auto format = ConfigureFormat(fd, preferred, analysis, run);
    if (!format) throw CameraError{CameraErrorCode::ConfigurationFailed, "The V4L2 camera has no supported capture format."};
    const CaptureFormat capture{format->width, format->height, ConfigureRate(fd, preferred.fps)};
    if (!buffers->Start()) throw CameraError{CameraErrorCode::CaptureFailed, "Cannot start V4L2 streaming."};

    const bool nv12 = format->pixelformat == V4L2_PIX_FMT_NV12;
    const bool packed = format->pixelformat == V4L2_PIX_FMT_YUYV;
    const auto stride = static_cast<std::size_t>(format->bytesperline);
    const auto luma_size = stride * format->height;
    const auto size = nv12 ? luma_size + stride * (format->height / 2 - 1) + format->width
        : stride * (format->height - 1) + format->width * (packed ? 2u : 1u);
    const auto range = format->quantization == V4L2_QUANTIZATION_FULL_RANGE ? media::ColorRange::Full
        : format->quantization == V4L2_QUANTIZATION_LIM_RANGE ? media::ColorRange::Limited : media::ColorRange::Unknown;
    const auto texture = std::make_shared<linux::GdkTexture>(
        Size{static_cast<float>(format->width), static_cast<float>(format->height)});
    {
      std::lock_guard lock(mutex_);
      photo_texture_ = texture;
    }
    std::vector<std::byte> rgba(static_cast<std::size_t>(format->width) * format->height * 4);
    FrameProducer producer;
    std::optional<ProcessedFrame> published;
    if (analysis) {
      const bool can_borrow = buffers->mappings.size() > 2;
      auto candidates = CpuCandidates(format->pixelformat, can_borrow);
      if (const auto gpu = DmaBufCandidate(format->pixelformat);
          can_borrow && gpu && analysis->AcceptsCandidate(run, *gpu) && buffers->Export())
        candidates.push_back(*gpu);
      frames_->ConfigureAnalysisSource({video_stream, capture, AnalysisDispatch::Worker, std::move(candidates)});
    }

    try {
      while (!stopping_) {
        if (!buffers->QueueReturned()) throw CameraError{CameraErrorCode::DeviceDisconnected, "Cannot return a V4L2 buffer."};
        pollfd descriptor{fd, POLLIN, 0};
        const auto polled = poll(&descriptor, 1, 30);
        if (polled < 0 && errno != EINTR)
          throw CameraError{CameraErrorCode::DeviceDisconnected, "Cannot poll the V4L2 camera."};
        if (polled <= 0) continue;
        if (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL))
          throw CameraError{CameraErrorCode::DeviceDisconnected, "The V4L2 camera disconnected."};
        v4l2_buffer sample{};
        sample.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        sample.memory = V4L2_MEMORY_MMAP;
        if (Control(fd, VIDIOC_DQBUF, &sample) < 0) {
          if (errno == EAGAIN) continue;
          throw CameraError{CameraErrorCode::DeviceDisconnected, "Cannot dequeue the V4L2 camera buffer."};
        }
        if (sample.index >= buffers->mappings.size())
          throw CameraError{CameraErrorCode::CaptureFailed, "The V4L2 camera returned an invalid buffer."};
        const auto& mapped = buffers->mappings[sample.index];
        bool loan_owns_return = false;
        if (!(sample.flags & V4L2_BUF_FLAG_ERROR) && sample.bytesused >= size && sample.bytesused <= mapped.length) {
          const std::span pixels(static_cast<const std::byte*>(mapped.data), static_cast<std::size_t>(sample.bytesused));
          const auto time = std::chrono::seconds(sample.timestamp.tv_sec) + std::chrono::microseconds(sample.timestamp.tv_usec);
          // All borrowed representations of this dequeued buffer share one return.
          std::shared_ptr<BufferLoan> loan;
          if (analysis) analysis->Offer(run, video_stream, time, [&](auto& frame, auto candidates) {
            for (const auto& candidate : candidates) {
              auto image = AnalysisImage(candidate.representation.format, format->width, format->height);
              image.range = range;
              image.preview_mapping = frames_->PreviewMapping({.texture = texture}, format->width, format->height);
              if (candidate.input == AnalysisInput::CopiedLuma) {
                auto copy = std::make_shared<std::vector<std::byte>>(static_cast<std::size_t>(format->width) * format->height);
                for (std::uint32_t y = 0; y < format->height; ++y) {
                  const auto row = pixels.subspan(stride * y);
                  for (std::uint32_t x = 0; x < format->width; ++x)
                    (*copy)[static_cast<std::size_t>(y) * format->width + x] = row[x * (packed ? 2 : 1)];
                }
                SetAnalysisBytes(frame, image, std::move(copy), 1);
                continue;
              }
              if (!loan) {
                if (!buffers->CanBorrow()) return;
                loan = std::make_shared<BufferLoan>();
                loan->owner = buffers;
                loan->index = sample.index;
                buffers->Borrow();
                loan_owns_return = true;
              }
              if (candidate.representation.access == AnalysisAccess::Gpu) {
                auto resource = std::make_shared<AnalysisDmaBuf>(
                    AnalysisDmaBuf{loan, mapped.export_fd, format->pixelformat, format->bytesperline, nv12});
                frame.gpu = AnalysisGpuData{image, AnalysisGpuInterop::DmaBufEgl, std::move(resource)};
                continue;
              }
              std::array<AnalysisPlaneView, 2> planes{};
              const bool yuy2 = image.format == AnalysisPixelFormat::YUY2;
              planes[0] = {pixels, 0, static_cast<std::ptrdiff_t>(stride), yuy2 ? 4u : packed ? 2u : 1u,
                           yuy2 ? format->width / 2 : format->width, format->height, 8, 0};
              const bool full_nv12 = image.format == AnalysisPixelFormat::NV12;
              if (full_nv12) planes[1] = {pixels.subspan(luma_size), 0, static_cast<std::ptrdiff_t>(stride), 2,
                                         format->width / 2, format->height / 2, 8, 0};
              frame.map_cpu = [loan, planes, image, full_nv12](const AnalysisCpuVisitor& visit) {
                visit(image, std::span(planes).first(full_nv12 ? 2 : 1));
                return AnalysisResult<void>::Success();
              };
            }
          }, sample.sequence);
          ConvertPreview(pixels, *format, rgba);
          PublishLinuxRgbaFrame(*texture, static_cast<int>(format->width), static_cast<int>(format->height), rgba);
          if (frames_) {
            const auto synchronized_time = (sample.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) ==
                V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC ? std::optional{time} : std::nullopt;
            auto processed = frames_->Process(producer, {.texture = texture}, time, format->width, format->height,
                                              synchronized_time);
            if (!processed.Succeeded()) throw processed.Error();
            if (processed.Value().output.texture && processed.Value() != published) {
              published = std::move(processed).Value();
              Publish({.state = SessionState::Running, .preview = published->output, .capture_format = capture,
                       .actual_device_id = requested, .preview_geometry_revision = published->preview_geometry_revision},
                      published->source_crop);
            }
          }
        }
        if (!loan_owns_return && !buffers->Queue(sample.index))
          throw CameraError{CameraErrorCode::DeviceDisconnected, "Cannot requeue the V4L2 camera buffer."};
      }
    } catch (...) {
      if (analysis) analysis->SetState(AnalysisState::Stopping);
      buffers->Drain();
      texture->Finish();
      throw;
    }
    if (analysis) analysis->SetState(AnalysisState::Stopping);
    buffers->Drain();
    texture->Finish();
  }

  CameraBackend::StatusCallback changed_;
  std::shared_ptr<FramePipeline> frames_;
  std::atomic<bool> stopping_ = false;
  std::mutex mutex_;
  bool finished_ = false;
  std::shared_ptr<ExternalTexture> photo_texture_;
  std::vector<std::function<void()>> completed_;
};

class LinuxCamera final : public CameraBackend {
public:
  ~LinuxCamera() override { Stop({}); }

  Task<CameraDevicesResult> EnumerateDevices() override {
    co_return co_await RunWorker([] { return CameraDevicesResult::Success(Devices()); });
  }

  bool AuthorizesOnStart() const override { return true; }

  void Start(std::optional<Facing> facing, std::optional<std::string> device_id,
             CapturePreferences preferred, StatusCallback changed) override {
    if (facing) {
      changed({.state = SessionState::Failed,
               .error = CameraError{CameraErrorCode::DeviceNotFound, "V4L2 devices do not expose a verified facing."}},
              full_texture_crop);
      return;
    }
    run_ = std::make_shared<CaptureRun>(std::move(changed), frame_pipeline_);
    std::thread([run = run_, device = std::move(device_id), preferred] { run->Run(device, preferred); }).detach();
  }

  void Stop(std::function<void()> completed) override {
    completed = photos_.AfterCleanup(std::move(completed));
    if (auto run = std::exchange(run_, {})) run->Stop(std::move(completed));
    else if (completed) completed();
  }

  void CapturePhoto(PhotoOptions options, std::function<void(CameraResult<ImageAsset>)> completed) override {
    photos_.Capture(run_ ? run_->PhotoTexture() : nullptr, options, std::move(completed));
  }

private:
  std::shared_ptr<CaptureRun> run_;
  TexturePhotoCapture photos_;
};

} // namespace

void InstallPlatformCamera(ApplicationContext& context) {
  context.RegisterPlatformModule<std::shared_ptr<CameraBackend>>(
      camera_module_name, [](UiWindow&) -> std::shared_ptr<CameraBackend> { return std::make_shared<LinuxCamera>(); });
}

} // namespace huxerui::camera::detail
