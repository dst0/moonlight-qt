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
    double scale_x = static_cast<double>(std::max(1, video_w)) / sw;
    double scale_y = static_cast<double>(std::max(1, video_h)) / sh;

    // Shrink both axes by the same factor until the drawn cursor fits kMaxDrawnCursorDim.
    const double drawn_w = cursor.width * scale_x;
    const double drawn_h = cursor.height * scale_y;
    const double cap = static_cast<double>(kMaxDrawnCursorDim);
    const double shrink = std::min({1.0, cap / drawn_w, cap / drawn_h});
    scale_x *= shrink;
    scale_y *= shrink;

    const auto scaled = [](double v, int lo, int hi) {
      // Clamp in floating point first so no extreme scale can overflow the conversion.
      const double c = std::clamp(std::round(v), static_cast<double>(lo), static_cast<double>(hi));
      return static_cast<int>(c);
    };
    out.width = scaled(cursor.width * scale_x, 1, kMaxDrawnCursorDim);
    out.height = scaled(cursor.height * scale_y, 1, kMaxDrawnCursorDim);
    out.hot_x = scaled(cursor.hot_x * scale_x, 0, out.width - 1);
    out.hot_y = scaled(cursor.hot_y * scale_y, 0, out.height - 1);
    return true;
  }

  bool cursor_fits_in_window(
    const cursor_geometry_t &geo,
    int pointer_x,
    int pointer_y,
    int window_w,
    int window_h
  ) {
    if (geo.width <= 0 || geo.height <= 0 || window_w <= 0 || window_h <= 0) {
      return false;
    }
    const std::int64_t left = static_cast<std::int64_t>(pointer_x) - geo.hot_x;
    const std::int64_t top = static_cast<std::int64_t>(pointer_y) - geo.hot_y;
    return left >= 0 && top >= 0 &&
           left + geo.width <= window_w &&
           top + geo.height <= window_h;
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

  cursor_controller_t::cursor_controller_t(int min_interval_ms):
      gate_(min_interval_ms) {
  }

  void cursor_controller_t::on_update(cursor_packet_t &&update, bool connected) {
    if (connected &&
        (update.flags & CURSOR_FLAG_SHAPE) == 0u &&
        (update.flags & CURSOR_FLAG_VISIBLE) != 0u &&
        has_update_ &&
        update.serial == last_.serial &&
        !last_.bgra.empty()) {
      update.width = last_.width;
      update.height = last_.height;
      update.hot_x = last_.hot_x;
      update.hot_y = last_.hot_y;
      update.bgra = std::move(last_.bgra);
    }
    last_ = std::move(update);
    connected_ = connected;
    has_update_ = true;
    dirty_ = true;
  }

  void cursor_controller_t::request_reapply() {
    if (has_update_) {
      dirty_ = true;
    }
  }

  void cursor_controller_t::apply(
    std::int64_t now_ms,
    const cursor_view_t &view,
    bool pointer_known,
    int pointer_x,
    int pointer_y,
    cursor_sink_t &sink
  ) {
    if (!dirty_ || !has_update_) {
      return;
    }

    if (!connected_) {
      dirty_ = false;
      deferred_ = false;
      gate_.reset();
      geo_ = cursor_geometry_t {};
      mode_ = cursor_mode_e::none;
      sink.set_client_cursor_active(false);
      sink.release_cursors();
      return;
    }

    const int wait_ms = gate_.admit(now_ms);
    if (wait_ms > 0) {
      // One timer per deferral; re-armed if the previous one already fired without the
      // update being applied.
      if (!deferred_ || now_ms >= deferred_until_ms_) {
        deferred_ = true;
        deferred_until_ms_ = now_ms + wait_ms;
        sink.schedule_apply(wait_ms + 1);
      }
      return;
    }
    deferred_ = false;
    dirty_ = false;

    cursor_geometry_t geo {};
    if (!compute_cursor_geometry(last_, view.stream_w, view.stream_h, view.video_w, view.video_h, geo)) {
      // Hidden by the host or not a usable image: show nothing rather than a guess
      geo_ = cursor_geometry_t {};
      mode_ = cursor_mode_e::hidden;
      sink.show_hidden_cursor();
      sink.set_client_cursor_active(true);
      return;
    }
    if (!sink.build_host_cursor(last_, geo)) {
      geo_ = cursor_geometry_t {};
      mode_ = cursor_mode_e::fallback;
      sink.show_default_cursor();
      sink.set_client_cursor_active(true);
      return;
    }
    geo_ = geo;
    if (pointer_known && !cursor_fits_in_window(geo_, pointer_x, pointer_y, view.window_w, view.window_h)) {
      mode_ = cursor_mode_e::fallback;
      sink.show_default_cursor();
    } else {
      mode_ = cursor_mode_e::host;
      sink.show_host_cursor();
    }
    sink.set_client_cursor_active(true);
  }

  void cursor_controller_t::on_pointer_moved(int pointer_x, int pointer_y, int window_w, int window_h, cursor_sink_t &sink) {
    if (mode_ != cursor_mode_e::host && !(mode_ == cursor_mode_e::fallback && geo_.width > 0)) {
      return;
    }
    const bool fits = cursor_fits_in_window(geo_, pointer_x, pointer_y, window_w, window_h);
    if (mode_ == cursor_mode_e::host && !fits) {
      mode_ = cursor_mode_e::fallback;
      sink.show_default_cursor();
    } else if (mode_ == cursor_mode_e::fallback && fits) {
      mode_ = cursor_mode_e::host;
      sink.show_host_cursor();
    }
  }

}  // namespace sds::lossless
