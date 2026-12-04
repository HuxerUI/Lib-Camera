#pragma once

#include <mutex>

#include <huxerui/camera_analysis.h>

namespace huxerui::camera::detail {

struct AnalysisCandidate {
  std::optional<AnalysisInput> input;
  AnalysisRepresentation representation;
  bool queueable = false;
  bool operator==(const AnalysisCandidate&) const = default;
};

struct AnalysisSource {
  std::uint64_t id;
  CaptureFormat format;
  AnalysisDispatch dispatch;
  std::vector<AnalysisCandidate> candidates;
  bool operator==(const AnalysisSource&) const = default;
};

struct AnalysisGpuData {
  AnalysisImageInfo image;
  AnalysisGpuInterop interop;
  std::shared_ptr<const void> resource;
};

/// A platform sample or an independent copy. The CPU mapper owns the mapping's scope.
struct AnalysisFrameData {
  // Destroy the mapper and GPU resource before releasing the scoped loan count.
  std::shared_ptr<void> scoped;
  std::shared_ptr<void> reservation;
  AnalysisFrameInfo info;
  std::function<AnalysisResult<void>(const AnalysisCpuVisitor&)> map_cpu;
  std::optional<AnalysisGpuData> gpu;
  unsigned retainable = 0;
};

struct AnalysisGpuAccess {
  static const AnalysisGpuData& Get(const AnalysisGpuFrame& frame);
  static std::shared_ptr<const void> HoldForSubmission(const AnalysisGpuFrame& frame);
};

constexpr unsigned AnalysisAccessBit(AnalysisAccess access) {
  return access == AnalysisAccess::Cpu ? 1u : 2u;
}

AnalysisImageInfo AnalysisImage(AnalysisPixelFormat format, std::uint32_t width, std::uint32_t height,
                               PreviewRotation rotation = PreviewRotation::R0, bool mirrored = false);
void SetAnalysisBytes(AnalysisFrameData& frame, AnalysisImageInfo image,
                      std::shared_ptr<std::vector<std::byte>> bytes, std::size_t pixel_stride);
void SetAnalysisColorLuma(AnalysisFrameData& frame, AnalysisImageInfo image, const std::byte* first_row,
                          std::ptrdiff_t stride, bool red_first);

/// Owns subscriber routing and resource limits across capture generations.
class AnalysisHub final {
public:
  using Factory = std::function<void(AnalysisFrameData&, std::span<const AnalysisCandidate>)>;

  explicit AnalysisHub(std::function<void()> changed);
  ~AnalysisHub();

  AnalysisResult<AnalysisSubscription> Subscribe(std::optional<AnalysisOutputId> output,
                                                 AnalysisDelivery delivery, AnalysisFrameCallback callback);
  AnalysisStatus Status() const;
  AnalysisOutputStatus Outputs() const;
  void SetState(AnalysisState state, std::optional<AnalysisError> error = {});
  void SetReconfigurationPending(bool pending);
  void Begin(std::uint64_t run, const std::optional<AnalysisConfig>& config);
  bool Reconfigure(const AnalysisConfig& config);
  void Close();
  /// Waits for device-dependent borrows after the backend has closed frame admission.
  void DrainScopedFrames(std::uint64_t run);

  /// Tests one candidate against the configured fallbacks. Negotiation checks complete output combinations.
  bool AcceptsCandidate(std::uint64_t run, const AnalysisCandidate& candidate) const;
  std::optional<std::uint64_t> PreferredSource(std::uint64_t run, std::span<const AnalysisSource> alternatives) const;
  void Configure(std::uint64_t run, std::vector<AnalysisSource> sources);
  void Offer(std::uint64_t run, std::uint64_t source, std::optional<std::chrono::nanoseconds> capture_time,
             const Factory& make, std::optional<std::uint32_t> platform_sequence = {}) noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace huxerui::camera::detail
