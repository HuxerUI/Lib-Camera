# Camera Analysis Output Design

Design and acceptance criteria for the optional camera analysis output.

## Design Goals

Applications can analyze live camera frames while previewing or recording. A CPU consumer can read a native luma plane. A GPU consumer can use a camera sample directly or use a published GPU snapshot. Capture and preview can advance to frame N+1 while frame N is still being decoded, processed on the GPU, or read back asynchronously. Under load, the analysis branch can drop frames while preview and recording consume frames at their own pace.

`CameraSession` owns the device, permissions, and capture lifecycle. The analysis branch taps the capture sample before `FrameProcessor` and preview output resizing. A backend can share one sample or configure additional streams on the same camera session. Preview and recording use the existing processing pipeline, and still photos use their dedicated output. If analysis falls back to a published snapshot, it uses the source texture before processing and reports the transfer costs. An analysis subscription preserves eligibility for tap-to-focus and metering. Custom frame processors follow the existing geometry rules. [Processing pipeline and sizing](../src/camera_frame_pipeline.cpp#L45) · [Focus and metering conditions](../src/camera_session.cpp#L359)

The current processor receives an ongoing texture source after the backend publishes each frame. Its callback runs on the capture path. Recording already skips incoming frames while a frame is pending. The snapshot and recording implementations provide reference points for the analysis branch. [Published texture and processor contract](../include/huxerui/camera.h#L201) · [Recording queue admission](../src/camera_recording.cpp#L301)

## Public API

The shared types belong to `huxerui::camera`. Platform submission methods belong in the relevant public platform headers.

### Common API

For one analysis output, list acceptable inputs in preference order and call `session.SubscribeAnalysis(on_frame)`. Register once on the UI thread that owns the session, then hold the returned `AnalysisSubscription`. This configuration prefers the device's native luma plane and allows a copy of the same 8-bit luma data as a fallback.

```cpp
camera::CameraOptions options;
options.analysis = camera::AnalysisOptions{
    .preferred_inputs = {camera::AnalysisInput::DirectLuma, camera::AnalysisInput::CopiedLuma},
};
```

```cpp
namespace huxerui::camera {

enum class AnalysisInput { DirectLuma, CopiedLuma, ConvertedLuma, DirectGpu, GpuSnapshot };
enum class AnalysisRetention { Scoped, Retainable };
enum class AnalysisPixelFormat {
  Luma8, Luma16, Yuv420Flexible, I420, NV12, P010, YUY2, BGRA8, RGBA8, Opaque
};
enum class AnalysisGpuInterop { OpenGles, Metal, D3D11, DmaBufEgl, WebGpuVideoFrame };
enum class AnalysisDispatch { Worker, ProducerGpu, BrowserMain };

enum class AnalysisErrorCode {
  InvalidArgument, Unavailable, NotReady, Busy, WrongThread, Interrupted,
  DeviceLost, CaptureFailed, CallbackFailed
};

struct AnalysisError {
  AnalysisErrorCode code;
  std::string message;
  bool operator==(const AnalysisError&) const = default;
};

template <class T> using AnalysisResult = Result<T, AnalysisError>;

struct AnalysisOptions {
  std::vector<AnalysisInput> preferred_inputs = {AnalysisInput::DirectLuma};
  AnalysisRetention minimum_retention = AnalysisRetention::Scoped;
  bool operator==(const AnalysisOptions&) const = default;
};

struct AnalysisFormat {
  AnalysisInput input;
  AnalysisPixelFormat pixel_format;
  CaptureFormat source_format;
  AnalysisRetention retention;
  AnalysisDispatch dispatch;
  std::optional<AnalysisGpuInterop> gpu_interop;
  bool operator==(const AnalysisFormat&) const = default;
};

enum class AnalysisState {
  Disabled, Negotiating, Running, Reconfiguring, Suspended, Stopping, Unavailable
};

struct AnalysisStatus {
  AnalysisState state = AnalysisState::Disabled;
  std::optional<AnalysisFormat> format;
  std::optional<std::uint64_t> generation;
  bool reconfiguration_pending = false;
  std::optional<AnalysisError> error;
  bool operator==(const AnalysisStatus&) const = default;
};

} // namespace huxerui::camera
```

Analysis is off by default. Assigning `AnalysisOptions` to `CameraOptions::analysis` configures one output. `CameraStatus` adds `AnalysisStatus analysis` and `std::optional<std::uint64_t> preview_geometry_revision`. Read `session.Status().analysis.format` for the selected input, pixel format, capture settings, retention capability, and dispatch queue. For the converted image's dimensions and crop, read its per-frame metadata. With advanced configuration, call `AnalysisOutputs()` to inspect each output. The status changes with configuration, output, generation, or failure.

| Input preference | Accepted path |
| --- | --- |
| `DirectLuma` | Borrow 8-bit luma directly. A packed source can expose the luma samples with a pixel stride greater than one. |
| `CopiedLuma` | Copy or repack the source 8-bit luma into an independent buffer, preserving sample values and range. |
| `ConvertedLuma` | Convert a CPU-accessible color sample to 8-bit luma, as in the Windows RGB32 fallback. |
| `DirectGpu` | Sample or import the GPU image that the device delivers to the library. |
| `GpuSnapshot` | Use a stable GPU snapshot. This permits the uploads, copies, and color conversion used to produce the snapshot, such as the existing BGRA path on Windows. |

The library tries candidates in order and selects one. Ordinary luma modes provide one 8-bit plane through `WithCpuPlanes()`. GPU consumers use `Gpu()` and the platform adapter to submit work. To keep the input after the callback, set `minimum_retention = AnalysisRetention::Retainable` and call `TryRetain()` when a frame arrives. A retainable input also satisfies a `Scoped` request. Each lease remains subject to the runtime budget. The common configuration keeps the latest frame, with one frame in flight and up to one frame pending by default. Advanced configuration can opt into library-side GPU-to-CPU readback, a specific GPU interop mechanism, color input, or higher bit depth.

Invalid configuration, such as an empty preference list, puts analysis in `Unavailable` with `InvalidArgument`. If no valid candidate is available, analysis also enters `Unavailable` and baseline camera output can continue. If baseline capture fails, the outer session enters `Failed` under its existing rules.

### Frames, Subscriptions, and Access

```cpp
namespace huxerui::camera {

struct AnalysisFrameId {
  std::uint64_t generation;
  std::uint64_t stream_id;
  std::uint64_t sequence;
  bool operator==(const AnalysisFrameId&) const = default;
};

struct AnalysisCaptureTime {
  std::chrono::nanoseconds timestamp;
  std::uint64_t clock_id;
  std::optional<std::chrono::steady_clock::time_point> host_time;
};

struct AnalysisFrameInfo {
  AnalysisFrameId id;
  std::optional<AnalysisCaptureTime> capture_time;
  std::optional<std::uint64_t> source_sample_id;
};

struct AnalysisPreviewMapping {
  std::uint64_t geometry_revision;
  Transform2D pixels_to_preview_uv;
};

struct AnalysisImageInfo {
  AnalysisPixelFormat format;
  std::uint32_t pixel_width;
  std::uint32_t pixel_height;
  media::VideoRectangle visible;
  PreviewRotation rotation;
  bool mirrored;
  media::ColorRange range;
  media::ColorPrimaries primaries;
  media::ColorTransfer transfer;
  media::ColorMatrix matrix;
  std::optional<AnalysisPreviewMapping> preview_mapping;
};

struct AnalysisPlaneView {
  std::span<const std::byte> bytes;
  std::size_t first_row_offset;
  std::ptrdiff_t row_stride;
  std::size_t pixel_stride;
  std::uint32_t sample_width;
  std::uint32_t sample_height;
  std::uint8_t significant_bits;
  std::uint8_t least_significant_bit;
};

using AnalysisCpuVisitor = std::function<void(
    const AnalysisImageInfo&, std::span<const AnalysisPlaneView>)>;

class AnalysisGpuFrame {
public:
  AnalysisGpuInterop Interop() const noexcept;
  const AnalysisImageInfo& ImageInfo() const noexcept;
};

class AnalysisFrameView;

class AnalysisFrameLease {
public:
  AnalysisFrameLease(AnalysisFrameLease&&) noexcept;
  AnalysisFrameLease& operator=(AnalysisFrameLease&&) noexcept;
  ~AnalysisFrameLease();

  AnalysisFrameView View() const &;
  AnalysisFrameView View() const && = delete;
};

class AnalysisFrameView {
public:
  const AnalysisFrameInfo& Info() const noexcept;
  AnalysisResult<void> WithCpuPlanes(const AnalysisCpuVisitor& visit) const;
  const AnalysisGpuFrame* Gpu() const noexcept;
  AnalysisResult<AnalysisFrameLease> TryRetain() const;
};

using AnalysisFrameCallback = std::function<void(const AnalysisFrameView&)>;
using AnalysisGpuCompletion = std::function<void(AnalysisResult<void>)>;

enum class AnalysisSubscriptionState {
  Waiting, Running, Paused, Unavailable, Failed, Cancelling, Closed
};

struct AnalysisSubscriptionStatus {
  AnalysisSubscriptionState state = AnalysisSubscriptionState::Waiting;
  std::optional<AnalysisError> error;
};

struct AnalysisStats {
  std::uint64_t delivered = 0;
  std::optional<std::uint64_t> platform_dropped;
  std::uint64_t rate_limited = 0;
  std::uint64_t pending_replaced = 0;
  std::uint64_t queue_full = 0;
  std::uint64_t in_flight_limit = 0;
  std::uint64_t pool_exhausted = 0;
  std::uint64_t stale_generation = 0;
  std::uint64_t gpu_busy = 0;
};

class AnalysisSubscription {
public:
  AnalysisSubscription(AnalysisSubscription&&) noexcept;
  AnalysisSubscription& operator=(AnalysisSubscription&&) noexcept;
  ~AnalysisSubscription();

  AnalysisSubscriptionStatus Status() const;
  AnalysisStats Stats() const;
  void Cancel();
  Task<void> WaitClosedAsync() const;
};

} // namespace huxerui::camera
```

`CameraSession::SubscribeAnalysis(AnalysisFrameCallback on_frame) const` returns `AnalysisResult<AnalysisSubscription>`. An empty callback returns `InvalidArgument`. A closed session returns `Interrupted`. Register, inspect status, cancel, and start an async wait on the UI thread that owns the session. A subscription can register before the camera opens and begins receiving frames after its output is negotiated. A common subscription follows the default output across camera switches. An advanced subscription follows its logical ID. Each subscription keeps its binding when the configuration changes between common and advanced. An output can have multiple subscribers. The backend may limit a resource that must be delivered on the producer callback to one direct consumer. Additional subscribers can choose another negotiated output that supports retention.

- **Frame identity and clocks.** Opening or replacing a capture source advances the session's analysis generation. The per-stream sequence advances each time the library sees a sample, so consumers can detect gaps from frames dropped within the library. Use platform diagnostics for frames dropped before they reach the library. Compare timestamps within the same clock domain. Populate `host_time` when a reliable conversion is available. Leave capture time empty if a browser sampling fallback only provides an observation time. Use a new generation across restarts, camera switches, and format changes.
- **Pixels and overlays.** `visible` is a rectangle in physical pixels with a top-left origin, before rotation. Rotation and mirroring describe how to present that representation. Each plane reports its valid extent, row stride, and pixel stride. Padding after the last valid sample is optional. For a negative row stride, `first_row_offset` locates the first logical row. All row accesses must stay inside `bytes`. `Luma8` can expose the Y plane directly and preserve its range. Packed YUY2 can be delivered in its packed format. Extracting contiguous Y8 from that sample reports a CPU copy. Populate the preview mapping when the backend can establish it. The application checks the preview geometry revision, then applies preview crop, rotation, mirroring, and view placement. Reuse Lib-Media's compatible pixel and color definitions. Recording PTS and independently owned `media::VideoFrame` objects serve the media pipeline. [Lib-Media formats](../../Lib-Media/include/huxerui/media_format.h#L233) · [Plane layout and ownership](../../Lib-Media/include/huxerui/media_format.h#L340) · [Preview placement](../src/camera_preview.cpp#L10)
- **Access and retention.** `AnalysisFrameView` is valid during the callback or while its lease is alive. `WithCpuPlanes()` maps and unlocks synchronously. Plane pointers are valid for the visitor's duration. `Gpu()` returns a borrowed GPU description or a null pointer when the representation is absent. `TryRetain()` acquires a lease on all the frame's representations in one operation. The common configuration has one representation. The call returns `Busy` when the budget is exhausted and `Unavailable` when a selected representation supports scoped borrowing only. An acquired lease can outlive a normal camera switch, stop, or unmount. After device removal, GPU access can return `DeviceLost` and the lease remains safe to release. Retention takes resource references and reserves budget. A lease is move-only and can be released on any thread. The backend dispatches actual unlock, handle closure, or buffer return to the appropriate queue. The access method's queue requirements still apply while holding a lease.
- **Delivery and cancellation.** Frame callbacks are serial within one subscription and can run concurrently across subscriptions. `Worker` indicates an analysis queue. `ProducerGpu` indicates a short callback with the capture graphics context. `BrowserMain` indicates a main-thread callback required by browser objects. `AnalysisFormat::dispatch` reports dispatch for a single output. `AnalysisOutputFormat::dispatch` reports it for advanced outputs. A Web adapter can explicitly transfer or copy a retainable frame to a worker. `Cancel()` is idempotent. It closes callback admission and clears pending delivery. Destruction has the same effect and can start on any thread. `WaitClosedAsync()` observes completion. Call `Cancel()` first when you want to request closure and wait for it. Cancelling the wait leaves subscription closure in progress. Independent leases and submitted GPU work can release their resources after the subscription closes.

### Advanced Configuration

Use `AdvancedAnalysisOptions` when consumers need different inputs or need CPU and GPU representations of the same capture sample. A single output can also use advanced configuration to request an exact pixel format, an interop mechanism, an analysis resolution, or specific transfer permissions. Advanced subscriptions bind by output ID and can configure queues, budgets, and maximum delivery rates independently.

```cpp
namespace huxerui::camera {

using AnalysisOutputId = std::uint32_t;

enum class AnalysisAccess { Cpu, Gpu };
enum class AnalysisBackpressure { KeepLatest, DropIncoming };

struct AnalysisTransfers {
  bool cpu_copy = false;
  bool gpu_copy = false;
  bool upload = false;
  bool readback = false;
  bool conversion = false;
  bool operator==(const AnalysisTransfers&) const = default;
};

struct AnalysisRepresentationRequest {
  AnalysisAccess access;
  std::vector<AnalysisPixelFormat> formats;
  std::vector<AnalysisGpuInterop> gpu_interop;
  AnalysisRetention minimum_retention = AnalysisRetention::Scoped;
  AnalysisTransfers allowed_transfers;
  bool operator==(const AnalysisRepresentationRequest&) const = default;
};

struct AnalysisOutputRequest {
  AnalysisOutputId id;
  std::uint32_t preferred_pixel_width = 0;
  std::uint32_t preferred_pixel_height = 0;
  std::optional<double> preferred_fps;
  std::vector<AnalysisRepresentationRequest> representations;
  bool operator==(const AnalysisOutputRequest&) const = default;
};

struct AnalysisProfile {
  std::vector<AnalysisOutputRequest> outputs;
  bool operator==(const AnalysisProfile&) const = default;
};

struct AdvancedAnalysisOptions {
  std::vector<AnalysisProfile> preferred_profiles;
  bool operator==(const AdvancedAnalysisOptions&) const = default;
};

using AnalysisConfig = std::variant<AnalysisOptions, AdvancedAnalysisOptions>;

struct AnalysisRepresentation {
  AnalysisAccess access;
  AnalysisPixelFormat format;
  std::optional<AnalysisGpuInterop> gpu_interop;
  AnalysisRetention retention;
  AnalysisTransfers transfers;
  bool operator==(const AnalysisRepresentation&) const = default;
};

struct AnalysisOutputFormat {
  std::optional<AnalysisOutputId> id;
  std::uint64_t generation;
  std::uint64_t stream_id;
  CaptureFormat source_format;
  AnalysisDispatch dispatch;
  std::vector<AnalysisRepresentation> representations;
  bool operator==(const AnalysisOutputFormat&) const = default;
};

struct AnalysisOutputStatus {
  std::optional<std::size_t> profile_index;
  std::vector<AnalysisOutputFormat> outputs;
};

struct AnalysisDelivery {
  AnalysisBackpressure backpressure = AnalysisBackpressure::KeepLatest;
  std::size_t pending_capacity = 1;
  std::size_t max_in_flight = 1;
  std::optional<double> max_fps;
  bool operator==(const AnalysisDelivery&) const = default;
};

struct AnalysisSubscriptionOptions {
  AnalysisOutputId output;
  AnalysisDelivery delivery;
  AnalysisFrameCallback on_frame;
};

} // namespace huxerui::camera
```

- `CameraOptions::analysis` is declared as `std::optional<AnalysisConfig> analysis`. The common and advanced forms share this option. An advanced profile specifies a complete acceptable output combination. The backend first preserves baseline preview and the device's supported photo and recording paths, then tries profiles, formats, and GPU interop mechanisms in preference order. Format lists must be nonempty. A GPU request lists acceptable interop mechanisms. A CPU request leaves that list empty. Specify both dimensions or set both to zero. Frame rate and delivery rate limits must be positive and finite. `max_in_flight` must be at least one.
- **Group representations by sample.** An output has at least one representation and at most one of each `AnalysisAccess`. If an output requests CPU and GPU access together, both representations must satisfy the request and come from the same sample. They arrive as one frame. Use two output IDs for independent CPU and GPU streams. Streams share a sample ID only when the backend can establish that they came from the same sample. Android delivers `ImageAnalysis` and preview textures on separate streams. An Android profile can use separate output IDs or fall back to a profile with one representation.
- **Inspect negotiated paths and transfer costs.** Direct access is allowed by default. `allowed_transfers` authorizes each kind of library-side operation individually, including CPU copies, GPU copies, uploads, readbacks, and conversions. `CameraSession::AnalysisOutputs() const` returns `AnalysisOutputStatus` with the active outputs and their actual paths. It also works for the common configuration, where the default output has an empty `id`. Report full-frame operations in the chosen path, including reused preview uploads and snapshot copies. Adding a reference or creating a read-only view of the same resource is borrowing. Device measurements establish the cost of work inside the driver.
- **Bind an output explicitly.** `CameraSession::SubscribeAnalysis(AnalysisSubscriptionOptions options) const` returns `AnalysisResult<AnalysisSubscription>`. Applications assign nonzero output IDs that are unique within a profile. Reuse an ID across profiles for the same purpose. If a fallback omits an ID, its subscription waits for an available configuration. `AnalysisSubscription::EffectiveDelivery() const` returns the current limits as `std::optional<AnalysisDelivery>` when a matching output is running.
- **Retain selected representations.** `TryRetain()` retains all representations of the same sample at once. To hold one representation, call `AnalysisFrameView::TryRetain(AnalysisAccess access) const`, which returns `AnalysisResult<AnalysisFrameLease>`. An absent or scoped-only representation returns `Unavailable`.

### Platform GPU Submission

The platform functions below return `AnalysisResult<void>`. Each takes `const AnalysisGpuFrame& frame`, the platform-specific argument if any, the `encode` callback, and `AnalysisGpuCompletion completed = {}`, in that order. The adapter obtains read access before it calls the encoder and tracks the resources and completion signals for that GPU read. `Busy`, `WrongThread`, and `DeviceLost` can prevent submission. Imported objects are valid for that submission only.

| Method | Platform argument and encoder type | Completion and release |
| --- | --- | --- |
| `android::SubmitAnalysisGl` | Uses the calling thread's current EGL context. The encoder is `std::function<void(const AnalysisGlImage& image)>`. Submit native OES on the capture context and snapshots on a compatible context. | The adapter tracks completion on the same queue. The next OES latch follows resource ordering on the same context. Retain the snapshot reference and imported texture through completion, then delete the imported texture on a compatible context. |
| `ios::SubmitAnalysisMetal`, `macos::SubmitAnalysisMetal` | Takes `id<MTLCommandQueue> queue`. The encoder is `std::function<void(id<MTLCommandBuffer>, std::span<const AnalysisMetalPlane>)>`. The caller encodes into the supplied command buffer and the adapter commits it. | Release the `CVMetalTextureRef` and capture buffer reference after the command buffer completes. |
| `windows::SubmitAnalysisD3D11` | Takes a validated `ID3D11DeviceContext& context`. The encoder is `std::function<void(ID3D11Texture2D&, std::uint32_t subresource_index)>`. Input is a synchronized native subresource or compatible BGRA snapshot. | Use a GPU fence or event query to confirm that the final read has completed. Release shared access, then return the sample or snapshot. |
| `linux::SubmitAnalysisDmaBufEgl` | Uses the calling thread's current EGL context. The encoder is `std::function<void(std::span<const AnalysisGlImage>)>`. It receives imported read-only planes or a combined texture after acquire synchronization. | The adapter issues a release signal on the same context. The capture queue returns the buffer after it signals. Negotiate this mode when the driver and rendering stack can provide the required synchronization. |
| `web::SubmitAnalysisVideoFrame` | Takes `const emscripten::val& device`, a WebGPU `GPUDevice` in the current realm. The encoder is `std::function<void(const emscripten::val& encoder, const emscripten::val& external_texture)>`. The adapter submits the encoded commands to the device's queue. | Keep the `VideoFrame` open until the submitted GPU reads complete, then close it in its owning realm. |

Platform headers define `AnalysisGlImage` as a borrowed value containing `std::uint32_t texture_name`, `std::uint32_t texture_target`, `std::array<float, 16> uv_transform`, and `bool origin_top_left`. The column-major matrix maps top-left image UVs to sampling UVs. The iOS and macOS headers each declare `AnalysisMetalPlane` in their platform namespace with an `id<MTLTexture> texture` and a `std::uint32_t plane_index`. Each adapter exposes the negotiated read-only representation. A D3D11 consumer creates shader views for native multiplane resources using the format and subresource index. [iOS header](../include/huxerui/ios/camera_analysis.h) · [macOS header](../include/huxerui/macos/camera_analysis.h)

Synchronous GPU submission errors occur before acceptance. On acceptance, the adapter takes responsibility for the input's lifetime and reports one final result to a registered `completed` callback. If the encoder throws, the adapter protects any queued commands and reports `CallbackFailed` after they are safe to release. The completion callback runs asynchronously on the adapter's documented queue and can run after the subscription closes. The application holds the destination buffer through completion, can then read back the result, and checks the generation before publishing it. When the platform cannot track completion, use a negotiated snapshot or CPU path. Keep fence waits, readback, and UI waits off the capture callback.

## Session and Subscription State Transitions

The outer `CameraSession` uses its existing states. Analysis can negotiate during `Starting`. The outer session can reach `Running` before analysis is ready. `Stopped` and `Suspended` can reopen. `Closed` is terminal and follows unmount of the composition that owns the session. The current implementation checks session generations, waits for the old backend to stop before reopening, and posts status to the UI thread. [Session states](../include/huxerui/camera.h#L77) · [Reconciliation and generations](../src/camera_session.cpp#L277) · [Owner closure](../src/camera_session.cpp#L401)

| Outer session transition | Trigger and action |
| --- | --- |
| `Stopped / Suspended → Starting → Running` | Capture is requested and the app is in the foreground. After authorization and a successful backend open, the session starts running. |
| `Starting / Running → Stopping → Stopped / Suspended` | The user stops capture or the app enters the background. Analysis closes the old generation before the backend stops. A native interruption can report `Suspended` directly, closing analysis admission immediately. |
| `Starting / Running → Stopping → Starting` | A camera switch or a configuration change requires reopening. Release resources that depend on the old device, then open according to the latest capture intent. |
| `Starting / Running → Failed` | Authorization, the device, or baseline capture fails. A running session first goes through stop and cleanup. `Retry()` or a new runnable capture intent starts another attempt. |
| Any state → `Closed` | The owning composition unmounts. The UI handle enters its terminal state immediately. The device and retained resources follow asynchronous cleanup. |

| Analysis transition | Trigger and action |
| --- | --- |
| `Disabled → Suspended` | Analysis is configured while capture is inactive or the app is in the background. Keep the configuration and report an empty output. |
| `Disabled → Negotiating` | Analysis is enabled and capture is requested. Negotiate after permission is granted. The reported output is empty. |
| `Negotiating → Running / Unavailable` | Commit the selected output, generation, and delivery constraints before admitting callbacks. If all candidates fail, keep baseline camera output and report an analysis error. |
| `Running → Running` | Add or cancel subscriptions, or apply a configuration that the same physical stream can satisfy. Subscription changes affect dispatch only. If the representation or frame format changes, close admission for the old generation and advance it before delivery resumes. |
| `Disabled / Running / Unavailable` with pending reconfiguration | An analysis-only change requires reopening during recording. Keep the committed outputs, set `reconfiguration_pending`, and apply the latest request after recording ends. |
| `Disabled / Negotiating / Running / Unavailable → Reconfiguring → Negotiating` | Analysis needs to rebind a stream, switch cameras, or change devices. Close admission for the old generation, empty pending queues, and wait for loans that must return before unbinding. Then negotiate the new stream. Camera switches follow the existing photo interruption and recording finalization rules. |
| `Negotiating / Running / Reconfiguring / Unavailable → Stopping → Suspended` | The app enters the background, the system interrupts capture, or capture stops. Close admission, retire the generation, and keep the analysis configuration. |
| Any state → `Disabled` | The application removes the configuration. Close admission first. If loans depend on the output, drain them in `Stopping`. When unbinding requires a reopen during recording, defer physical unbinding and set `reconfiguration_pending`. |
| `Suspended / Unavailable → Negotiating` | Capture resumes in the foreground, the device changes, or the application explicitly retries the configuration. Start a new generation and recheck native formats, retention, and fallback. Handle ordinary overload through frame admission. |
| Any enabled state → `Stopping → Unavailable` | A device-level failure in the outer session closes admission. Keep the diagnostic. A failure before opening the device can go directly to `Unavailable`. |
| Any state → `Stopping → Disabled` | The owning composition unmounts and the outer session enters `Closed`. Close all subscriptions. Independent leases and GPU work can finish cleanup after the hardware stops. |

`Running` means the backend has committed the negotiated configuration. The first frame may still be in transit. `AnalysisStatus::generation` identifies the active generation. Common configuration also fills `format`. `AnalysisOutputs()` reports the committed outputs available for analysis. For advanced configuration, `profile_index` is a zero-based index in the committed configuration. Common configuration leaves it empty. During pending reconfiguration, status describes the original active configuration. Clear committed output descriptions on stop, generation change, and binding failure. UI status is published asynchronously. Use the generation carried by the frame in analysis callbacks.

| Subscription transition | Trigger and action |
| --- | --- |
| Created → `Waiting` | A valid subscription waits for negotiation of the default output or selected advanced output ID. |
| `Waiting / Paused / Unavailable → Running` | The current generation provides a matching output and supports the subscription's dispatch constraints. Report the effective delivery settings and limits. |
| `Waiting / Paused / Running → Unavailable` | The active configuration lacks the default output or requested ID, the device lacks a required capability, or the producer has no direct-consumer slot. The subscription can recover after renegotiation or when a slot becomes available. With analysis disabled, a new subscription waits for configuration and a previously running subscription moves to `Paused`. |
| `Running → Paused` | Capture stops, switches cameras, reconfigures, or enters the background. Close admission for that generation and release pending frames. The subscription waits for a new generation. |
| `Running → Failed` | An application frame callback throws or the subscription's execution environment fails permanently. Release pending frames and record diagnostics. The application can cancel and subscribe again. A recoverable `Busy` affects the current frame only. |
| Any state except `Closed` → `Cancelling → Closed` | Explicit cancellation, destruction, or owner closure stops admission. Count callbacks that have entered admission as in flight. Close the subscription after the last such callback returns. |

Closing and entering callback admission use the same short critical section. A callback admitted before cancellation can still run. `Closed` and completion of `WaitClosedAsync()` indicate that all frame callbacks have returned. Inside a frame callback, avoid waiting synchronously for its own closure, the UI, or the next generation. Asynchronous GPU completions follow the terms of their submission.

## Frame Admission, Backpressure, and Release

| Stage | Behavior |
| --- | --- |
| Sample arrival | Record generation, stream, and sequence. Check the current generation, subscribers, sampling rate, and resource budget. The backend returns the sample immediately when no consumer is eligible. |
| Reservation and delivery | Reserve capacity under the subscriber's policy and backend pool budget before mapping, copying, or importing. Generate shared representations once. Recheck the generation before enqueueing, and return the reservation and resources if the frame is stale. |
| `KeepLatest` | Allow one pending frame by default. A newer frame replaces the oldest frame whose callback has yet to start. Callbacks in flight, leased frames, and submitted GPU work retain their inputs. |
| `DropIncoming` | Preserve queued frames in order and skip new arrivals once the queue is full. Applications handle gaps using sequence numbers and time differences. |
| Budget exhaustion | Skip new input before copying, conversion, GPU submission, or readback wherever possible. A backend slot becomes available after its previous resources have actually been returned, including for a just-evicted pending frame. |
| Normal release | At callback exit, release temporary mappings and scoped references. The final holder triggers backend release after the queue reference, leases, and GPU input reads have ended. Release each resource exactly once. |
| Interrupted release | After closing the generation, discard pending frames. Retain GPU resources until reads finish or the adapter confirms device loss and driver ownership of cleanup. End active CPU mappings before unbinding. |

The default for each subscriber is one in-flight frame and one pending frame. `max_in_flight` counts distinct frames held by the subscriber across callbacks, leases, and GPU reads. A `pending_capacity` of zero allows direct delivery when a consumer slot is available. The adapter can lower these limits. Inspect the actual settings through `EffectiveDelivery()`. Scoped GPU delivery and native CameraX delivery can operate with zero pending slots. GPU submission also has backend command and readback limits. Return `Busy` at the limit to prevent repeat submissions on one frame from bypassing the budget.

The backend reserves enough camera buffers to sustain capture. Identical representations for one sample share a slot across subscribers. Different representation groups have separate slots. Independent snapshots held from old generations still count against the session's analysis budget. Statistics accumulate until the subscription closes. `platform_dropped` comes from the subscribed capture stream when observable. V4L2 reports gaps in its driver sequence. Consumers aggregating multiple subscriptions to the same stream count those gaps once. Recording has its own queue and budget.

On a camera switch or stop, **close admission for the old generation, clear pending frames, drain loans that depend on the old binding, unbind, and restart if the latest capture intent requests it**. Independent snapshots and GPU work that can safely outlive the device may release later. Drain device-dependent loans asynchronously while the UI continues processing messages. For subscriptions that require predictable stop time, negotiate snapshots that can release independently. If an application holds a scoped borrow for a long time, keep its memory until reading ends and report the stop delay when possible. Permission revocation, disconnection, and device loss close new access. Already submitted work follows the platform's invalidation rules.

## Platform Delivery and Release

### Android

- **Native CPU luma.** Negotiate `ImageAnalysis` with `Preview` and `ImageCapture` in the current CameraX lifecycle. Include it in size, FPS, and rebinding candidates. Use `YUV_420_888`, a dedicated analyzer executor, and `KEEP_ONLY_LATEST`. The analyzer checks the generation and obtains the valid Y range, crop, stride, and rotation from `ImageProxy`. JNI exposes a read-only direct buffer for the duration of the borrow. The analyzer closes the proxy at exit. When analysis is slow, CameraX keeps the latest candidate. The next analysis callback waits for the held proxy to close while preview can continue capturing. If retention is required beyond callback exit or unbinding, negotiate a Y copy at admission and close the proxy immediately after copying.
- **GPU.** After `updateTexImage()` on the preview frame thread, submit sampling directly from the OES texture with its timestamp and transform on the capture EGL context. The application can keep its own result and readback slots. The raw OES borrow ends before the next latch. Use a `GlFrame` snapshot for independent asynchronous retention. It holds rendered RGBA and reports the source draw and GPU copy. Validate EGL capabilities, sampling order, and completion handling for the OES path. The current frame thread creates an OpenGL ES 2 context.
- **Overload, switching, and stop.** If analysis has no slot, close the CPU proxy or skip GPU analysis submission while preview continues. On stop, close analyzer admission and let all admitted native Y visitors exit and close their proxies before unbinding `ImageAnalysis`. Wait for CameraX to return the preview Surface, then stop the producer frame thread and tear down EGL. Release independent snapshots under their lease and compatible-context rules. If the device cannot support all three use cases, lower analysis resolution first, then try the permitted fallback or disable analysis.

[CameraX output binding and frame-rate changes](../platform/android/src/main/java/org/huxerui/lib/camera/CameraModule.java#L383) · [CameraX stop sequence](../platform/android/src/main/java/org/huxerui/lib/camera/CameraModule.java#L785) · [EGL setup](../platform/android/src/main/java/org/huxerui/lib/camera/CameraSurface.java#L40) · [OES sampling and publication](../platform/android/src/main/java/org/huxerui/lib/camera/CameraSurface.java#L201) · [SDK snapshot import](../../HuxerUI/include/huxerui/android/external_texture.h#L23) · [CameraX delivery and unbinding](https://developer.android.com/reference/androidx/camera/core/ImageAnalysis.Analyzer) · [CameraX backpressure](https://developer.android.com/reference/androidx/camera/core/ImageAnalysis#STRATEGY_KEEP_ONLY_LATEST)

### iOS

- **Delivery.** Negotiate device-supported `420v` or `420f` on the same `AVCaptureVideoDataOutput`. The sample delegate publishes the `CVPixelBuffer` for preview and offers it to analysis. If the device or an existing processor requires BGRA, report the selected fallback or conversion cost. Verify the format combination for preview, photography, recording, and source resizing.
- **Release and overload.** Retain the `CVPixelBuffer` when a slot is available. The CPU worker locks plane 0 for reading and unlocks it as soon as the visitor returns. Metal imports the planes and retains each `CVMetalTextureRef` until its command buffer completes, then releases the buffer reference. Preview and recording also use capture pool capacity. Keep late-frame dropping enabled on the capture queue. If the analysis pool is full, drop the analysis candidate before retaining or importing it.
- **Switching and stop.** Close admission and remove the sample delegate on the serial capture queue, then stop the session. Retained samples that can outlive capture and their GPU reads follow lease rules. Report access failures after an interruption according to device state. On resume, recheck formats and orientation for built-in and external cameras before delivering from the new generation.

[iOS video output](../platform/ios/src/camera.mm#L531) · [Sample callback](../platform/ios/src/camera.mm#L627) · [Stop](../platform/ios/src/camera.mm#L1038) · [SDK pixel buffer retention](../../HuxerUI/include/huxerui/ios/external_texture.h#L101) · [Pixel format selection](https://developer.apple.com/documentation/technotes/tn3121-selecting-a-pixel-format-for-an-avcapturevideodataoutput) · [Metal import and resource lifetime](https://developer.apple.com/documentation/corevideo/cvmetaltexturecachecreatetexturefromimage(_:_:_:_:_:_:_:_:_:))

### macOS

- **Delivery.** The macOS AVFoundation backend negotiates NV12 or BGRA and prefers to share one sample, as on iOS. Select formats based on the actual capabilities of built-in, UVC, and virtual cameras. Honor the connection's orientation and mirroring semantics and record transforms needed to place overlays.
- **Release and overload.** Map read-only pixels on the analysis queue or import them through the Metal adapter. Return the buffer after the last reference and GPU read complete. Use a bounded luma copy when slow consumers would otherwise hold the device's capture buffers.
- **Switching and stop.** Remove the delegate and stop the old session on the macOS serial capture queue. Return independently retained samples after their last reads. On USB disconnection or a media service error, discard pending frames and close the old generation. Renegotiate after reopening.

[macOS output configuration](../platform/macos/src/camera.mm#L355) · [Sample callback](../platform/macos/src/camera.mm#L430) · [Stop](../platform/macos/src/camera.mm#L701) · [AVFoundation frame drops and capture pools](https://developer.apple.com/library/archive/technotes/tn2445/_index.html)

### Windows

- **Delivery.** Probe camera-supported NV12 and actual DXGI samples through the Media Foundation Capture Engine and `IMFDXGIDeviceManager`. Inspect the original sample in `OnSample` before choosing direct access or conversion. The CPU path maps system-memory NV12 read-only. The GPU path holds `IMFSample`, the `IMFDXGIBuffer` resource, and its subresource index. Convert preview to the BGRA8 format accepted by the SDK. If optional analysis setup cannot start preview, retry the system-memory plan and the baseline RGB32 sink as applicable. RGB32 can supply converted luma before upload. The GPU snapshot reports the transfers used for its actual source.
- **Release and overload.** Give a sample to an analysis worker or lease when its lifetime can extend beyond the MF callback. Unlock scoped buffer mappings at exit. Skip an analysis frame when the GPU snapshot is busy or the device is incompatible. The adapter serializes access to the D3D11 immediate context and holds sample and subresource references until the final GPU read completes.
- **Switching and stop.** Close analysis admission on the control queue, detach sample delivery, and stop preview. Wait for reads that depend on the old MF source before cleaning it up. Independent snapshots and device queues follow their own completion conditions. On device removal, retire the old generation and reopen only with an available camera and a valid D3D11 device.

[Capture Engine and fallback](../platform/windows/src/camera.cpp#L850) · [D3D11 submission](../platform/windows/src/analysis_d3d11.cpp) · [MF D3D manager](https://learn.microsoft.com/en-us/windows/win32/medfound/mf-capture-engine-d3d-manager) · [DXGI buffer interface](https://learn.microsoft.com/en-us/windows/win32/api/mfobjects/nn-mfobjects-imfdxgibuffer)

### Linux

- **Delivery.** The V4L2 backend derives preview and analysis from the same capture stream. The capture thread calls `DQBUF` and provides CPU planes from the negotiated NV12, YUYV, or GREY format. YUYV can expose luma with a pixel stride of two. DMA-BUF GPU access requires an exportable driver buffer and a compatible EGL import. The CPU fallback copies luma into an independent buffer.
- **Release and overload.** The capture thread calls `QBUF` for a buffer after its CPU readers and GPU reads finish. Preserve enough buffers for continued capture. When no loan is available, skip analysis of that sample. A valid DMA-BUF file descriptor and permission to reuse its pixels are separate conditions.
- **Switching and stop.** Stop delivery and sample acquisition, drain readers that depend on the driver pool, then call `STREAMOFF`, unmap the buffers, and close the device. Each loan returns to its original V4L2 stream. Independent copies follow the normal lease rules.

[V4L2 capture backend](../platform/linux/src/camera.cpp) · [SDK Linux GDK import constraints](../../HuxerUI/include/huxerui/linux/external_texture.h#L58) · [V4L2 buffer return](https://docs.kernel.org/userspace-api/media/v4l/vidioc-qbuf.html)

### Web

- **Delivery.** The browser backend uses one `MediaStreamTrack` and creates `VideoFrame` objects for preview and analysis. It samples using `requestVideoFrameCallback`, with animation frames as the scheduling fallback. WebGPU imports external textures when supported. CPU output uses Canvas and requires an advanced profile that permits copying, readback, and conversion.
- **Release and overload.** A GPU analysis frame holds a `VideoFrame` clone. The adapter keeps it open through its final GPU use and releases it in its owning realm. Preview and analysis delivery both use the browser main thread. If the analysis budget is full, skip Canvas readback or GPU clone creation for that sample.
- **Switching and stop.** Close the generation, cancel the video callback or reader, stop the old track, and close waiting frames. The recipient closes transferred frames in its owning realm. Clean up submitted GPU work on completion or device loss. Discard stale Promise results and release any resources they return. Recheck capture capabilities after permission revocation or foreground resume.

[Browser capture backend](../platform/web/src/camera.cpp) · [SDK Web texture threading and cloning](../../HuxerUI/include/huxerui/web/external_texture.h#L17) · [WebCodecs VideoFrame](https://www.w3.org/TR/webcodecs/#videoframe-interface) · [WebGPU external textures](https://www.w3.org/TR/webgpu/#external-texture-creation)

## Implementation Boundaries and Acceptance

The shared layer selects profiles and manages generations, subscription state, queues, statistics, and lease budgets. Backends negotiate capture formats and manage platform frame lifetimes, pixel mapping, GPU synchronization, and thread-affine release. Camera exports Lib-Media's pixel rectangle and color types through the public frame metadata. All supported paths are subject to the following criteria. [Shared implementation](../src/camera_analysis.cpp) · [Public media dependency](../CMakeLists.txt#L93)

| Check | Acceptance criteria |
| --- | --- |
| Configuration and fallback | Recomposition with the same intent keeps the existing capture session. Adding or removing subscribers requires no reopen. If a combination cannot run, report the actual profile or analysis unavailability and preserve the previously supported preview, photo, and recording paths. Expose deferred analysis reconfiguration during recording. |
| Timing and geometry | Use synthetic corner markers and device captures to cover crop, row padding, rotation, mirroring, bit depth, full range, and video range. Grouped representations match the same sample. Reject overlay placement when the generation, clock, or geometry revision cannot be matched. |
| Overload | Make CPU processing or GPU readback take longer than a frame period. Verify that preview and capture continue, memory stays within budget, retained contents remain stable, and both queue policies produce the expected sequence gaps. Stress multiple subscribers and outstanding frames from multiple old generations. |
| Cancellation and failures | Repeat camera switches, stops, and unmounts with frames waiting, mapped, or executing on the GPU. Cover foreground recovery, permission revocation, device disconnection, and GPU context loss. Verify exactly-once resource return, callback quiescence after closure, and rejection of stale results. |
| Device and driver coverage | Test CameraX use-case combinations and EGL paths on Android. Test built-in, USB, and virtual cameras and NV12 recording on Apple platforms. On Windows, test RGB32 and NV12, system-memory and DXGI samples, and integrated and discrete graphics. On Linux, test V4L2 driver buffer availability and DMA-BUF synchronization. On Web, test browser APIs, permissions, WebGPU import, frame closure, and suspension and resume. |
| Analysis workloads | Compare copied input, native luma, direct GPU input, and GPU snapshots with representative tasks such as barcode detection, document boundary detection, and GPU inference. Measure P50/P95 capture-to-result latency, valid results per second, workload completion or result quality, preview frame rate, CPU/GPU utilization, and thermals during sustained capture. For screen-based targets, vary display refresh rate, exposure, and capture frame rate. |

Review the rules for deferring reconfiguration during recording, stopping while native buffers are borrowed, and specifying GPU queues and completion conditions. Advertise each platform capability and fallback where the backend can uphold its contract.
