#include "display/expression/expression_driver.h"

#include <cstdio>

namespace expr {

namespace {
constexpr uint32_t kBucketLimit[Histogram::kBuckets - 1] = {100,  200,   400,   800,   1600,  3200,
                                                            6400, 12800, 25600, 51200, 102400};
constexpr uint32_t kGovernorSamples = 20;
constexpr uint16_t kDegradedFrameMs = 100;
}  // namespace

void Histogram::Add(uint32_t us) {
    ++count;
    sum += us;
    if (us > max)
        max = us;
    int i = 0;
    while (i < kBuckets - 1 && us >= kBucketLimit[i])
        ++i;
    ++bucket[i];
}

uint32_t Histogram::Percentile(uint32_t pct) const {
    if (count == 0)
        return 0;
    const uint32_t target = static_cast<uint32_t>((static_cast<uint64_t>(count) * pct + 99) / 100);
    uint32_t seen = 0;
    for (int i = 0; i < kBuckets; ++i) {
        seen += bucket[i];
        if (seen >= target)
            return i < kBuckets - 1 ? (kBucketLimit[i] < max ? kBucketLimit[i] : max) : max;
    }
    return max;
}

uint32_t ExpressionDriver::NowMs() const { return static_cast<uint32_t>(NowUs() / 1000); }

bool ExpressionDriver::Init(lv_display_t* display, lv_obj_t* parent, int32_t z_index,
                            FaceRenderer* renderer, const EyeColors& colors, const Ports& ports,
                            const DriverConfig& config) {
    if (timer_ != nullptr || display == nullptr || parent == nullptr || renderer == nullptr ||
        ports.now_us == nullptr || ports.device_state == nullptr)
        return false;
    ports_ = ports;
    cfg_ = config;
    model_ = ExpressionModel(cfg_.model, cfg_.seed);
    renderer_ = renderer;
    if (!renderer_->Create(parent, z_index, colors))
        return false;
    display_ = display;
    timer_ = lv_timer_create(TimerCb, 1, this);  // runs at once, then sets its own period
    if (timer_ == nullptr) {
        return false;
    }
    if (cfg_.report_ms != 0 && ports_.log != nullptr)
        report_timer_ = lv_timer_create(ReportCb, cfg_.report_ms, this);
    lv_display_add_event_cb(display_, EventCb, LV_EVENT_ALL, this);
    return true;
}

void ExpressionDriver::Deinit() {
    if (display_ != nullptr)
        lv_display_remove_event_cb_with_user_data(display_, EventCb, this);
    if (timer_ != nullptr)
        lv_timer_delete(timer_);
    if (report_timer_ != nullptr)
        lv_timer_delete(report_timer_);
    timer_ = report_timer_ = nullptr;
}

bool ExpressionDriver::OnEmotion(const char* name) {
    const bool known = ExpressionModel::KnowsEmotion(name);
    model_.OnEmotion(name, NowMs());
    Wake();
    return known;
}

void ExpressionDriver::OnTranscript(Role role, bool nonempty) {
    model_.OnTranscript(role, nonempty, NowMs());
    Wake();
}

void ExpressionDriver::OnNotification(uint32_t duration_ms) {
    model_.OnNotification(duration_ms, NowMs());
    Wake();
}

void ExpressionDriver::SetColors(const EyeColors& colors) {
    if (renderer_ != nullptr)
        renderer_->SetColors(colors);
}

void ExpressionDriver::Wake() {
    if (timer_ != nullptr)
        lv_timer_ready(timer_);
}

void ExpressionDriver::TimerCb(lv_timer_t* timer) {
    static_cast<ExpressionDriver*>(lv_timer_get_user_data(timer))->Run();
}

void ExpressionDriver::Run() {
    if (ports_.on_timer != nullptr)
        ports_.on_timer(ports_.ctx);
    const uint64_t t0 = NowUs();
    const uint32_t now = static_cast<uint32_t>(t0 / 1000);
    // A degraded face (slower, no continuous motion) may draw nothing for a long time, so there
    // would be no refresh to judge it by: after the pause it simply tries full motion again, and
    // the governor degrades it again within 20 refreshes if drawing is still too slow.
    if (degraded_ && static_cast<int32_t>(now - degraded_at_ms_) >=
                         static_cast<int32_t>(cfg_.governor_recover_after_ms)) {
        degraded_ = false;
        ++recover_events_;
        ring_n_ = 0;
        model_.SetFrameInterval(cfg_.model.frame_ms);
        model_.SetContinuousMotion(cfg_.model.continuous_motion);
    }
    model_.OnDeviceState(ports_.device_state(ports_.ctx), now);
    const StepResult r = model_.Step(now);
    if (r.layer_changed)
        renderer_->SetVisible(model_.layer() == Layer::kEyes);
    if ((r.eyes_changed || r.layer_changed) && model_.layer() == Layer::kEyes)
        renderer_->Apply(model_.params(), model_.mood(now));

    // While something moves the timer runs at the frame rate; while the face is still it only
    // wakes for the next scheduled change, and at most poll_ms apart so a device state that
    // arrives without any display call is still noticed.
    const uint32_t wake = model_.NextWakeDelay(now);
    uint32_t period = wake < cfg_.poll_ms ? wake : cfg_.poll_ms;
    if (period == 0)
        period = 1;
    lv_timer_set_period(timer_, period);

    ++metrics_.timer_runs;
    if (r.eyes_changed || r.layer_changed)
        ++metrics_.timer_changes;
    const uint64_t t1 = NowUs();
    metrics_.timer_cb_us.Add(static_cast<uint32_t>(t1 - t0));
}

void ExpressionDriver::OnRefreshDone(uint32_t refresh_us) {
    if (!cfg_.governor)
        return;
    ring_[ring_n_++] = refresh_us;
    if (ring_n_ < kGovernorSamples)
        return;
    ring_n_ = 0;
    uint32_t sorted[kGovernorSamples];
    for (uint32_t i = 0; i < kGovernorSamples; ++i) {
        uint32_t v = ring_[i];
        uint32_t j = i;
        while (j > 0 && sorted[j - 1] > v) {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = v;
    }
    const uint32_t p90 = sorted[(kGovernorSamples * 9 + 9) / 10 - 1];
    const uint32_t now = NowMs();
    if (!degraded_ && p90 > cfg_.governor_limit_us) {
        degraded_ = true;
        degraded_at_ms_ = now;
        ++degrade_events_;
        model_.SetFrameInterval(kDegradedFrameMs);
        model_.SetContinuousMotion(false);
    }
}

void ExpressionDriver::EventCb(lv_event_t* e) {
    auto* self = static_cast<ExpressionDriver*>(lv_event_get_user_data(e));
    switch (lv_event_get_code(e)) {
        case LV_EVENT_INVALIDATE_AREA: {
            const lv_area_t* a = static_cast<const lv_area_t*>(lv_event_get_param(e));
            if (a != nullptr) {
                ++self->metrics_.inv_events;
                self->metrics_.inv_pixels += static_cast<uint32_t>(lv_area_get_size(a));
            }
            break;
        }
        case LV_EVENT_REFR_START:
            self->refr_t0_ = self->NowUs();
            self->render_t0_ = 0;
            self->flush_cb_acc_ = self->flush_wait_acc_ = 0;
            self->flushed_in_refresh_ = 0;
            break;
        case LV_EVENT_RENDER_START:
            self->render_t0_ = self->NowUs();
            break;
        case LV_EVENT_RENDER_READY:
            // LVGL renders and flushes the strips inside this span: only the rest is CPU render.
            if (self->render_t0_ != 0) {
                const uint32_t span = static_cast<uint32_t>(self->NowUs() - self->render_t0_);
                const uint32_t io = self->flush_cb_acc_ + self->flush_wait_acc_;
                self->render_us_now_ = span > io ? span - io : 0;
            }
            break;
        case LV_EVENT_FLUSH_WAIT_START:
            self->wait_t0_ = self->NowUs();
            break;
        case LV_EVENT_FLUSH_WAIT_FINISH: {
            const uint32_t d = static_cast<uint32_t>(self->NowUs() - self->wait_t0_);
            self->metrics_.flush_wait_us.Add(d);
            self->flush_wait_acc_ += d;
            break;
        }
        case LV_EVENT_FLUSH_START: {
            self->flush_t0_ = self->NowUs();
            const lv_area_t* a = static_cast<const lv_area_t*>(lv_event_get_param(e));
            if (a != nullptr)
                self->metrics_.flush_pixels += static_cast<uint32_t>(lv_area_get_size(a));
            break;
        }
        case LV_EVENT_FLUSH_FINISH: {
            const uint32_t d = static_cast<uint32_t>(self->NowUs() - self->flush_t0_);
            self->metrics_.flush_cb_us.Add(d);
            self->flush_cb_acc_ += d;
            ++self->metrics_.flushes;
            ++self->flushed_in_refresh_;
            break;
        }
        case LV_EVENT_REFR_READY: {
            ++self->metrics_.refreshes;
            if (self->flushed_in_refresh_ > 0) {
                const uint32_t total = static_cast<uint32_t>(self->NowUs() - self->refr_t0_);
                ++self->metrics_.refreshes_drawn;
                self->metrics_.refresh_us.Add(total);
                self->metrics_.render_us.Add(self->render_us_now_);
                self->render_us_now_ = 0;
                self->OnRefreshDone(total);
            }
            break;
        }
        default:
            break;
    }
}

void ExpressionDriver::ReportCb(lv_timer_t* timer) {
    auto* self = static_cast<ExpressionDriver*>(lv_timer_get_user_data(timer));
    char line[384];
    self->FormatReport(line, sizeof(line));
    if (self->ports_.log != nullptr)
        self->ports_.log(self->ports_.ctx, line);
}

size_t ExpressionDriver::FormatReport(char* out, size_t size) {
    if (out == nullptr || size == 0)
        return 0;
    const Metrics& m = metrics_;
    // us values: p50/p90/max. "kpx" = thousands of pixels sent to the panel (flush areas).
    const int n = std::snprintf(
        out, size,
        "expr %s%s runs=%lu chg=%lu | cb %lu/%lu/%lu | render %lu/%lu/%lu | refr %lu/%lu/%lu "
        "n=%lu/%lu | fcb %lu/%lu/%lu | fwait %lu/%lu/%lu | lock %lu/%lu/%lu | flush=%lu kpx=%lu "
        "inv=%lu/%lukpx | props=%lu skip=%lu | gov=%u/%u | rast=%lu",
        ExpressionModel::VisualName(model_.visual()), degraded_ ? "(slow)" : "",
        static_cast<unsigned long>(m.timer_runs), static_cast<unsigned long>(m.timer_changes),
        static_cast<unsigned long>(m.timer_cb_us.Percentile(50)),
        static_cast<unsigned long>(m.timer_cb_us.Percentile(90)),
        static_cast<unsigned long>(m.timer_cb_us.max),
        static_cast<unsigned long>(m.render_us.Percentile(50)),
        static_cast<unsigned long>(m.render_us.Percentile(90)),
        static_cast<unsigned long>(m.render_us.max),
        static_cast<unsigned long>(m.refresh_us.Percentile(50)),
        static_cast<unsigned long>(m.refresh_us.Percentile(90)),
        static_cast<unsigned long>(m.refresh_us.max), static_cast<unsigned long>(m.refreshes_drawn),
        static_cast<unsigned long>(m.refreshes),
        static_cast<unsigned long>(m.flush_cb_us.Percentile(50)),
        static_cast<unsigned long>(m.flush_cb_us.Percentile(90)),
        static_cast<unsigned long>(m.flush_cb_us.max),
        static_cast<unsigned long>(m.flush_wait_us.Percentile(50)),
        static_cast<unsigned long>(m.flush_wait_us.Percentile(90)),
        static_cast<unsigned long>(m.flush_wait_us.max),
        static_cast<unsigned long>(m.lock_hold_us.Percentile(50)),
        static_cast<unsigned long>(m.lock_hold_us.Percentile(90)),
        static_cast<unsigned long>(m.lock_hold_us.max), static_cast<unsigned long>(m.flushes),
        static_cast<unsigned long>(m.flush_pixels / 1000), static_cast<unsigned long>(m.inv_events),
        static_cast<unsigned long>(m.inv_pixels / 1000),
        static_cast<unsigned long>(renderer_->stats().props_set),
        static_cast<unsigned long>(renderer_->stats().groups_skipped),
        static_cast<unsigned>(degrade_events_), static_cast<unsigned>(recover_events_),
        static_cast<unsigned long>(renderer_->stats().pixels_rastered - rast_reported_));
    rast_reported_ = renderer_->stats().pixels_rastered;
    metrics_ = Metrics();  // the next report covers the window after this one
    return n < 0 ? 0 : static_cast<size_t>(n);
}

}  // namespace expr
