#include "camera_internal.h"
#include "analysis_gl.h"

#include <map>

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include <huxerui/android/external_texture.h>
#include <huxerui/android/platform_registry.h>

namespace huxerui::camera::detail {
namespace {

// The platform channel passes a per-run identifier. The frame producer acquires the pipeline through JNI.
std::mutex pipeline_mutex;
std::map<std::int64_t, std::weak_ptr<FramePipeline>> pipelines;
std::int64_t next_pipeline = 0;

std::shared_ptr<FramePipeline> FindPipeline(std::int64_t id) {
  if (id == 0) return {};
  std::lock_guard lock(pipeline_mutex);
  const auto found = pipelines.find(id);
  auto frames = found == pipelines.end() ? nullptr : found->second.lock();
  if (!frames) throw std::runtime_error("The camera frame pipeline is closed.");
  return frames;
}

constexpr std::uint64_t preview_stream = 1;
constexpr std::uint64_t image_stream = 2;

const AnalysisCandidate direct_luma{AnalysisInput::DirectLuma,
    {AnalysisAccess::Cpu, AnalysisPixelFormat::Luma8, {}, AnalysisRetention::Scoped, {}}};
const AnalysisCandidate copied_luma{AnalysisInput::CopiedLuma,
    {AnalysisAccess::Cpu, AnalysisPixelFormat::Luma8, {}, AnalysisRetention::Retainable, {.cpu_copy = true}}};
const AnalysisCandidate direct_yuv{{},
    {AnalysisAccess::Cpu, AnalysisPixelFormat::Yuv420Flexible, {}, AnalysisRetention::Scoped, {}}};
const AnalysisCandidate direct_gl{AnalysisInput::DirectGpu,
    {AnalysisAccess::Gpu, AnalysisPixelFormat::Opaque, AnalysisGpuInterop::OpenGles, AnalysisRetention::Scoped, {}}};
const AnalysisCandidate snapshot_gl{AnalysisInput::GpuSnapshot,
    {AnalysisAccess::Gpu, AnalysisPixelFormat::RGBA8, AnalysisGpuInterop::OpenGles, AnalysisRetention::Retainable,
     {.gpu_copy = true, .conversion = true}}};

CameraErrorCode DecodeError(std::string_view code) {
  if (code == "permission-denied") return CameraErrorCode::PermissionDenied;
  if (code == "device-not-found") return CameraErrorCode::DeviceNotFound;
  if (code == "device-busy") return CameraErrorCode::DeviceBusy;
  if (code == "device-disconnected") return CameraErrorCode::DeviceDisconnected;
  if (code == "configuration-failed") return CameraErrorCode::ConfigurationFailed;
  if (code == "capture-failed") return CameraErrorCode::CaptureFailed;
  if (code == "not-ready")
    return CameraErrorCode::NotReady;
  if (code == "operation-in-progress")
    return CameraErrorCode::OperationInProgress;
  if (code == "interrupted")
    return CameraErrorCode::Interrupted;
  return CameraErrorCode::Unavailable;
}

Zoom DecodeZoom(const PlatformPayload& payload) {
  const auto& fields = payload.AsObject();
  return {.ratio = static_cast<float>(fields.at("ratio").AsDouble()),
          .min_ratio = static_cast<float>(fields.at("min").AsDouble()),
          .max_ratio = static_cast<float>(fields.at("max").AsDouble())};
}

ExposureCompensation DecodeExposureCompensation(const PlatformPayload& payload) {
  const auto& fields = payload.AsObject();
  return {.ev = static_cast<float>(fields.at("ev").AsDouble()),
          .min_ev = static_cast<float>(fields.at("min").AsDouble()),
          .max_ev = static_cast<float>(fields.at("max").AsDouble()),
          .step_ev = static_cast<float>(fields.at("step").AsDouble())};
}

class AndroidCamera final : public CameraBackend, public std::enable_shared_from_this<AndroidCamera> {
public:
  explicit AndroidCamera(PlatformChannel channel) : channel_(std::move(channel)) {}
  ~AndroidCamera() override {
    ReleasePipeline();
    channel_.Close();
  }

  void Connect() {
    auto weak = weak_from_this();
    channel_.On("lighting", [weak](const PlatformPayload& payload) {
      if (auto self = weak.lock(); self && self->lighting_) {
        const auto& fields = payload.AsObject();
        if (fields.at("run").AsInteger() != self->run_) return;
        std::optional<Torch> torch;
        if (fields.at("hasTorch").AsBoolean()) {
          torch = Torch{.available = true, .enabled = fields.at("torchEnabled").AsBoolean()};
        }
        self->lighting_({.supports_auto = fields.at("hasFlash").AsBoolean(),
                         .supports_on = fields.at("hasFlash").AsBoolean()}, torch);
      }
    });
    channel_.On("snapshot", [weak](const PlatformPayload& payload) {
      if (auto self = weak.lock(); self && self->changed_) {
        try {
          const auto& fields = payload.AsObject();
          if (fields.at("run").AsInteger() != self->run_) return;
          CameraStatus status{.state = SessionState::Running};
          const auto& error = fields.at("error");
          if (!error.IsNull()) {
            status.state = SessionState::Failed;
            status.error = CameraError{DecodeError(error.AsObject().at("code").AsString()),
                                         std::string(error.AsObject().at("message").AsString())};
          }
          const auto& facing = fields.at("facing");
          if (!facing.IsNull()) status.actual_facing = facing.AsString() == "front" ? Facing::Front : Facing::Back;
          const auto& device_id = fields.at("deviceId");
          if (!device_id.IsNull()) status.actual_device_id = std::string(device_id.AsString());
          status.can_focus_and_meter = fields.at("canFocusAndMeter").AsBoolean();
          const auto& capture = fields.at("captureFormat");
          if (!capture.IsNull()) {
            const auto& format = capture.AsObject();
            status.capture_format = CaptureFormat{
                .pixel_width = static_cast<std::uint32_t>(format.at("width").AsInteger()),
                .pixel_height = static_cast<std::uint32_t>(format.at("height").AsInteger())};
            const auto& minimum = format.at("minFps");
            if (!minimum.IsNull()) {
              status.capture_format->frame_rate = FrameRateRange{minimum.AsDouble(), format.at("maxFps").AsDouble()};
            }
          }
          auto source_crop = full_texture_crop;
          const auto& output = fields.at("preview");
          if (!output.IsNull()) {
            const auto& preview = output.AsObject();
            const auto geometry = preview.find("geometryRevision");
            if (geometry != preview.end() && !geometry->second.IsNull())
              status.preview_geometry_revision = static_cast<std::uint64_t>(geometry->second.AsInteger());
            const auto rotation = preview.at("rotation").AsInteger();
            if (rotation < 0 || rotation > 3) {
              throw std::invalid_argument("Invalid camera preview rotation.");
            }
            status.preview = PreviewOutput{
                .texture = preview.at("texture").AsExternalTexture(),
                .crop = {static_cast<float>(preview.at("x").AsDouble()), static_cast<float>(preview.at("y").AsDouble()),
                         static_cast<float>(preview.at("width").AsDouble()), static_cast<float>(preview.at("height").AsDouble())},
                .rotation = static_cast<PreviewRotation>(rotation),
                .mirrored = preview.at("mirrored").AsBoolean()};
            const auto& source = preview.at("sourceCrop").AsObject();
            source_crop = {static_cast<float>(source.at("x").AsDouble()), static_cast<float>(source.at("y").AsDouble()),
                           static_cast<float>(source.at("width").AsDouble()), static_cast<float>(source.at("height").AsDouble())};
          }
          self->changed_(std::move(status), source_crop);
        } catch (const std::exception& error) {
          self->Fail(CameraErrorCode::ConfigurationFailed, error.what());
        }
      }
    });
  }

  Task<CameraDevicesResult> EnumerateDevices() override {
    return AwaitCallback<CameraDevicesResult>([channel = channel_](CallbackCompletion<CameraDevicesResult> completion)
        -> std::function<void()> {
      const auto request = channel.Invoke("enumerateDevices", PlatformPayload{}, [completion](PlatformResult<PlatformPayload> result) {
        if (const auto* error = std::get_if<PlatformError>(&result)) {
          completion.Complete(CameraDevicesResult::Failure({DecodeError(error->code), error->message}));
          return;
        }
        try {
          std::vector<CameraDevice> devices;
          for (const auto& entry : std::get<PlatformPayload>(result).AsList()) {
            const auto& fields = entry.AsObject();
            CameraDevice device{.id = std::string(fields.at("id").AsString()),
                                .name = std::string(fields.at("name").AsString())};
            const auto& facing = fields.at("facing");
            if (!facing.IsNull()) device.facing = facing.AsString() == "front" ? Facing::Front : Facing::Back;
            devices.push_back(std::move(device));
          }
          completion.Complete(CameraDevicesResult::Success(std::move(devices)));
        } catch (const std::exception& error) {
          completion.Complete(CameraDevicesResult::Failure({CameraErrorCode::CaptureFailed, error.what()}));
        }
      });
      return [channel, request] { channel.Cancel(request); };
    });
  }

  void Start(std::optional<Facing> facing, std::optional<std::string> device_id,
             CapturePreferences preferred, StatusCallback changed) override {
    changed_ = std::move(changed);
    const auto run = ++run_;
    if (frame_pipeline_) {
      std::lock_guard lock(pipeline_mutex);
      pipeline_ = ++next_pipeline;
      pipelines.emplace(pipeline_, frame_pipeline_);
    }
    auto weak = weak_from_this();
    auto* analysis = frame_pipeline_ ? frame_pipeline_->Analysis() : nullptr;
    const auto wants_luma = analysis && (analysis->AcceptsCandidate(frame_pipeline_->AnalysisRun(), direct_luma) ||
        analysis->AcceptsCandidate(frame_pipeline_->AnalysisRun(), copied_luma) ||
        analysis->AcceptsCandidate(frame_pipeline_->AnalysisRun(), direct_yuv));
    PlatformPayload::Object arguments{{"run", run}, {"frames", pipeline_}, {"analysisYuv", wants_luma},
        {"deviceId", device_id ? PlatformPayload(*device_id) : PlatformPayload{}},
        {"captureWidth", static_cast<std::int64_t>(preferred.pixel_width)},
        {"captureHeight", static_cast<std::int64_t>(preferred.pixel_height)},
        {"captureFps", preferred.fps ? PlatformPayload(*preferred.fps) : PlatformPayload{}},
        {"facing", facing ? PlatformPayload(*facing == Facing::Front ? "front" : "back") : PlatformPayload{}}};
    channel_.Invoke("start", PlatformPayload(std::move(arguments)), [weak, run](PlatformResult<PlatformPayload> result) {
      if (auto self = weak.lock(); self && self->run_ == run && self->changed_) {
        if (auto* error = std::get_if<PlatformError>(&result)) {
          self->Fail(CameraErrorCode::Unavailable, error->message);
        }
      }
    });
  }

  void Stop(std::function<void()> completed) override {
    ++run_;
    changed_ = {};
    lighting_ = {};
    ReleasePipeline();
    channel_.Invoke<std::monostate>("stop", [completed = std::move(completed)](PlatformResult<std::monostate>) {
      if (completed) completed();
    });
  }

  void ReadZoom(std::function<void(std::optional<Zoom>)> completed) override {
    channel_.Invoke("readZoom", PlatformPayload(PlatformPayload::Object{{"run", run_}}),
        [completed = std::move(completed)](PlatformResult<PlatformPayload> result) {
          std::optional<Zoom> zoom;
          try {
            if (const auto* payload = std::get_if<PlatformPayload>(&result); payload && !payload->IsNull()) {
              zoom = DecodeZoom(*payload);
            }
          } catch (const std::exception&) {
            // A failed control query leaves the capability unavailable.
          }
          completed(zoom);
        });
  }

  bool CanReplaceZoomRequest() const noexcept override { return true; }

  void SetZoomRatio(float ratio, std::function<void(CameraResult<Zoom>)> completed) override {
    channel_.Invoke("setZoomRatio",
        PlatformPayload(PlatformPayload::Object{{"run", run_}, {"ratio", static_cast<double>(ratio)}}),
        [completed = std::move(completed)](PlatformResult<PlatformPayload> result) {
          if (const auto* error = std::get_if<PlatformError>(&result)) {
            completed(CameraResult<Zoom>::Failure({DecodeError(error->code), error->message}));
            return;
          }
          try {
            completed(CameraResult<Zoom>::Success(DecodeZoom(std::get<PlatformPayload>(result))));
          } catch (const std::exception& error) {
            completed(CameraResult<Zoom>::Failure({CameraErrorCode::CaptureFailed, error.what()}));
          }
        });
  }

  void ReadExposureCompensation(std::function<void(std::optional<ExposureCompensation>)> completed) override {
    channel_.Invoke("readExposureCompensation", PlatformPayload(PlatformPayload::Object{{"run", run_}}),
        [completed = std::move(completed)](PlatformResult<PlatformPayload> result) {
          std::optional<ExposureCompensation> exposure;
          try {
            if (const auto* payload = std::get_if<PlatformPayload>(&result); payload && !payload->IsNull()) {
              exposure = DecodeExposureCompensation(*payload);
            }
          } catch (const std::exception&) {
            // A failed control query leaves the capability unavailable.
          }
          completed(exposure);
        });
  }

  bool CanReplaceExposureCompensationRequest() const noexcept override { return true; }

  void SetExposureCompensation(float ev, std::function<void(CameraResult<ExposureCompensation>)> completed) override {
    channel_.Invoke("setExposureCompensation",
        PlatformPayload(PlatformPayload::Object{{"run", run_}, {"ev", static_cast<double>(ev)}}),
        [completed = std::move(completed)](PlatformResult<PlatformPayload> result) {
          if (const auto* error = std::get_if<PlatformError>(&result)) {
            completed(CameraResult<ExposureCompensation>::Failure({DecodeError(error->code), error->message}));
            return;
          }
          try {
            completed(CameraResult<ExposureCompensation>::Success(
                DecodeExposureCompensation(std::get<PlatformPayload>(result))));
          } catch (const std::exception& error) {
            completed(CameraResult<ExposureCompensation>::Failure({CameraErrorCode::CaptureFailed, error.what()}));
          }
        });
  }

  void FocusAndMeter(Point point, std::function<void(CameraResult<void>)> completed) override {
    channel_.Invoke("focusAndMeter", PlatformPayload(PlatformPayload::Object{
        {"run", run_}, {"x", double(point.x)}, {"y", double(point.y)}}),
        [completed = std::move(completed)](PlatformResult<PlatformPayload> result) {
          if (const auto* error = std::get_if<PlatformError>(&result)) {
            completed(CameraResult<void>::Failure({DecodeError(error->code), error->message}));
          } else {
            completed(CameraResult<void>::Success());
          }
        });
  }

  void ObserveLighting(std::function<void(PhotoFlash, std::optional<Torch>)> changed) override {
    lighting_ = std::move(changed);
    channel_.Invoke<std::monostate>("observeLighting", PlatformPayload(PlatformPayload::Object{{"run", run_}}),
                                  [](PlatformResult<std::monostate>) {});
  }

  void SetTorchEnabled(bool enabled, std::function<void(CameraResult<void>)> completed) override {
    channel_.Invoke<std::monostate>("setTorchEnabled",
        PlatformPayload(PlatformPayload::Object{{"run", run_}, {"enabled", enabled}}),
        [completed = std::move(completed)](PlatformResult<std::monostate> result) {
          if (const auto* error = std::get_if<PlatformError>(&result)) {
            completed(CameraResult<void>::Failure({DecodeError(error->code), error->message}));
          } else {
            completed(CameraResult<void>::Success());
          }
        });
  }

  void CapturePhoto(PhotoOptions options, std::function<void(CameraResult<ImageAsset>)> completed) override {
    PlatformPayload::Object arguments{
        {"run", run_}, {"quality", options.jpeg_quality}, {"mirror", options.mirror == MirrorMode::On},
        {"flash", options.flash_mode == FlashMode::Auto ? "auto" : options.flash_mode == FlashMode::On ? "on" : "off"}};
    channel_.Invoke(
        "capturePhoto", PlatformPayload(std::move(arguments)),
        [completed = std::move(completed)](PlatformResult<PlatformPayload> result) {
          if (auto* error = std::get_if<PlatformError>(&result)) {
            completed(CameraResult<ImageAsset>::Failure({DecodeError(error->code), error->message}));
            return;
          }
          try {
            const auto bytes = std::get<PlatformPayload>(result).AsBytes();
            completed(CameraResult<ImageAsset>::Success(ImageAsset::FromEncoded(Bytes(bytes.begin(), bytes.end()))));
          } catch (const std::exception& error) {
            completed(CameraResult<ImageAsset>::Failure({CameraErrorCode::CaptureFailed, error.what()}));
          }
        });
  }

private:
  void ReleasePipeline() {
    std::lock_guard lock(pipeline_mutex);
    pipelines.erase(pipeline_);
    pipeline_ = 0;
  }

  void Fail(CameraErrorCode code, std::string message) {
    changed_({.state = SessionState::Failed, .error = CameraError{code, std::move(message)}}, full_texture_crop);
  }

  PlatformChannel channel_;
  StatusCallback changed_;
  std::function<void(PhotoFlash, std::optional<Torch>)> lighting_;
  std::int64_t run_ = 0;
  std::int64_t pipeline_ = 0;
};

} // namespace

void InstallPlatformCamera(ApplicationContext& context) {
  android::JavaPlatformModuleFactory<std::shared_ptr<CameraBackend>> factory;
  factory.class_name = "org.huxerui.lib.camera.CameraModule";
  factory.create = [](PlatformChannel channel) {
    auto backend = std::make_shared<AndroidCamera>(std::move(channel));
    backend->Connect();
    return backend;
  };
  context.RegisterPlatformModule<std::shared_ptr<CameraBackend>>(camera_module_name, std::move(factory));
}

} // namespace huxerui::camera::detail

namespace {

using namespace huxerui;
using namespace huxerui::camera;
using huxerui::camera::detail::ProcessedFrame;

struct CameraOutput {
  std::shared_ptr<android::GlTexture> texture;
  std::shared_ptr<camera::detail::FramePipeline> frames;
  int width;
  int height;
  PreviewRotation rotation;
  bool mirrored;
  bool realtime_timestamps;
  std::optional<ProcessedFrame> published;
  camera::detail::FrameProducer producer;
};

void ThrowJava(JNIEnv* env, const std::exception& error) {
  if (env->ExceptionCheck()) return;
  huxerui::android::LocalRef<jclass> type(env, env->FindClass("java/lang/IllegalStateException"));
  if (type.Get()) env->ThrowNew(type.Get(), error.what());
}

} // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_org_huxerui_lib_camera_CameraSurface_createOutput(JNIEnv* env, jclass, jlong pipeline, jintArray render_size,
                                                       jint rotation, jboolean mirrored, jboolean realtime_timestamps) {
  try {
    jint dimensions[2]{};
    env->GetIntArrayRegion(render_size, 0, 2, dimensions);
    if (env->ExceptionCheck()) return 0;
    auto& [width, height] = dimensions;
    if (width <= 0 || height <= 0 || rotation < 0 || rotation > 270 || rotation % 90 != 0) {
      throw std::invalid_argument("Invalid camera output geometry.");
    }
    auto frames = camera::detail::FindPipeline(pipeline);
    if (frames) {
      const auto source_width = static_cast<std::uint32_t>(width);
      const auto source_height = static_cast<std::uint32_t>(height);
      const auto [target_width, target_height] = frames->ProducerSize(source_width, source_height);
      if (target_width != source_width || target_height != source_height) {
        if (!camera::detail::SupportsGlOutputSize(target_width, target_height)) {
          throw std::invalid_argument("The requested camera output exceeds OpenGL ES limits.");
        }
        width = static_cast<jint>(target_width);
        height = static_cast<jint>(target_height);
        env->SetIntArrayRegion(render_size, 0, 2, dimensions);
        if (env->ExceptionCheck()) return 0;
      }
    }
    auto output = std::make_unique<CameraOutput>(
        std::make_shared<android::GlTexture>(Size{static_cast<float>(width), static_cast<float>(height)}),
        std::move(frames), width, height, static_cast<PreviewRotation>(rotation / 90),
        mirrored == JNI_TRUE, realtime_timestamps == JNI_TRUE);
    return reinterpret_cast<jlong>(output.release());
  } catch (const std::exception& error) {
    ThrowJava(env, error);
    return 0;
  }
}

extern "C" JNIEXPORT void JNICALL
Java_org_huxerui_lib_camera_CameraModule_offerAnalysisImage(
    JNIEnv* env, jclass, jlong pipeline, jint width, jint height, jint rotation, jlong time,
    jint left, jint top, jint right, jint bottom, jobjectArray buffers, jintArray row_strides, jintArray pixel_strides) {
  using namespace camera::detail;
  try {
    const auto frames = FindPipeline(pipeline);
    if (!frames || !frames->Analysis() || width <= 0 || height <= 0 || rotation < 0 || rotation > 270 ||
        rotation % 90 || left < 0 || top < 0 || right <= left || bottom <= top || right > width || bottom > height)
      return;
    const auto w = static_cast<std::uint32_t>(width);
    const auto h = static_cast<std::uint32_t>(height);
    jint rows[3]{}, pixels[3]{};
    env->GetIntArrayRegion(row_strides, 0, 3, rows);
    env->GetIntArrayRegion(pixel_strides, 0, 3, pixels);
    if (env->ExceptionCheck()) return;
    std::array<AnalysisPlaneView, 3> planes;
    for (unsigned i = 0; i < planes.size(); ++i) {
      huxerui::android::LocalRef<jobject> buffer(env, env->GetObjectArrayElement(buffers, i));
      const auto* address = static_cast<const std::byte*>(env->GetDirectBufferAddress(buffer.Get()));
      const auto capacity = env->GetDirectBufferCapacity(buffer.Get());
      const auto columns = i ? (w + 1) / 2 : w;
      const auto lines = i ? (h + 1) / 2 : h;
      if (!address || capacity <= 0 || rows[i] <= 0 || pixels[i] <= 0) return;
      const auto required = static_cast<std::size_t>(lines - 1) * rows[i] +
          static_cast<std::size_t>(columns - 1) * pixels[i] + 1;
      if (required > static_cast<std::size_t>(capacity)) return;
      planes[i] = {{address, static_cast<std::size_t>(capacity)}, 0, rows[i],
                   static_cast<std::size_t>(pixels[i]), columns, lines, 8, 0};
    }
    frames->ConfigureAnalysisSource({image_stream, {w, h, {}}, AnalysisDispatch::Worker,
                                    {direct_luma, copied_luma, direct_yuv}});
    frames->Analysis()->Offer(frames->AnalysisRun(), image_stream, std::chrono::nanoseconds(time),
        [&](auto& frame, auto candidates) {
          const auto& candidate = candidates.front();
          auto image = AnalysisImage(candidate.representation.format, w, h, static_cast<PreviewRotation>(rotation / 90));
          image.visible = {static_cast<std::uint32_t>(left), static_cast<std::uint32_t>(top),
                           static_cast<std::uint32_t>(right - left), static_cast<std::uint32_t>(bottom - top)};
          if (candidate.input == AnalysisInput::CopiedLuma) {
            auto copy = std::make_shared<std::vector<std::byte>>(static_cast<std::size_t>(w) * h);
            for (std::uint32_t y = 0; y < h; ++y) {
              const auto* row = planes[0].bytes.data() + y * planes[0].row_stride;
              for (std::uint32_t x = 0; x < w; ++x) (*copy)[y * static_cast<std::size_t>(w) + x] = row[x * planes[0].pixel_stride];
            }
            SetAnalysisBytes(frame, image, std::move(copy), 1);
          } else {
            const auto count = image.format == AnalysisPixelFormat::Yuv420Flexible ? 3u : 1u;
            frame.map_cpu = [image, planes, count](const AnalysisCpuVisitor& visit) {
              visit(image, std::span(planes).first(count));
              return AnalysisResult<void>::Success();
            };
          }
        });
  } catch (...) {
    // The CameraX analyzer closes the image even when analysis fails.
  }
}

namespace {

void OfferAndroidPreview(CameraOutput& output, JNIEnv* env, jint oes, jint source_width, jint source_height,
                         jfloatArray transform, jlong timestamp) {
  using namespace camera::detail;
  if (!output.frames || !output.frames->Analysis()) return;
  try {
    const auto width = static_cast<std::uint32_t>(output.width);
    const auto height = static_cast<std::uint32_t>(output.height);
    std::vector<AnalysisCandidate> available;
    if (HasAnalysisGlFence()) available = {direct_gl, snapshot_gl};
    output.frames->ConfigureAnalysisSource({preview_stream, {width, height, {}}, AnalysisDispatch::ProducerGpu,
                                            std::move(available)});
    output.frames->Analysis()->Offer(output.frames->AnalysisRun(), preview_stream, std::chrono::nanoseconds(timestamp),
        [&](auto& frame, auto candidates) {
          const auto& candidate = candidates.front();
          auto resource = std::make_shared<AndroidAnalysisImage>();
          auto image = AnalysisImage(candidate.representation.format, width, height, output.rotation, output.mirrored);
          if (candidate.input == AnalysisInput::DirectGpu) {
            resource->image = {.texture_name = static_cast<std::uint32_t>(oes),
                               .texture_target = GL_TEXTURE_EXTERNAL_OES, .origin_top_left = false};
            env->GetFloatArrayRegion(transform, 0, 16, resource->image.uv_transform.data());
            for (std::size_t row = 0; row < 4; ++row) {
              resource->image.uv_transform[12 + row] += resource->image.uv_transform[4 + row];
              resource->image.uv_transform[4 + row] = -resource->image.uv_transform[4 + row];
            }
            resource->capture_context = eglGetCurrentContext();
            image = AnalysisImage(AnalysisPixelFormat::Opaque, source_width, source_height, output.rotation, output.mirrored);
          } else {
            image.preview_mapping = output.frames->PreviewMapping(
                {.texture = output.texture, .rotation = output.rotation, .mirrored = output.mirrored}, width, height);
            resource->snapshot = output.texture->AcquireFrame();
            if (!resource->snapshot) return;
            resource->image = {.texture_name = 0, .texture_target = GL_TEXTURE_2D,
                .uv_transform = {1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1, 0, 0, 1, 0, 1}, .origin_top_left = false};
          }
          frame.gpu = AnalysisGpuData{image, AnalysisGpuInterop::OpenGles, std::move(resource)};
        });
  } catch (...) {
    // Analysis resource failures leave the preview frame available.
  }
}

} // namespace

extern "C" JNIEXPORT jobject JNICALL
Java_org_huxerui_lib_camera_CameraSurface_processFrame(JNIEnv* env, jclass, jlong handle, jint texture, jlong time,
                                                       jint oes, jint width, jint height, jfloatArray transform) {
  try {
    auto& output = *reinterpret_cast<CameraOutput*>(handle);
    output.texture->PublishCurrent({.texture_name = static_cast<std::uint32_t>(texture),
        .pixel_width = output.width, .pixel_height = output.height, .alpha = android::GlTexture::Alpha::Opaque});
    OfferAndroidPreview(output, env, oes, width, height, transform, time);
    ProcessedFrame frame{.output = {.texture = output.texture, .rotation = output.rotation, .mirrored = output.mirrored}};
    if (output.frames) {
      const auto capture_time = std::chrono::nanoseconds(time);
      const auto synchronized_time = output.realtime_timestamps ? std::optional{capture_time} : std::nullopt;
      auto processed = output.frames->Process(output.producer, std::move(frame.output), capture_time,
          static_cast<std::uint32_t>(output.width), static_cast<std::uint32_t>(output.height), synchronized_time);
      if (!processed.Succeeded()) throw std::runtime_error(processed.Error().message);
      frame = std::move(processed).Value();
    }
    if (!frame.output.texture || frame == output.published) return nullptr;
    output.published = std::move(frame);
    const auto& [preview, source_crop, geometry_revision] = *output.published;
    return android::PlatformPayloadToJava(env, PlatformPayload(PlatformPayload::Object{
        {"texture", preview.texture}, {"x", double(preview.crop.x)}, {"y", double(preview.crop.y)},
        {"width", double(preview.crop.width)}, {"height", double(preview.crop.height)},
        {"rotation", static_cast<std::int64_t>(preview.rotation)}, {"mirrored", preview.mirrored},
        {"geometryRevision", geometry_revision
            ? PlatformPayload(static_cast<std::int64_t>(*geometry_revision)) : PlatformPayload{}},
        {"sourceCrop", PlatformPayload::Object{
            {"x", double(source_crop.x)}, {"y", double(source_crop.y)},
            {"width", double(source_crop.width)}, {"height", double(source_crop.height)}}}})).Release();
  } catch (const std::exception& error) {
    ThrowJava(env, error);
    return nullptr;
  }
}

extern "C" JNIEXPORT void JNICALL
Java_org_huxerui_lib_camera_CameraSurface_finishOutput(JNIEnv*, jclass, jlong handle) {
  const std::unique_ptr<CameraOutput> output(reinterpret_cast<CameraOutput*>(handle));
  if (output) {
    if (output->frames && output->frames->Analysis() &&
        output->frames->Analysis()->AcceptsCandidate(output->frames->AnalysisRun(), camera::detail::direct_gl) &&
        eglGetCurrentContext() != EGL_NO_CONTEXT) glFinish();
    output->producer.processor = {};
    output->producer.resizer.Reset();
    output->texture->Finish();
  }
}
