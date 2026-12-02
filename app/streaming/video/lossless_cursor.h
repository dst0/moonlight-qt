#pragma once

#include "lossless_codec.h"

#include <cstdint>

// secure-desktop-stream: client-side policy for host-supplied SDCU cursor images.
//
// Cursor shapes, hotspots and update timing all come from the host, so the client checks them
// again where they are turned into an OS cursor instead of trusting the wire parser alone:
// the image must be a complete BGRA32 bitmap of at most MAX_CURSOR_DIM x MAX_CURSOR_DIM with
// the hotspot inside it, the scaled result is clamped to MAX_CURSOR_DIM, and OS cursors are
// (re)created at most kMaxCursorAppliesPerSecond times per second.
namespace sds::lossless {

  inline constexpr int kMinCursorApplyIntervalMs = 16;
  inline constexpr int kMaxCursorAppliesPerSecond = 1000 / kMinCursorApplyIntervalMs;

  // True when `cursor` is a visible, complete BGRA32 image the client may render: both
  // dimensions in 1..MAX_CURSOR_DIM, exactly width*height*4 bytes and the hotspot inside it.
  bool cursor_image_renderable(const cursor_packet_t &cursor);

  struct cursor_geometry_t {
    int width = 0;
    int height = 0;
    int hot_x = 0;
    int hot_y = 0;
  };

  // Size and hotspot of the OS cursor for a renderable `cursor` drawn on a stream of
  // stream_w x stream_h shown as a video_w x video_h rectangle. Every output is clamped to
  // 1..MAX_CURSOR_DIM (hotspot: inside the result), whatever the inputs. Returns false for a
  // cursor that is not renderable.
  bool compute_cursor_geometry(
    const cursor_packet_t &cursor,
    int stream_w,
    int stream_h,
    int video_w,
    int video_h,
    cursor_geometry_t &out
  );

  // Limits how often host cursor updates are turned into OS cursors (latest update wins; a
  // throttled update is applied later, never dropped).
  class cursor_rate_gate_t {
  public:
    explicit cursor_rate_gate_t(int min_interval_ms = kMinCursorApplyIntervalMs);

    // 0 when an update may be applied at now_ms (and records it as applied); otherwise the
    // number of milliseconds until the next update may be applied.
    int admit(std::int64_t now_ms);

    void reset();

  private:
    int min_interval_ms_;
    bool has_last_ = false;
    std::int64_t last_ms_ = 0;
  };

}  // namespace sds::lossless
