#pragma once

#include <cstdint>
#include <memory>

namespace huxerui::camera::detail {

struct AnalysisDmaBuf {
  std::shared_ptr<void> buffer;
  int fd;
  std::uint32_t fourcc;
  std::uint32_t stride;
  bool nv12;
};

} // namespace huxerui::camera::detail
