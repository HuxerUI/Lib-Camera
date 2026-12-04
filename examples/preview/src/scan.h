#pragma once

#include <optional>
#include <string>

#include <huxerui/camera_analysis.h>

namespace camera_preview {

inline constexpr huxerui::camera::AnalysisOutputId scan_output = 1;

struct ScanResult {
  std::string format;
  std::string value;

  bool operator==(const ScanResult&) const = default;
};

huxerui::camera::AdvancedAnalysisOptions ScanOptions();
std::optional<ScanResult> DecodeScanFrame(const huxerui::camera::AnalysisFrameView& frame);

} // namespace camera_preview
