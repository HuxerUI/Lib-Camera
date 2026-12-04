#include "scan.h"

#include <algorithm>
#include <limits>
#include <utility>

#include <huxerui/qrcode/codec.h>

using namespace huxerui;

namespace camera_preview {
namespace {

std::optional<qrcode::DecodeResult> DecodeLuma(const camera::AnalysisImageInfo& image,
                                              const camera::AnalysisPlaneView& plane) {
  const auto [x, y, width, height] = image.visible;
  constexpr auto max_dimension = std::numeric_limits<std::uint16_t>::max();
  constexpr auto max_stride = std::numeric_limits<int>::max();
  if (!width || !height || x > max_dimension || y > max_dimension || width > max_dimension || height > max_dimension ||
      static_cast<std::uint64_t>(width) * height > 64 * 1024 * 1024 ||
      x > plane.sample_width || width > plane.sample_width - x ||
      y > plane.sample_height || height > plane.sample_height - y ||
      !plane.pixel_stride || plane.pixel_stride > max_stride || !plane.row_stride ||
      plane.row_stride < -max_stride || plane.row_stride > max_stride ||
      plane.first_row_offset > max_stride) return {};

  const auto row_offset = [&](std::uint32_t row) {
    return static_cast<std::int64_t>(plane.first_row_offset) + static_cast<std::int64_t>(y + row) * plane.row_stride +
        static_cast<std::int64_t>(x) * static_cast<std::int64_t>(plane.pixel_stride);
  };
  const auto first = row_offset(0);
  const auto last = row_offset(height - 1);
  const auto last_column = static_cast<std::int64_t>(width - 1) * static_cast<std::int64_t>(plane.pixel_stride);
  const auto end = std::max(first, last) + last_column + 1;
  if (std::min(first, last) < 0 || static_cast<std::uint64_t>(end) > plane.bytes.size()) return {};

  const std::span pixels(reinterpret_cast<const std::uint8_t*>(plane.bytes.data()), plane.bytes.size());
  if (plane.pixel_stride == 1 && plane.row_stride >= static_cast<std::ptrdiff_t>(width) &&
      static_cast<std::int64_t>(plane.row_stride) * height <= max_stride) {
    return qrcode::Decode({pixels.subspan(static_cast<std::size_t>(first), static_cast<std::size_t>(end - first)),
        static_cast<int>(width), static_cast<int>(height), qrcode::PixelFormat::Gray8, static_cast<int>(plane.row_stride)});
  }

  // The decoder can borrow padded Gray8 rows. Packed or inverted rows need a contiguous view.
  qrcode::GrayImage gray{static_cast<int>(width), static_cast<int>(height),
                         std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height)};
  for (std::uint32_t row = 0; row < height; ++row) {
    const auto* samples = pixels.data() + static_cast<std::size_t>(row_offset(row));
    auto* target = gray.pixels.data() + static_cast<std::size_t>(row) * width;
    for (std::uint32_t column = 0; column < width; ++column) target[column] = samples[column * plane.pixel_stride];
  }
  return qrcode::Decode(gray.View());
}

std::string ScanValue(qrcode::DecodeResult& decoded) {
  if (!decoded.text.empty() && decoded.text.find('\0') == std::string::npos) return std::move(decoded.text);

  constexpr std::string_view digits = "0123456789ABCDEF";
  std::string hex;
  hex.reserve(decoded.bytes.size() * 2);
  for (const auto byte : decoded.bytes) {
    hex.push_back(digits[byte >> 4]);
    hex.push_back(digits[byte & 15]);
  }
  return hex;
}

} // namespace

camera::AdvancedAnalysisOptions ScanOptions() {
  using namespace camera;
  const auto profile = [](AnalysisTransfers transfers) {
    return AnalysisProfile{.outputs = {{.id = scan_output, .representations = {{
        .access = AnalysisAccess::Cpu, .formats = {AnalysisPixelFormat::Luma8}, .allowed_transfers = transfers,
    }}}}};
  };
  return {.preferred_profiles = {
      profile({}),
      profile({.cpu_copy = true}),
      profile({.cpu_copy = true, .conversion = true}),
      profile({.cpu_copy = true, .readback = true, .conversion = true}),
  }};
}

std::optional<ScanResult> DecodeScanFrame(const camera::AnalysisFrameView& frame) {
  std::optional<ScanResult> scan;
  const auto mapped = frame.WithCpuPlanes([&](const auto& image, auto planes) {
    if (image.format != camera::AnalysisPixelFormat::Luma8 || planes.empty()) return;
    auto decoded = DecodeLuma(image, planes.front());
    if (!decoded) return;
    auto value = ScanValue(*decoded);
    if (!value.empty()) scan = ScanResult{std::string(qrcode::FormatName(decoded->format)), std::move(value)};
  });
  if (!mapped.Succeeded()) return {};
  return scan;
}

} // namespace camera_preview
