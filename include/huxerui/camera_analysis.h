#pragma once

/// @file
/// @brief Camera analysis configuration, borrowed frames, and subscriptions.
///
/// Set CameraOptions::analysis and subscribe through CameraSession. Analysis samples come from the
/// capture session before frame processing and output sizing. Read the negotiated format to determine
/// which representations and lifetimes are available on the current device.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include <huxerui/geometry.h>
#include <huxerui/media_format.h>
#include <huxerui/task.h>

namespace huxerui::camera {

/// @brief Clockwise rotation required to orient a cropped source.
enum class PreviewRotation {
  /// No remaining rotation.
  R0,
  /// Rotate 90 degrees clockwise and exchange the cropped width and height.
  R90,
  /// Rotate 180 degrees clockwise.
  R180,
  /// Rotate 270 degrees clockwise and exchange the cropped width and height.
  R270,
};

/// @brief Configured capture frame rate bounds in frames per second.
struct FrameRateRange {
  /// Minimum configured rate in frames per second.
  double min_fps = 0;
  /// Maximum configured rate in frames per second.
  double max_fps = 0;

  bool operator==(const FrameRateRange&) const = default;
};

/// @brief Video frames delivered by the platform before Camera processes or sizes them.
struct CaptureFormat {
  /// Width in physical pixels, in the platform's delivered orientation.
  std::uint32_t pixel_width = 0;
  /// Height in physical pixels, in the platform's delivered orientation.
  std::uint32_t pixel_height = 0;
  /// Configured rate bounds, if known. The bounds can be equal for a fixed rate.
  /// Delivered frames can arrive at a lower rate. Use capture timestamps for frame timing.
  std::optional<FrameRateRange> frame_rate;

  bool operator==(const CaptureFormat&) const = default;
};

/// @cond INTERNAL
namespace detail {
struct AnalysisFrameUse;
struct AnalysisSubscriptionData;
struct AnalysisGpuAccess;
class AnalysisHub;
} // namespace detail
/// @endcond

/// @brief Representation of a captured image selected for analysis.
enum class AnalysisAccess {
  /// Read-only plane mapping on the CPU.
  Cpu,
  /// Read-only sampling through a compatible GPU adapter.
  Gpu,
};

/// @brief Input preference for the common, single-output configuration.
enum class AnalysisInput {
  /// Borrow the existing 8-bit luma samples. Check the plane's pixel stride for packed formats.
  DirectLuma,
  /// Copy the existing 8-bit luma samples into independent storage while preserving their values.
  CopiedLuma,
  /// Derive 8-bit luma from a CPU-accessible color image.
  ConvertedLuma,
  /// Access the GPU image delivered by the capture backend.
  DirectGpu,
  /// Access a stable GPU snapshot. The path can require an upload, copy, or color conversion.
  GpuSnapshot,
};

/// @brief Whether the application can hold a representation beyond its frame callback.
enum class AnalysisRetention {
  /// Borrow within the callback. A GPU adapter can extend the resource's lifetime for submitted work.
  Scoped,
  /// Obtain a lease to keep the representation beyond the callback and across normal capture shutdown.
  Retainable,
};

/// @brief Pixel layout of an analysis representation, independent of display orientation.
enum class AnalysisPixelFormat {
  /// 8-bit luma samples. Consult pixel_stride even when only one plane is present.
  Luma8,
  /// Luma samples in 16-bit storage. The plane describes the significant bits.
  Luma16,
  /// Three logical Y, U, and V planes with platform-provided strides and possible shared storage.
  Yuv420Flexible,
  /// Planar 8-bit 4:2:0 with separate Y, U, and V planes in that order.
  I420,
  /// 8-bit 4:2:0 with a Y plane followed by an interleaved U/V plane.
  NV12,
  /// 10-bit 4:2:0 in 16-bit storage with a Y plane followed by an interleaved U/V plane.
  P010,
  /// Packed 8-bit 4:2:2 in Y0, U, Y1, V byte order. A sample group holds two pixels.
  YUY2,
  /// Packed 8-bit blue, green, red, and alpha channels in byte order.
  BGRA8,
  /// Packed 8-bit red, green, blue, and alpha channels in byte order.
  RGBA8,
  /// Layout interpreted by the negotiated GPU adapter, such as an external texture.
  Opaque,
};

/// @brief Platform GPU adapter required to read a representation.
enum class AnalysisGpuInterop {
  /// Android OpenGL ES with a compatible EGL context.
  OpenGles,
  /// Metal on iOS or macOS.
  Metal,
  /// Direct3D 11 on Windows.
  D3D11,
  /// Linux DMA-BUF imported through EGL.
  DmaBufEgl,
  /// A browser VideoFrame imported as a WebGPU external texture.
  WebGpuVideoFrame,
};

/// @brief Execution context of frame callbacks.
enum class AnalysisDispatch {
  /// An analysis worker or a platform analysis callback thread for scoped delivery.
  Worker,
  /// The capture producer thread with its graphics context current.
  ProducerGpu,
  /// The browser main thread, in the realm that owns the frame.
  BrowserMain,
};

/// @brief Failure category for an analysis operation.
enum class AnalysisErrorCode {
  /// An argument is invalid for the operation.
  InvalidArgument,
  /// The requested representation, import, or capability is unavailable.
  Unavailable,
  /// The operation requires an output or resource that has yet to become ready.
  NotReady,
  /// The required resource is currently in use.
  Busy,
  /// The current thread or graphics context cannot perform the operation.
  WrongThread,
  /// The operation was interrupted, for example by session closure.
  Interrupted,
  /// The graphics device or completion signal was lost during GPU work.
  DeviceLost,
  /// Frame delivery or processing failed.
  CaptureFailed,
  /// An application frame callback or GPU encoder threw an exception.
  CallbackFailed,
};

/// @brief Analysis failure with a stable category and diagnostic text.
struct AnalysisError {
  /// Category for programmatic handling.
  AnalysisErrorCode code;
  /// Diagnostic text. Use code for branching.
  std::string message;

  bool operator==(const AnalysisError&) const = default;
};

/// @brief Value or failure returned by an analysis operation.
template <class T> using AnalysisResult = Result<T, AnalysisError>;

/// @brief Configures one analysis output with the default delivery settings.
/// @see AdvancedAnalysisOptions, CameraSession::SubscribeAnalysis()
struct AnalysisOptions {
  /// Acceptable inputs in preference order. Supply at least one input.
  std::vector<AnalysisInput> preferred_inputs = {AnalysisInput::DirectLuma};
  /// Weakest acceptable lifetime. Retainable candidates also satisfy a Scoped request.
  AnalysisRetention minimum_retention = AnalysisRetention::Scoped;

  bool operator==(const AnalysisOptions&) const = default;
};

/// @brief Negotiated description of the common analysis output.
struct AnalysisFormat {
  /// Selected input from AnalysisOptions::preferred_inputs.
  AnalysisInput input;
  /// Pixel layout made available to the callback.
  AnalysisPixelFormat pixel_format;
  /// Capture stream settings before analysis conversion or preview processing.
  CaptureFormat source_format;
  /// Lifetime the delivered representation supports.
  AnalysisRetention retention;
  /// Execution context of frame callbacks.
  AnalysisDispatch dispatch;
  /// Required adapter for a GPU input. Empty for CPU inputs.
  std::optional<AnalysisGpuInterop> gpu_interop;

  bool operator==(const AnalysisFormat&) const = default;
};

/// @brief Lifecycle of analysis within a camera session.
enum class AnalysisState {
  /// Analysis is disabled or the owning session has closed.
  Disabled,
  /// The backend is determining which configured outputs it can supply.
  Negotiating,
  /// At least one configured output is selected. Its first frame may still be pending.
  Running,
  /// Delivery is paused while the capture configuration or device changes.
  Reconfiguring,
  /// Capture is inactive. Delivery may resume with a new generation.
  Suspended,
  /// Delivery is closing and the backend can be waiting for outstanding borrows to end.
  Stopping,
  /// The current session cannot supply a requested output combination.
  Unavailable,
};

/// @brief Observed analysis state and currently negotiated common output, if any.
struct AnalysisStatus {
  /// Current analysis lifecycle state.
  AnalysisState state = AnalysisState::Disabled;
  /// Active common output. Inspect CameraSession::AnalysisOutputs() for advanced outputs.
  std::optional<AnalysisFormat> format;
  /// Active analysis generation. Empty until negotiation commits an output.
  std::optional<std::uint64_t> generation;
  /// A requested change is deferred until active recording ends.
  bool reconfiguration_pending = false;
  /// Diagnostic associated with the current analysis state, when available.
  std::optional<AnalysisError> error;

  bool operator==(const AnalysisStatus&) const = default;
};

/// @brief Identifies a captured frame within one camera session.
struct AnalysisFrameId {
  /// Changes when analysis binds a new capture generation or negotiates a different output.
  std::uint64_t generation;
  /// Capture stream within the generation. Several logical outputs can share it.
  std::uint64_t stream_id;
  /// Increasing frame number for this stream within the generation. Delivery can contain gaps.
  std::uint64_t sequence;

  bool operator==(const AnalysisFrameId&) const = default;
};

/// @brief Capture timestamp with its source clock identity.
struct AnalysisCaptureTime {
  /// Capture time in nanoseconds in the clock identified by clock_id.
  std::chrono::nanoseconds timestamp;
  /// Clock domain scoped to the session. Compare timestamps only within the same domain.
  std::uint64_t clock_id;
  /// Equivalent steady-clock time when the backend can establish it.
  std::optional<std::chrono::steady_clock::time_point> host_time;
};

/// @brief Metadata shared by all representations of a delivered sample.
struct AnalysisFrameInfo {
  /// Frame identity used to discard stale results after a capture change.
  AnalysisFrameId id;
  /// Source capture time. Empty when the backend cannot provide one.
  std::optional<AnalysisCaptureTime> capture_time;
  /// Session-scoped identity shared by outputs that are known to use the same captured sample.
  std::optional<std::uint64_t> source_sample_id;
};

/// @brief Mapping from analysis image pixels to the underlying preview texture.
struct AnalysisPreviewMapping {
  /// Compare with CameraStatus::preview_geometry_revision before positioning an overlay.
  std::uint64_t geometry_revision;
  /// Maps top-left-origin image pixels to normalized preview texture coordinates.
  /// CameraPreview applies its rotation, mirroring, and fitting separately.
  Transform2D pixels_to_preview_uv;
};

/// @brief Pixel layout, orientation, and available color metadata of one representation.
struct AnalysisImageInfo {
  /// Pixel layout accessible through this representation.
  AnalysisPixelFormat format;
  /// Width in physical pixels before cropping or rotation.
  std::uint32_t pixel_width;
  /// Height in physical pixels before cropping or rotation.
  std::uint32_t pixel_height;
  /// Visible region in the delivered image's pixel coordinates, before rotation.
  media::VideoRectangle visible;
  /// Clockwise rotation needed to orient the visible region for display.
  PreviewRotation rotation;
  /// Whether the delivered image is already horizontally mirrored.
  bool mirrored;
  /// Nominal range of the samples. Unknown when the backend cannot identify it.
  media::ColorRange range;
  /// Encoded color primaries, when available.
  media::ColorPrimaries primaries;
  /// Encoded transfer characteristic, when available.
  media::ColorTransfer transfer;
  /// Encoded luma and chroma matrix coefficients, when available.
  media::ColorMatrix matrix;
  /// Mapping to preview when the backend can describe the correspondence.
  std::optional<AnalysisPreviewMapping> preview_mapping;
};

/// @brief Read-only description of a mapped CPU plane.
///
/// Use first_row_offset and row_stride to locate a row, then use pixel_stride to locate a sample
/// or packed sample group. Plane dimensions can differ from the image dimensions. Plane spans can
/// share storage and are valid only during the AnalysisCpuVisitor call.
struct AnalysisPlaneView {
  /// Addressable bytes for the plane. The last row can omit trailing padding.
  std::span<const std::byte> bytes;
  /// Offset in bytes from the beginning of bytes to the first logical row.
  std::size_t first_row_offset;
  /// Signed byte distance between consecutive logical rows.
  std::ptrdiff_t row_stride;
  /// Byte distance between adjacent samples or packed sample groups.
  std::size_t pixel_stride;
  /// Number of samples or sample groups across a logical row.
  std::uint32_t sample_width;
  /// Number of logical rows in this plane.
  std::uint32_t sample_height;
  /// Number of meaningful bits in a stored component.
  std::uint8_t significant_bits;
  /// Bit position of the least significant meaningful bit within a stored component.
  std::uint8_t least_significant_bit;
};

/// @brief Synchronous visitor for the read-only image description and mapped planes.
/// @see AnalysisFrameView::WithCpuPlanes()
using AnalysisCpuVisitor = std::function<void(
    const AnalysisImageInfo&, std::span<const AnalysisPlaneView>)>;

/// @brief Borrowed GPU image accepted by the adapter identified by Interop().
///
/// Obtain this image from AnalysisFrameView::Gpu(). Its lifetime follows the frame view. A successful
/// adapter submission separately holds the resources needed for its GPU reads.
class AnalysisGpuFrame {
public:
  AnalysisGpuFrame(const AnalysisGpuFrame&) = delete;
  AnalysisGpuFrame& operator=(const AnalysisGpuFrame&) = delete;

  /// @return The platform adapter required to read this image.
  AnalysisGpuInterop Interop() const noexcept;
  /// @return The image metadata, valid for the lifetime of this borrow.
  const AnalysisImageInfo& ImageInfo() const noexcept;

private:
  explicit AnalysisGpuFrame(const detail::AnalysisFrameUse* frame) : frame_(frame) {}

  const detail::AnalysisFrameUse* frame_;
  friend struct detail::AnalysisFrameUse;
  friend struct detail::AnalysisGpuAccess;
};

class AnalysisFrameView;

/// @brief Move-only owner of the selected read-only frame representations.
///
/// A lease can outlive the frame callback, subscription, and normal capture shutdown. Destroying
/// the lease releases its ownership. Any GPU submission using the image holds its own reference.
/// Each leased frame continues to count against the analysis delivery budget.
/// @see AnalysisFrameView::TryRetain()
class AnalysisFrameLease {
public:
  AnalysisFrameLease(AnalysisFrameLease&&) noexcept;
  AnalysisFrameLease& operator=(AnalysisFrameLease&&) noexcept;
  ~AnalysisFrameLease();

  /// @brief Creates a view that borrows the lease's representations.
  /// @return A view valid while this lease owns the frame. Call on a lease that has not been moved from.
  AnalysisFrameView View() const &;
  AnalysisFrameView View() const && = delete;

private:
  AnalysisFrameLease(std::shared_ptr<const detail::AnalysisFrameUse> frame, unsigned representations);

  std::shared_ptr<const detail::AnalysisFrameUse> frame_;
  unsigned representations_ = 0;
  friend class AnalysisFrameView;
};

/// @brief Borrows a frame for the duration of a callback or the lifetime of its lease.
///
/// Copying the view does not extend that lifetime. Use TryRetain() before returning from a callback
/// that needs to hand eligible representations to asynchronous work.
class AnalysisFrameView {
public:
  /// @return Frame identity and timing, valid for this borrow.
  const AnalysisFrameInfo& Info() const noexcept;
  /// @brief Maps a CPU representation read-only and invokes the visitor synchronously.
  /// @param visit Receives image metadata and plane views that are valid only during the call.
  /// @return Success after visiting the image, or an error if a CPU representation cannot be mapped.
  AnalysisResult<void> WithCpuPlanes(const AnalysisCpuVisitor& visit) const;
  /// @return The borrowed GPU image, or null if the frame has no GPU representation.
  const AnalysisGpuFrame* Gpu() const noexcept;
  /// @brief Retains all representations in this view without copying pixels.
  /// @return A lease, or Unavailable if any representation is scoped to the callback.
  AnalysisResult<AnalysisFrameLease> TryRetain() const;
  /// @brief Retains only the requested representation without copying pixels.
  /// @param access The CPU or GPU representation to retain.
  /// @return A lease, or Unavailable if the representation is absent or scoped to the callback.
  AnalysisResult<AnalysisFrameLease> TryRetain(AnalysisAccess access) const;

private:
  AnalysisFrameView(const detail::AnalysisFrameUse* frame, unsigned representations);
  AnalysisResult<AnalysisFrameLease> Retain(unsigned representations) const;

  const detail::AnalysisFrameUse* frame_;
  unsigned representations_;
  friend class AnalysisFrameLease;
  friend struct detail::AnalysisSubscriptionData;
};

/// @brief Receives a borrowed frame on the negotiated dispatch context.
///
/// Callbacks are serial within a subscription. Other subscriptions can run concurrently. An
/// exception escaping a callback fails that subscription.
using AnalysisFrameCallback = std::function<void(const AnalysisFrameView&)>;

/// @brief Reports the final result of accepted GPU work on the adapter's completion context.
///
/// Completion can run after a subscription closes. Keep destination resources valid until it runs
/// and check the frame generation before publishing results that must match the current session.
using AnalysisGpuCompletion = std::function<void(AnalysisResult<void>)>;

/// @brief Application-assigned nonzero ID of an advanced analysis output.
using AnalysisOutputId = std::uint32_t;

/// @brief Policy applied when the subscription cannot queue another frame.
enum class AnalysisBackpressure {
  /// Prefer newer frames by evicting the oldest pending frame when possible.
  KeepLatest,
  /// Preserve the existing queue and drop the incoming frame when it is full.
  DropIncoming,
};

/// @brief Per-subscription queue, resource, and delivery rate limits.
struct AnalysisDelivery {
  /// Policy used under queue or pool pressure.
  AnalysisBackpressure backpressure = AnalysisBackpressure::KeepLatest;
  /// Maximum frames waiting behind active deliveries. Zero disables that queue.
  /// Delivery on a producer graphics context or browser main thread uses zero pending slots.
  std::size_t pending_capacity = 1;
  /// Maximum delivered frames held by callbacks, leases, or submitted GPU work. Must be positive.
  /// Callbacks for one subscription remain serial regardless of this limit.
  std::size_t max_in_flight = 1;
  /// Upper limit in delivered frames per second. Supply a positive finite value or leave it empty.
  std::optional<double> max_fps;

  bool operator==(const AnalysisDelivery&) const = default;
};

/// @brief Subscribes to an output of an advanced analysis configuration.
struct AnalysisSubscriptionOptions {
  /// Nonzero application-assigned output ID to observe across configuration changes.
  AnalysisOutputId output;
  /// Requested queue limits, rate limit, and backpressure policy.
  AnalysisDelivery delivery;
  /// Callback that receives each admitted frame. Supply a callable target.
  AnalysisFrameCallback on_frame;
};

/// @brief Observed lifecycle of one analysis subscription.
enum class AnalysisSubscriptionState {
  /// Waiting for the first matching output configuration.
  Waiting,
  /// A matching output is active and can deliver frames.
  Running,
  /// Frame delivery is paused while the session is inactive or being reconfigured.
  Paused,
  /// The current configuration cannot provide the subscribed output. A later one can restore it.
  Unavailable,
  /// The callback or delivery failed. Cancel to close the subscription.
  Failed,
  /// New callbacks are blocked. An admitted callback can still be running.
  Cancelling,
  /// All admitted frame callbacks have returned.
  Closed,
};

/// @brief Current subscription state and an associated error when available.
struct AnalysisSubscriptionStatus {
  /// Observed subscription state.
  AnalysisSubscriptionState state = AnalysisSubscriptionState::Waiting;
  /// Diagnostic for a failed subscription or unavailable output.
  std::optional<AnalysisError> error;
};

/// @brief Cumulative delivery counters for one subscription.
struct AnalysisStats {
  /// Frames admitted to the callback, including callbacks still running.
  std::uint64_t delivered = 0;
  /// Capture stream gaps observed by the backend. Empty when the count is unavailable.
  std::optional<std::uint64_t> platform_dropped;
  /// Frames skipped by the configured delivery rate limit.
  std::uint64_t rate_limited = 0;
  /// Pending frames discarded in favor of newer ones.
  std::uint64_t pending_replaced = 0;
  /// Incoming frames rejected by DropIncoming when the pending queue was full.
  std::uint64_t queue_full = 0;
  /// Frames rejected because immediate delivery had no available slot.
  std::uint64_t in_flight_limit = 0;
  /// Frames rejected because the shared analysis budget was full.
  std::uint64_t pool_exhausted = 0;
  /// Frames rejected after the subscription changed or retired its active generation.
  std::uint64_t stale_generation = 0;
  /// GPU submissions rejected because the frame already had an outstanding submission.
  std::uint64_t gpu_busy = 0;
};

/// @brief Move-only owner of an analysis subscription.
///
/// Destruction cancels the subscription without waiting for callbacks. Status, statistics, and
/// cancellation can be used from an analysis callback.
class AnalysisSubscription {
public:
  AnalysisSubscription(AnalysisSubscription&&) noexcept;
  AnalysisSubscription& operator=(AnalysisSubscription&&) noexcept;
  ~AnalysisSubscription();

  /// @return A snapshot of subscription state and its current error, if any.
  AnalysisSubscriptionStatus Status() const;
  /// @return A snapshot of cumulative delivery counters.
  AnalysisStats Stats() const;
  /// @return The negotiated delivery limits, or an empty value while the output is inactive.
  std::optional<AnalysisDelivery> EffectiveDelivery() const;
  /// @brief Closes callback admission and discards pending frames.
  /// Repeated calls are safe. An already admitted frame callback can still finish.
  void Cancel();
  /// @brief Waits for admitted frame callbacks to finish after cancellation or session closure.
  ///
  /// Cancel() requests closure. Waiting only observes it. Cancelling the wait leaves closure in
  /// progress. Frame leases and submitted GPU work may outlive the wait. Avoid waiting synchronously
  /// inside a callback on the same subscription.
  Task<void> WaitClosedAsync() const;

private:
  explicit AnalysisSubscription(std::shared_ptr<detail::AnalysisSubscriptionData> state);

  std::shared_ptr<detail::AnalysisSubscriptionData> state_;
  friend class detail::AnalysisHub;
};

/// @brief Full-frame operations permitted by a request or reported for a negotiated representation.
struct AnalysisTransfers {
  /// Copies or repacks pixels in CPU memory.
  bool cpu_copy = false;
  /// Copies pixels between GPU resources.
  bool gpu_copy = false;
  /// Transfers pixels from CPU memory to a GPU resource.
  bool upload = false;
  /// Reads pixels from a GPU resource into CPU memory.
  bool readback = false;
  /// Changes pixel values or color encoding to produce the representation.
  bool conversion = false;

  bool operator==(const AnalysisTransfers&) const = default;
};

/// @brief Acceptable formats and resource constraints for one representation.
struct AnalysisRepresentationRequest {
  /// CPU planes or a GPU image.
  AnalysisAccess access;
  /// Nonempty list of acceptable pixel layouts in preference order.
  std::vector<AnalysisPixelFormat> formats;
  /// Acceptable GPU adapters in preference order. Use an empty list for CPU access and a nonempty list for GPU access.
  std::vector<AnalysisGpuInterop> gpu_interop;
  /// Weakest acceptable lifetime of the delivered representation.
  AnalysisRetention minimum_retention = AnalysisRetention::Scoped;
  /// Permitted transfers. The default only accepts direct access to an existing representation.
  AnalysisTransfers allowed_transfers;

  bool operator==(const AnalysisRepresentationRequest&) const = default;
};

/// @brief One logical output with one or two representations of the same captured sample.
struct AnalysisOutputRequest {
  /// Nonzero ID unique within the profile. Reuse the ID across profiles for the same purpose.
  AnalysisOutputId id;
  /// Preferred capture width in pixels. Leave both dimensions zero to use the default.
  std::uint32_t preferred_pixel_width = 0;
  /// Preferred capture height in pixels. Specify it together with preferred_pixel_width.
  std::uint32_t preferred_pixel_height = 0;
  /// Preferred capture rate in frames per second. Supply a positive finite value or leave it empty.
  std::optional<double> preferred_fps;
  /// Required representations. Supply at least one and at most one for each access type.
  std::vector<AnalysisRepresentationRequest> representations;

  bool operator==(const AnalysisOutputRequest&) const = default;
};

/// @brief Complete combination of analysis outputs acceptable to the application.
struct AnalysisProfile {
  /// Nonempty set of required outputs. A profile is eligible when all outputs can be supplied together.
  std::vector<AnalysisOutputRequest> outputs;

  bool operator==(const AnalysisProfile&) const = default;
};

/// @brief Configures explicit output IDs, same-sample representations, and ordered fallback profiles.
struct AdvancedAnalysisOptions {
  /// Nonempty list of complete profiles in preference order.
  std::vector<AnalysisProfile> preferred_profiles;

  bool operator==(const AdvancedAnalysisOptions&) const = default;
};

/// @brief Common or advanced configuration accepted by CameraOptions::analysis.
using AnalysisConfig = std::variant<AnalysisOptions, AdvancedAnalysisOptions>;

/// @brief Negotiated description of one representation and its actual transfer costs.
struct AnalysisRepresentation {
  /// CPU planes or a GPU image.
  AnalysisAccess access;
  /// Pixel layout delivered in this representation.
  AnalysisPixelFormat format;
  /// Required platform adapter. Empty for CPU representations.
  std::optional<AnalysisGpuInterop> gpu_interop;
  /// Supported lifetime of the delivered representation.
  AnalysisRetention retention;
  /// Full-frame operations used to provide the representation.
  AnalysisTransfers transfers;

  bool operator==(const AnalysisRepresentation&) const = default;
};

/// @brief Negotiated stream and representations for one logical analysis output.
struct AnalysisOutputFormat {
  /// Subscribed output ID. Empty for the common output.
  std::optional<AnalysisOutputId> id;
  /// Active generation for this output.
  std::uint64_t generation;
  /// Capture stream that produces the output.
  std::uint64_t stream_id;
  /// Negotiated capture stream format before analysis conversion.
  CaptureFormat source_format;
  /// Execution context of frame callbacks.
  AnalysisDispatch dispatch;
  /// Available representations of each delivered sample.
  std::vector<AnalysisRepresentation> representations;

  bool operator==(const AnalysisOutputFormat&) const = default;
};

/// @brief Snapshot of currently negotiated analysis outputs.
struct AnalysisOutputStatus {
  /// Zero-based index into preferred_profiles for an active advanced configuration.
  /// Empty for the common configuration or while no profile is active.
  std::optional<std::size_t> profile_index;
  /// Committed outputs. Empty while there is no active analysis configuration.
  std::vector<AnalysisOutputFormat> outputs;
};

} // namespace huxerui::camera
