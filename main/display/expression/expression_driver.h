#pragma once
// ExpressionDriver: the glue between the ExpressionModel and the EyesRenderer.
//
// It owns one model and one lv_timer, drives one renderer (owned by the caller), and listens to the
// events of an lv_display_t to measure what drawing the face costs. It knows nothing about the
// board, the application or the audio: the clock and the device state arrive through `Ports`, so
// the same code runs on the device and in the host tests with real LVGL.
//
// Context contract: every method must be called with the display lock held (the LVGL task, or a
// holder of the display lock). The timer callback and the LVGL events already run in the LVGL
// task, inside lv_timer_handler(). Nothing here waits, sleeps or allocates after Init().
#include <lvgl.h>

#include <cstddef>
#include <cstdint>

#include "display/expression/expression_model.h"
#include "display/expression/face_renderer.h"

namespace expr {

// Log-scale histogram of durations in microseconds, fixed size, no allocation.
struct Histogram {
    static constexpr int kBuckets = 12;  // < 100 us, < 200, ... < 102.4 ms, and above
    uint32_t count = 0;
    uint32_t max = 0;
    uint64_t sum = 0;
    uint32_t bucket[kBuckets] = {};

    void Add(uint32_t us);
    // Upper bound of the bucket that holds the given percentile (the maximum for the last one).
    uint32_t Percentile(uint32_t pct) const;
    uint32_t Mean() const { return count ? static_cast<uint32_t>(sum / count) : 0; }
};

// What drawing the face costs, kept apart on purpose:
//   timer_cb_us   our own timer callback: model step + LVGL property updates (CPU).
//   render_us     CPU time LVGL spent rendering, per refresh that drew something: the span
//                 RENDER_START..RENDER_READY minus the flush callbacks and flush waits inside it.
//   refresh_us    a whole refresh (render + flush callbacks + waiting for the previous flush).
//   flush_cb_us   how long the flush callback ran. This is NOT the DMA time: the callback returns
//                 once the transfer is queued (it can block if the queue is full).
//   flush_wait_us time the renderer was blocked waiting for the previous flush to complete. It is
//                 the visible cost of the transfer, not its latency.
//   lock_hold_us  the display lock held by callers outside the LVGL task (filled by the board).
struct Metrics {
    Histogram timer_cb_us, render_us, refresh_us, flush_cb_us, flush_wait_us, lock_hold_us;
    uint32_t refreshes = 0;        // refresh cycles, including ones with nothing to draw
    uint32_t refreshes_drawn = 0;  // refresh cycles that flushed at least one area
    uint32_t flushes = 0;
    uint64_t flush_pixels = 0;  // pixels sent to the panel (flush areas)
    uint32_t inv_events = 0;    // invalidations (before LVGL merges them)
    uint64_t inv_pixels = 0;
    uint32_t timer_runs = 0;
    uint32_t timer_changes = 0;  // timer runs that changed the picture
};

struct Ports {
    uint64_t (*now_us)(void* ctx) = nullptr;
    DeviceState (*device_state)(void* ctx) = nullptr;
    void (*log)(void* ctx, const char* line) = nullptr;  // optional, for the periodic report
    void (*on_timer)(void* ctx) = nullptr;  // optional, called first in every timer run
    void* ctx = nullptr;
};

struct DriverConfig {
    Config model;
    uint32_t seed = 1;
    uint32_t poll_ms = 1000;  // longest time between timer runs while nothing moves
    uint32_t report_ms = 0;   // 0: no periodic report
    bool governor = true;
    uint32_t governor_limit_us = 25000;
    uint32_t governor_recover_after_ms = 5000;  // then it tries full motion again
};

class ExpressionDriver {
public:
    // Creates the nine objects and the timer, once. `z_index` is the position of the eyes among
    // the children of `parent` (they must be behind the status and subtitle bars).
    bool Init(lv_display_t* display, lv_obj_t* parent, int32_t z_index, FaceRenderer* renderer,
              const EyeColors& colors, const Ports& ports,
              const DriverConfig& config = DriverConfig());
    void Deinit();  // host tests only
    bool ready() const { return timer_ != nullptr; }

    // Events from the display. They only update the model and ask for a prompt timer run; the
    // picture changes in the timer callback.
    bool OnEmotion(const char* name);  // true if the model knows the name
    void OnTranscript(Role role, bool nonempty);
    void OnNotification(uint32_t duration_ms);
    void SetColors(const EyeColors& colors);
    void Wake();

    ExpressionModel& model() { return model_; }
    FaceRenderer& renderer() { return *renderer_; }
    const Metrics& metrics() const { return metrics_; }
    Metrics& mutable_metrics() { return metrics_; }
    bool degraded() const { return degraded_; }
    uint32_t NowMs() const;
    uint64_t NowUs() const { return ports_.now_us ? ports_.now_us(ports_.ctx) : 0; }

    // One line with the window since the last call (percentiles in microseconds), then resets
    // the window. Returns the number of characters written.
    size_t FormatReport(char* out, size_t size);

private:
    static void TimerCb(lv_timer_t* timer);
    static void ReportCb(lv_timer_t* timer);
    static void EventCb(lv_event_t* e);
    void Run();
    void OnRefreshDone(uint32_t refresh_us);

    ExpressionModel model_;
    FaceRenderer* renderer_ = nullptr;
    Ports ports_;
    DriverConfig cfg_;
    lv_display_t* display_ = nullptr;
    lv_timer_t* timer_ = nullptr;
    lv_timer_t* report_timer_ = nullptr;
    Metrics metrics_;

    // Per refresh bookkeeping.
    uint64_t refr_t0_ = 0, render_t0_ = 0, flush_t0_ = 0, wait_t0_ = 0;
    uint32_t flush_cb_acc_ = 0, flush_wait_acc_ = 0;  // inside the current refresh
    uint32_t render_us_now_ = 0;
    uint32_t flushed_in_refresh_ = 0;

    // Governor: p90 of the last 20 refreshes that drew something; see Run() for the way back.
    uint32_t ring_[20] = {};
    uint8_t ring_n_ = 0;
    bool degraded_ = false;
    uint32_t degraded_at_ms_ = 0;
    uint32_t degrade_events_ = 0, recover_events_ = 0;
    uint32_t rast_reported_ = 0;  // pixels_rastered at the last report
};

}  // namespace expr
