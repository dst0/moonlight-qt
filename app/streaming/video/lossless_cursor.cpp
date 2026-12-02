#include "lossless_cursor.h"

#include <algorithm>
#include <cmath>

namespace sds::lossless {

  bool cursor_image_renderable(const cursor_packet_t &cursor) {
    if ((cursor.flags & CURSOR_FLAG_VISIBLE) == 0u) {
      return false;
    }
    if (cursor.width == 0 || cursor.width > MAX_CURSOR_DIM ||
        cursor.height == 0 || cursor.height > MAX_CURSOR_DIM) {
      return false;
    }
    if (cursor.hot_x >= cursor.width || cursor.hot_y >= cursor.height) {
      return false;
    }
    return cursor.bgra.size() ==
           static_cast<std::size_t>(cursor.width) * static_cast<std::size_t>(cursor.height) * 4u;
  }

  bool compute_cursor_geometry(
    const cursor_packet_t &cursor,
    int stream_w,
    int stream_h,
    int video_w,
    int video_h,
    cursor_geometry_t &out
  ) {
    out = cursor_geometry_t {};
    if (!cursor_image_renderable(cursor)) {
      return false;
    }
    const double sw = static_cast<double>(std::max(1, stream_w));
    const double sh = static_cast<double>(std::max(1, stream_h));
    const double scale_x = static_cast<double>(std::max(1, video_w)) / sw;
    const double scale_y = static_cast<double>(std::max(1, video_h)) / sh;

    const auto scaled = [](double v, int lo, int hi) {
      // Clamp in floating point first so no huge scale can overflow the conversion.
      const double c = std::clamp(std::round(v), static_cast<double>(lo), static_cast<double>(hi));
      return static_cast<int>(c);
    };
    out.width = scaled(cursor.width * scale_x, 1, MAX_CURSOR_DIM);
    out.height = scaled(cursor.height * scale_y, 1, MAX_CURSOR_DIM);
    out.hot_x = scaled(cursor.hot_x * scale_x, 0, out.width - 1);
    out.hot_y = scaled(cursor.hot_y * scale_y, 0, out.height - 1);
    return true;
  }

  cursor_rate_gate_t::cursor_rate_gate_t(int min_interval_ms):
      min_interval_ms_(std::max(0, min_interval_ms)) {
  }

  int cursor_rate_gate_t::admit(std::int64_t now_ms) {
    if (has_last_ && now_ms >= last_ms_) {
      const std::int64_t elapsed = now_ms - last_ms_;
      if (elapsed < min_interval_ms_) {
        return static_cast<int>(min_interval_ms_ - elapsed);
      }
    }
    // A clock that went backwards restarts the interval instead of blocking updates.
    has_last_ = true;
    last_ms_ = now_ms;
    return 0;
  }

  void cursor_rate_gate_t::reset() {
    has_last_ = false;
    last_ms_ = 0;
  }

}  // namespace sds::lossless
