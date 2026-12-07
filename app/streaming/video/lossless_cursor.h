#pragma once

#include "lossless_codec.h"

#include <cstdint>

// secure-desktop-stream: client-side policy for host-supplied SDCU cursor images.
//
// Cursor shapes, hotspots and update timing all come from the host, so the client checks them
// again where they are turned into an OS cursor instead of trusting the wire parser alone:
// the image must be a complete BGRA32 bitmap of at most MAX_CURSOR_DIM x MAX_CURSOR_DIM with
// the hotspot inside it; the drawn cursor is at most kMaxDrawnCursorDim points on each side;
// it is only shown while it lies entirely inside the stream window (the system arrow is used
// otherwise, so a host image never covers other windows or the menu bar); and OS cursors are
// (re)created at most kMaxCursorAppliesPerSecond times per second.
namespace sds::lossless {

  inline constexpr int kMinCursorApplyIntervalMs = 16;
  inline constexpr int kMaxCursorAppliesPerSecond = 1000 / kMinCursorApplyIntervalMs;
  inline constexpr int kMaxDrawnCursorDim = 128;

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
  // stream_w x stream_h shown as a video_w x video_h rectangle. The aspect ratio is kept, both
  // sides end up in 1..kMaxDrawnCursorDim and the hotspot inside the result, whatever the
  // inputs. Returns false for a cursor that is not renderable.
  bool compute_cursor_geometry(
    const cursor_packet_t &cursor,
    int stream_w,
    int stream_h,
    int video_w,
    int video_h,
    cursor_geometry_t &out
  );

  // True when a cursor of `geo` with its hotspot at (pointer_x, pointer_y) lies entirely inside
  // a window_w x window_h client area.
  bool cursor_fits_in_window(
    const cursor_geometry_t &geo,
    int pointer_x,
    int pointer_y,
    int window_w,
    int window_h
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

  // The OS side of the client cursor (SDL in the app, a recorder in tests).
  class cursor_sink_t {
  public:
    virtual ~cursor_sink_t() = default;
    // Builds the OS cursor for a renderable image scaled to `geo` (not shown yet).
    virtual bool build_host_cursor(const cursor_packet_t &image, const cursor_geometry_t &geo) = 0;
    // Shows the cursor built last.
    virtual void show_host_cursor() = 0;
    // Shows an invisible cursor (the host hid its pointer or sent an unusable image).
    virtual void show_hidden_cursor() = 0;
    // Shows the system arrow; the built host cursor is kept for show_host_cursor().
    virtual void show_default_cursor() = 0;
    // Back to the system arrow; frees every cursor built so far.
    virtual void release_cursors() = 0;
    virtual void set_client_cursor_active(bool active) = 0;
    // Calls cursor_controller_t::apply() again in about delay_ms.
    virtual void schedule_apply(int delay_ms) = 0;
  };

  struct cursor_view_t {
    int stream_w = 0;  // negotiated stream size
    int stream_h = 0;
    int video_w = 0;   // size of the video rectangle inside the window
    int video_h = 0;
    int window_w = 0;  // window client area, in the units of the pointer position
    int window_h = 0;
  };

  enum class cursor_mode_e {
    none,      // system cursor, client cursor inactive (no host cursor or disconnected)
    host,      // the host image
    fallback,  // system arrow: the host image would leave the window at this position
    hidden,    // invisible cursor
  };

  // State machine behind LosslessVideoDecoder::applyCursorOnMainThread().
  class cursor_controller_t {
  public:
    explicit cursor_controller_t(int min_interval_ms = kMinCursorApplyIntervalMs);

    // Stores a host update (the newest wins). An update without a shape that keeps the
    // current serial keeps the current image.
    void on_update(cursor_packet_t &&update, bool connected);

    // Re-evaluates the cursor on the next apply() (e.g. the window size changed).
    void request_reapply();

    // Turns the stored state into an OS cursor, at most once per min interval; a throttled
    // update is re-scheduled through sink.schedule_apply(). pointer_known is false when the
    // pointer is not over the stream window.
    void apply(
      std::int64_t now_ms,
      const cursor_view_t &view,
      bool pointer_known,
      int pointer_x,
      int pointer_y,
      cursor_sink_t &sink
    );

    // Pointer moved inside the window: switches between the host image and the system arrow
    // depending on whether the image fits at the new position. Never builds a cursor.
    void on_pointer_moved(int pointer_x, int pointer_y, int window_w, int window_h, cursor_sink_t &sink);

    cursor_mode_e mode() const { return mode_; }
    const cursor_geometry_t &geometry() const { return geo_; }
    bool connected() const { return has_update_ && connected_; }

  private:
    cursor_rate_gate_t gate_;
    bool has_update_ = false;
    bool connected_ = false;
    bool dirty_ = false;
    bool deferred_ = false;
    std::int64_t deferred_until_ms_ = 0;
    cursor_packet_t last_ {};
    cursor_geometry_t geo_ {};
    cursor_mode_e mode_ = cursor_mode_e::none;
  };

}  // namespace sds::lossless
