// Host tests of the face: real LVGL renderer, the production ExpressionDisplay / ExpressionDriver /
// EyesRenderer / ExpressionModel, the production ScreenUpdates, and a fake panel that records
// every flushed area. Built and run by scripts/tests/test_expression_renderer.py, one scenario per
// run. Prints measurements as "METRIC name value" lines.
#include <lvgl.h>

#include <execinfo.h>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "application.h"
#include "display/lvgl_display/lvgl_theme.h"
#include "esp_timer.h"
#include "expression_display.h"
#include "freertos/task.h"

#include "display/screen_updates.h"

using namespace expr;

// ------------------------------------------------------------------ fake platform
static int64_t g_now_us = 10'000'000;
int64_t esp_timer_get_time() { return g_now_us; }
static DeviceState g_state = kDeviceStateIdle;
Application& Application::GetInstance() {
    static Application a;
    return a;
}
DeviceState Application::GetDeviceState() const { return g_state; }
TaskHandle_t xTaskGetCurrentTaskHandle() {
    return reinterpret_cast<void*>(std::hash<std::thread::id>{}(std::this_thread::get_id()) | 1);
}

static std::recursive_mutex g_ui;
static thread_local unsigned g_depth = 0;  // the display lock, as the port's recursive mutex
static bool g_check_lock = false;  // on while a Rig is up: the face's LVGL calls need the lock

static std::atomic<uint32_t> g_allocs{0};
extern "C" {
void* __real_lv_malloc(size_t);
void* __real_lv_malloc_zeroed(size_t);
void* __real_lv_realloc(void*, size_t);
void __real_lv_timer_ready(lv_timer_t*);
void __real_lv_timer_set_period(lv_timer_t*, uint32_t);
void __real_lv_obj_set_pos(lv_obj_t*, int32_t, int32_t);
void __real_lv_obj_invalidate(const lv_obj_t*);
static bool g_trace_alloc = false;
static void TraceAlloc() {
    if (!g_trace_alloc)
        return;
    g_trace_alloc = false;
    void* frames[24];
    const int n = backtrace(frames, 24);
    backtrace_symbols_fd(frames, n, 2);
}
void* __wrap_lv_malloc(size_t n) {
    TraceAlloc();
    ++g_allocs;
    return __real_lv_malloc(n);
}
void* __wrap_lv_malloc_zeroed(size_t n) {
    TraceAlloc();
    ++g_allocs;
    return __real_lv_malloc_zeroed(n);
}
void* __wrap_lv_realloc(void* p, size_t n) {
    TraceAlloc();
    ++g_allocs;
    return __real_lv_realloc(p, n);
}
// LVGL is not thread safe: every call that changes a face object or its timer must be made with
// the display lock held.
void __wrap_lv_timer_ready(lv_timer_t* t) {
    assert(!g_check_lock || g_depth > 0);
    __real_lv_timer_ready(t);
}
void __wrap_lv_timer_set_period(lv_timer_t* t, uint32_t p) {
    assert(!g_check_lock || g_depth > 0);
    __real_lv_timer_set_period(t, p);
}
void __wrap_lv_obj_set_pos(lv_obj_t* o, int32_t x, int32_t y) {
    assert(!g_check_lock || g_depth > 0);
    g_now_us += 5;  // pretend each property update costs 5 us of CPU
    __real_lv_obj_set_pos(o, x, y);
}
void __wrap_lv_obj_invalidate(const lv_obj_t* o) {
    assert(!g_check_lock || g_depth > 0);
    __real_lv_obj_invalidate(o);
}
}

// ------------------------------------------------------------------ fake panel
static uint16_t g_fb[240 * 240];
static uint8_t g_buf[240 * 20 * 2];
struct FlushLog {
    uint32_t flushes = 0;
    uint64_t pixels = 0;
    int y_min = 1000, y_max = -1;
    uint32_t cost_us = 0;  // fake time added to each flush callback
    uint32_t dma_us = 0;   // with async: the transfer finishes later, while LVGL waits for it
    bool async = false;
    void Reset() {
        flushes = 0;
        pixels = 0;
        y_min = 1000;
        y_max = -1;
    }
} g_flush;
static uint32_t g_render_cost_us = 0;  // fake time added to each render pass

static void FlushCb(lv_display_t* d, const lv_area_t* a, uint8_t* px) {
    const int w = a->x2 - a->x1 + 1;
    const int h = a->y2 - a->y1 + 1;
    const uint16_t* src = reinterpret_cast<const uint16_t*>(px);
    for (int y = 0; y < h; ++y)
        std::memcpy(&g_fb[(a->y1 + y) * 240 + a->x1], &src[y * w], w * 2);
    ++g_flush.flushes;
    g_flush.pixels += static_cast<uint64_t>(w) * h;
    if (a->y1 < g_flush.y_min)
        g_flush.y_min = a->y1;
    if (a->y2 > g_flush.y_max)
        g_flush.y_max = a->y2;
    g_now_us += g_flush.cost_us;
    if (!g_flush.async)
        lv_display_flush_ready(d);  // otherwise FlushWaitCb completes it, as the DMA would
}
static void FlushWaitCb(lv_display_t*) { g_now_us += g_flush.dma_us; }
static void RenderCostCb(lv_event_t*) { g_now_us += g_render_cost_us; }

// ------------------------------------------------------------------ stand-in base class
static LvglTheme g_theme(lv_color_hex(0xFFFFFF), lv_color_hex(0x000000));

SpiLcdDisplay::SpiLcdDisplay(void*, void*, int w, int h, int, int, bool, bool, bool) {
    display_ = lv_display_create(w, h);
    lv_display_set_color_format(display_, LV_COLOR_FORMAT_RGB565);
    lv_display_set_default(display_);
    lv_display_set_buffers(display_, g_buf, nullptr, sizeof(g_buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display_, FlushCb);
    lv_display_set_flush_wait_cb(display_, FlushWaitCb);
    lv_timer_pause(lv_display_get_refr_timer(display_));  // the test refreshes explicitly
    current_theme_ = &g_theme;
}
SpiLcdDisplay::~SpiLcdDisplay() { lv_display_delete(display_); }
bool SpiLcdDisplay::Lock(int) {
    g_ui.lock();
    ++g_depth;
    return true;
}
void SpiLcdDisplay::Unlock() {
    --g_depth;
    g_ui.unlock();
}
void SpiLcdDisplay::SetupUI() {
    DisplayLockGuard lock(this);
    lv_obj_t* screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0xFFFFFF), 0);
    auto make = [&](int h) {
        lv_obj_t* o = lv_obj_create(screen);
        lv_obj_remove_style_all(o);
        lv_obj_set_size(o, 240, h);
        return o;
    };
    container_ = make(240);
    lv_obj_set_style_bg_color(container_, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(container_, LV_OPA_COVER, 0);
    emoji_box_ = make(40);
    top_bar_ = make(20);
    status_bar_ = make(20);
    bottom_bar_ = make(20);
    lv_obj_set_pos(top_bar_, 0, 0);
    lv_obj_set_pos(status_bar_, 0, 0);
    lv_obj_set_pos(bottom_bar_, 0, 220);
    setup_ui_called_ = true;
}
void SpiLcdDisplay::SetStatus(const char*) { ++base_status_calls; }
bool SpiLcdDisplay::SetEmotion(const char*) {
    ++base_emotion_calls;
    return true;
}
void SpiLcdDisplay::SetChatMessage(const char* role, const char* content) {
    ++base_chat_calls;
    last_chat_role = role ? role : "";
    last_chat_content = content ? content : "";
}
void SpiLcdDisplay::RemoveChatMessage(const char*, const char*) {}
void SpiLcdDisplay::ClearChatMessages() {}
void SpiLcdDisplay::ShowNotification(const char*, int) { ++base_notification_calls; }
void SpiLcdDisplay::ShowNotification(const std::string& n, int ms) {
    ShowNotification(n.c_str(), ms);
}
void SpiLcdDisplay::SetTheme(Theme* t) { current_theme_ = t; }
bool SpiLcdDisplay::AddTextGlyphs(const std::vector<TestGlyph>&, uint8_t) { return true; }

// ------------------------------------------------------------------ helpers
#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            std::exit(1);                                                              \
        }                                                                              \
    } while (0)

static void Metric(const char* name, double v) { std::printf("METRIC %s %.1f\n", name, v); }

static DriverConfig Quiet() {  // no blink, no eye movement, no pulse: a still face is still
    DriverConfig c;
    c.model.blink_max_ms = 0;
    c.model.saccade_max_ms = 0;
    c.model.continuous_motion = false;
    c.report_ms = 0;
    return c;
}

template <class F>
static void Locked(F f) {
    std::lock_guard<std::recursive_mutex> l(g_ui);
    ++g_depth;
    f();
    --g_depth;
}

// What the LVGL task does: tick, run timers, refresh. `step_ms` of fake time per iteration.
static void Pump(spuc::ExpressionDisplay& d, uint32_t total_ms, uint32_t step_ms = 50) {
    for (uint32_t t = 0; t < total_ms; t += step_ms) {
        g_now_us += static_cast<int64_t>(step_ms) * 1000;
        lv_tick_inc(step_ms);
        Locked([&] {
            lv_timer_handler();
            lv_refr_now(d.Handle());
        });
    }
}

static uint32_t CountObjects(lv_obj_t* o) {
    uint32_t n = 1;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i)
        n += CountObjects(lv_obj_get_child(o, i));
    return n;
}
static uint32_t ScreenObjects() { return CountObjects(lv_screen_active()) - 1; }

static uint16_t Px(int x, int y) { return g_fb[y * 240 + x]; }
static uint16_t C(uint32_t rgb) { return lv_color_to_u16(lv_color_hex(rgb)); }
static const uint16_t kWhite = 0xFFFF, kBlack = 0x0000;

struct Rig {
    spuc::ExpressionDisplay display;
    explicit Rig(const DriverConfig& cfg = Quiet())
        : display(nullptr, nullptr, 240, 240, 0, 0, false, false, false) {
        std::memset(g_fb, 0xAA, sizeof(g_fb));
        g_flush.Reset();
        g_state = kDeviceStateIdle;
        display.SetDriverConfig(cfg);
        display.SetupUI();
        CHECK(display.eyes_ready());
        g_check_lock = true;
        lv_display_add_event_cb(display.Handle(), RenderCostCb, LV_EVENT_RENDER_START, nullptr);
        Locked([&] { lv_obj_invalidate(lv_screen_active()); });
        Pump(display, 600);
    }
    ~Rig() {
        g_check_lock = false;
        display.driver().Deinit();
        g_render_cost_us = 0;
        g_flush.cost_us = 0;
        g_flush.dma_us = 0;
        g_flush.async = false;
    }
    ExpressionModel& model() { return display.driver().model(); }
    EyesRenderer& renderer() { return display.driver().renderer(); }
};

// ------------------------------------------------------------------ scenarios
static size_t HeapUsed() {
    lv_mem_monitor_t m{};
    lv_mem_monitor(&m);
    return m.total_size - m.free_size;
}

static void Create() {
    Rig r;
    CHECK(r.renderer().object_count() == 9);
    CHECK(ScreenObjects() == 5 + 9);  // the five of the base class and nine for the face
    lv_obj_t* screen = lv_screen_active();
    CHECK(lv_obj_get_index(r.renderer().container()) == 1);
    CHECK(lv_obj_get_index(r.display.top_bar()) > 1);
    CHECK(lv_obj_has_flag(r.display.emoji_box(), LV_OBJ_FLAG_HIDDEN));
    (void)screen;
    // Busy life of the face: emotions, states, notifications. No object is ever created again.
    const char* emotions[] = {"happy",   "sad",      "angry",    "warning",
                              "neutral", "thinking", "surprised"};
    for (int i = 0; i < 300; ++i) {
        g_state = static_cast<DeviceState>(kDeviceStateIdle + i % 5);
        r.display.SetEmotion(emotions[i % 7]);
        if (i % 11 == 0)
            r.display.SetChatMessage("user", "hola");
        if (i % 13 == 0)
            r.display.ShowNotification("aviso", 2000);
        Pump(r.display, 100);
    }
    CHECK(ScreenObjects() == 5 + 9);
    CHECK(r.renderer().object_count() == 9);
    // Created once: a second Init is refused and builds nothing.
    EyeColors colours{};
    Ports ports;
    ports.now_us = [](void*) -> uint64_t { return 0; };
    ports.device_state = [](void*) { return kDeviceStateIdle; };
    bool again = true;
    Locked([&] {
        again = r.display.driver().Init(r.display.Handle(), lv_screen_active(), 1, colours, ports);
    });
    CHECK(!again);
    CHECK(ScreenObjects() == 5 + 9);
    // A status line (written on every state change) wakes the face at once.
    Pump(r.display, 2000);
    g_state = kDeviceStateListening;
    r.display.SetStatus("escuchando");
    Pump(r.display, 50);
    CHECK(r.model().visual() == Visual::kListening);
    g_state = kDeviceStateIdle;
    r.display.SetStatus("en espera");
    Pump(r.display, 300);
    // The base class still receives the text: the face only listens.
    const int chat = r.display.base_chat_calls, note = r.display.base_notification_calls;
    r.display.SetChatMessage("assistant", "buenas");
    r.display.ShowNotification(std::string("hola"), 1000);
    CHECK(r.display.base_chat_calls == chat + 1 && r.display.last_chat_content == "buenas");
    CHECK(r.display.base_notification_calls == note + 1);
    // The classic emoji is not used: the base SetEmotion is never reached once the face exists.
    CHECK(r.display.base_emotion_calls == 0);
    CHECK(r.display.SetEmotion("happy") == true);
    CHECK(r.display.SetEmotion("no_such_emotion") == false);
    CHECK(r.display.base_emotion_calls == 0);
    Metric("objects_face", r.renderer().object_count());
    // LVGL heap taken by the nine objects of one more face (64-bit host build: pointers are twice
    // the size of the device's, so this is an upper bound).
    Locked([&] {
        lv_obj_t* parent = lv_obj_create(lv_screen_active());
        const size_t h0 = HeapUsed();
        EyesRenderer extra;
        CHECK(extra.Create(parent, 0, EyeColors{}));
        ExpressionModel m;
        m.Step(0);
        extra.Apply(m.params());
        const size_t h1 = HeapUsed();
        Metric("lvgl_heap_face_objects_host", h1 - h0);
        CHECK(h1 - h0 < 8192);
        lv_obj_delete(parent);
    });
    Metric("sizeof_ExpressionDriver_host", sizeof(ExpressionDriver));
    Metric("objects_screen", ScreenObjects());
}

static void Layout() {
    ExpressionModel m(Quiet().model, 1);
    m.OnDeviceState(kDeviceStateIdle, 0);
    m.Step(0);
    EyeParams p = m.params();
    EyeLayout l = ComputeEyeLayout(p, true), rr = ComputeEyeLayout(p, false);
    CHECK(l.body_x + l.body_w / 2 + rr.body_x + rr.body_w / 2 == 240);  // mirrored about the middle
    CHECK(l.body_y == rr.body_y && l.body_w == rr.body_w);
    CHECK(!l.lid_top_visible && !l.lid_bottom_visible && l.pupil_visible);
    // A slanted lid: positive tilt lowers the inner corner of each eye, negative the outer one.
    p.lid_top = 60;
    p.tilt = 35;
    l = ComputeEyeLayout(p, true);
    rr = ComputeEyeLayout(p, false);
    CHECK(l.lt_right > l.lt_left);  // left eye: inner side is its right end
    CHECK(rr.lt_left > rr.lt_right);
    CHECK(l.lt_right - l.lt_left == rr.lt_left - rr.lt_right);
    p.tilt = -35;
    l = ComputeEyeLayout(p, true);
    CHECK(l.lt_left > l.lt_right);
    p.tilt = 0;
    l = ComputeEyeLayout(p, true);
    CHECK(l.lt_left == l.lt_right);
    // A full blink covers the whole eye.
    p.lid_top = 255;
    p.lid_bottom = 255;
    l = ComputeEyeLayout(p, true);
    CHECK(l.lid_top_visible && l.lid_bottom_visible && l.lb_y == 0 && l.lb_h == l.body_h);
    // Whatever the model produces, the pieces fit the screen and int16.
    uint32_t now = 0;
    ExpressionModel f(DriverConfig().model, 3);
    const DeviceState states[] = {kDeviceStateIdle,      kDeviceStateListening,
                                  kDeviceStateSpeaking,  kDeviceStateNotifying,
                                  kDeviceStateUpgrading, kDeviceStateFatalError};
    const char* emotions[] = {"happy",    "sad",    "angry",  "surprised",
                              "confused", "sleepy", "loving", "warning"};
    for (int i = 0; i < 30000; ++i) {
        now += 37;
        if (i % 90 == 0)
            f.OnDeviceState(states[(i / 90) % 6], now);
        if (i % 70 == 0)
            f.OnEmotion(emotions[(i / 70) % 8], now);
        f.Step(now);
        for (bool left : {true, false}) {
            const EyeLayout e = ComputeEyeLayout(f.params(), left);
            CHECK(e.body_x >= 0 && e.body_x + e.body_w <= 240);
            CHECK(e.body_y >= 0 && e.body_y + e.body_h <= 240);
            CHECK(e.lb_y >= 0 && e.lb_y + e.lb_h <= e.body_h);
            CHECK(e.lt_left >= 0 && e.lt_left <= e.body_h && e.lt_right >= 0 &&
                  e.lt_right <= e.body_h);
        }
    }
}

static void Pixels() {
    DriverConfig cfg = Quiet();
    Rig r(cfg);
    // Idle: black eyes on white, the pupil is the background colour.
    CHECK(Px(64, 70) == kBlack);    // left eye, above the pupil
    CHECK(Px(176, 70) == kBlack);   // right eye
    CHECK(Px(64, 108) == kWhite);   // pupil
    CHECK(Px(64, 60) == kWhite);    // above the eye
    CHECK(Px(10, 108) == kWhite);   // beside the eyes
    CHECK(Px(120, 108) == kWhite);  // between the eyes
    // Listening: taller eyes in the listening colour.
    g_state = kDeviceStateListening;
    r.display.SetStatus("escuchando");  // the application writes a status with each state
    Pump(r.display, 500);
    CHECK(Px(64, 58) == C(0x2D9CDB));
    // Thinking: the user's text arrives while listening; the eyes turn orange.
    r.display.SetChatMessage("user", "hola");
    Pump(r.display, 500);
    CHECK(r.model().visual() == Visual::kThinking);
    CHECK(Px(40, 108) == C(0xF2994A));
    // The assistant starts, then Speaking.
    r.display.SetChatMessage("assistant", "buenas");
    g_state = kDeviceStateSpeaking;
    r.display.SetStatus("hablando");
    Pump(r.display, 500);
    CHECK(r.model().visual() == Visual::kSpeaking);
    CHECK(Px(40, 108) == C(0x27AE60));
    // Angry: the inner top corner is covered by the slanted lid, the outer one is not.
    CHECK(Px(90, 80) == C(0x27AE60));  // before the emotion
    r.display.SetEmotion(std::getenv("EMO") ? std::getenv("EMO") : "angry");
    Pump(r.display, 700);
    if (std::getenv("DUMP")) {
        const EyeLayout l = ComputeEyeLayout(r.model().params(), true);
        std::fprintf(stderr, "body %d,%d %dx%d lid %d edge %d..%d\n", l.body_x, l.body_y, l.body_w,
                     l.body_h, l.lid_top_visible, l.lt_left, l.lt_right);
        for (int y = 60; y < 150; y += 4) {
            for (int x = 24; x < 104; x += 2)
                std::fputc(Px(x, y) == kWhite ? '.' : (Px(x, y) == C(0x27AE60) ? '#' : '?'),
                           stderr);
            std::fputc('\n', stderr);
        }
    }
    CHECK(Px(90, 80) == kWhite);        // left eye, inner side: covered
    CHECK(Px(40, 80) == C(0x27AE60));   // left eye, outer side: open
    CHECK(Px(240 - 90, 80) == kWhite);  // right eye mirrored
    CHECK(Px(240 - 40, 80) == C(0x27AE60));
    r.display.SetEmotion("neutral");
    Pump(r.display, 700);
    CHECK(Px(90, 80) == C(0x27AE60));  // neutral again
    // Error: red droopy eyes, from an alert emotion even while the device state is idle.
    g_state = kDeviceStateIdle;
    r.display.SetStatus("error");
    r.display.SetEmotion("warning");
    Pump(r.display, 500);
    CHECK(r.model().visual() == Visual::kError);
    CHECK(Px(64, 126) == C(0xEB5757));
    r.display.SetEmotion("neutral");
    Pump(r.display, 600);
    CHECK(r.model().visual() == Visual::kIdle);
    CHECK(Px(64, 70) == kBlack);
    // Notification flourish in idle.
    r.display.ShowNotification("aviso", 3000);
    Pump(r.display, 300);
    CHECK(r.model().visual() == Visual::kNotification);
    Pump(r.display, 1500);
    CHECK(r.model().visual() == Visual::kIdle);
}

static void Blink() {
    DriverConfig cfg = Quiet();
    cfg.model.blink_min_ms = cfg.model.blink_max_ms = 1000;
    cfg.model.frame_ms = 10;  // sample the blink finely enough to see the closed phase
    Rig r(cfg);
    bool saw_closed = false, saw_open_after = false;
    for (int i = 0; i < 200; ++i) {
        Pump(r.display, 10, 10);
        const bool closed = Px(64, 70) == kWhite && Px(64, 140) == kWhite && Px(64, 108) == kWhite;
        if (closed)
            saw_closed = true;
        if (saw_closed && Px(64, 70) == kBlack)
            saw_open_after = true;
    }
    CHECK(saw_closed && saw_open_after);  // the eyes close completely and open again
    // A blink only moves the lids: per changed frame a handful of property updates, never the
    // bodies or pupils again (those would be ~16 per frame).
    const RendererStats st = r.renderer().stats();
    Pump(r.display, 3000, 10);
    const RendererStats st2 = r.renderer().stats();
    const uint32_t frames = st2.applies - st.applies;
    CHECK(frames > 10);
    const double per_frame = double(st2.props_set - st.props_set) / frames;
    Metric("blink_props_per_changed_frame", per_frame);
    CHECK(per_frame <= 8.0);
}

static void StaticFace() {
    Rig r;
    Pump(r.display, 3000);
    const RendererStats before = r.renderer().stats();
    const Metrics m0 = r.display.driver().metrics();
    g_flush.Reset();
    const uint32_t runs0 = m0.timer_runs;
    Pump(r.display, 10000);  // ten seconds with nothing happening
    const RendererStats after = r.renderer().stats();
    const Metrics& m1 = r.display.driver().metrics();
    CHECK(after.props_set == before.props_set);          // no LVGL property touched
    CHECK(g_flush.flushes == 0 && g_flush.pixels == 0);  // nothing sent to the panel
    CHECK(m1.inv_events == m0.inv_events);               // nothing invalidated
    const uint32_t runs = m1.timer_runs - runs0;
    Metric("static_timer_runs_per_10s", runs);
    CHECK(runs <= 11);  // a slow poll (1 s), not the frame rate (200 runs in 10 s)
    Metric("static_timer_runs_per_10s", runs);
    Metric("static_pixels_per_10s", g_flush.pixels);
}

static void Dirty() {
    DriverConfig cfg;  // everything on: blinks, eye movement, pulse
    cfg.report_ms = 0;
    cfg.model.blink_min_ms = cfg.model.blink_max_ms = 800;
    Rig r(cfg);
    auto measure = [&](const char* name, uint32_t ms, uint32_t step) {
        g_flush.Reset();
        const uint32_t frames = ms / step;
        uint64_t px0 = 0, worst = 0;
        for (uint32_t i = 0; i < frames; ++i) {
            px0 = g_flush.pixels;
            Pump(r.display, step, step);
            const uint64_t d = g_flush.pixels - px0;
            if (d > worst)
                worst = d;
        }
        std::printf("METRIC %s_px_per_frame_mean %.0f\n", name,
                    frames ? double(g_flush.pixels) / frames : 0.0);
        std::printf("METRIC %s_px_per_frame_max %llu\n", name,
                    static_cast<unsigned long long>(worst));
        return worst;
    };
    // Idle with blinks: only the eye boxes are redrawn.
    g_flush.Reset();
    const uint64_t idle = measure("idle_blinks", 4000, 50);
    CHECK(g_flush.y_min >= 30 && g_flush.y_max <= 190);
    CHECK(idle > 0 && idle < 240 * 240 / 3);
    // Speaking: the pulse moves the eye height by a few pixels every frame.
    g_state = kDeviceStateSpeaking;
    Pump(r.display, 500);
    g_flush.Reset();
    const uint64_t speaking = measure("speaking_pulse", 3000, 50);
    CHECK(g_flush.y_min >= 30 && g_flush.y_max <= 190);
    CHECK(speaking > 0 && speaking < 240 * 240 / 3);
    // A change of look (listening -> thinking -> error) redraws the eyes, never the screen.
    g_flush.Reset();
    g_state = kDeviceStateListening;
    r.display.SetChatMessage("user", "hola");
    const uint64_t change = measure("look_change", 600, 50);
    CHECK(change < 240 * 240 / 2);
    r.display.SetEmotion("warning");
    const uint64_t error = measure("error_entry", 400, 50);
    CHECK(error < 240 * 240 / 2);
    std::printf("METRIC screen_px %d\n", 240 * 240);
}

static void Alloc() {
    DriverConfig cfg;
    cfg.report_ms = 0;
    Rig r(cfg);
    // Warm up every path once: LVGL builds its caches (radius masks, line draw) the first time.
    const char* emotions[] = {"happy", "sad", "angry", "surprised", "warning", "neutral"};
    for (int i = 0; i < 40; ++i) {
        g_state = static_cast<DeviceState>(kDeviceStateIdle + i % 5);
        r.display.SetEmotion(emotions[i % 6]);
        r.display.SetChatMessage("user", "a");
        Pump(r.display, 300);
    }
    lv_timer_t* refr = lv_display_get_refr_timer(r.display.Handle());
    auto timer_only = [&](uint32_t frames) {  // our timer callbacks, without LVGL's render
        for (uint32_t i = 0; i < frames; ++i) {
            g_now_us += 50'000;
            lv_tick_inc(50);
            Locked([&] {
                lv_timer_set_period(refr, 0x7FFFFFFF);  // an invalidation resumes it: keep it idle
                lv_timer_reset(refr);
                lv_timer_handler();
            });
        }
    };
    // Phase 1: our code (model, renderer, timer, metrics, events) must never allocate.
    uint32_t base = g_allocs;
    g_trace_alloc = std::getenv("TRACE_ALLOC") != nullptr;
    uint32_t changes0 = r.display.driver().metrics().timer_changes;
    for (int i = 0; i < 800; ++i) {
        g_state = static_cast<DeviceState>(kDeviceStateIdle + i % 5);
        if (i % 7 == 0)
            r.display.SetEmotion(emotions[i % 6]);
        if (i % 9 == 0)
            r.display.SetChatMessage("user", "x");
        if (i % 17 == 0)
            r.display.ShowNotification("n", 1500);
        timer_only(1);
    }
    g_trace_alloc = false;
    const uint32_t ours = g_allocs - base;
    const uint32_t changed = r.display.driver().metrics().timer_changes - changes0;
    Locked([&] { lv_timer_set_period(refr, LV_DEF_REFR_PERIOD); });
    // Phase 2: LVGL's own render of the changed areas. LVGL 9 creates its draw tasks on its heap
    // for every object it draws, and frees them at the end of the refresh; that is LVGL, the same
    // for any widget. What matters is that nothing accumulates: the heap is the same afterwards.
    Pump(r.display, 500);
    lv_mem_monitor_t before{}, after{};
    lv_mem_monitor(&before);
    base = g_allocs;
    uint64_t px0 = g_flush.pixels;
    for (int i = 0; i < 300; ++i) {
        g_state = static_cast<DeviceState>(kDeviceStateIdle + i % 5);
        if (i % 7 == 0)
            r.display.SetEmotion(emotions[i % 6]);
        Pump(r.display, 50);
    }
    g_state = kDeviceStateIdle;
    r.display.SetEmotion("neutral");
    Pump(r.display, 3000);
    lv_mem_monitor(&after);
    const uint32_t render = g_allocs - base;
    Metric("allocs_ours_800_frames", ours);
    Metric("frames_changed_in_phase1", changed);
    Metric("allocs_lvgl_render_per_kpx",
           (g_flush.pixels - px0) ? 1000.0 * render / double(g_flush.pixels - px0) : 0.0);
    Metric("lvgl_heap_used_before", before.total_size - before.free_size);
    Metric("lvgl_heap_used_after", after.total_size - after.free_size);
    CHECK(changed > 100);  // the face really moved during phase 1
    CHECK(ours == 0);
    CHECK(before.used_cnt == after.used_cnt);
    CHECK(before.free_size == after.free_size);
}

static void LockContext() {
    Rig r;
    // Calls from another task, without holding anything: the overrides take the lock themselves
    // (the wrapped LVGL calls assert that it is held).
    std::thread t([&] {
        r.display.SetEmotion("happy");
        r.display.SetChatMessage("user", "hola");
        r.display.ShowNotification("n", 1000);
        r.display.SetTheme(&g_theme);
    });
    t.join();
    Pump(r.display, 400);
    // A lock taken outside the LVGL task is measured; the LVGL task's own use is not.
    const uint32_t before = r.display.driver().metrics().lock_hold_us.count;
    std::thread holder([&] {
        spuc::ExpressionDisplay* d = &r.display;
        DisplayLockGuard guard(d);
        g_now_us += 4000;
    });
    holder.join();
    CHECK(r.display.driver().metrics().lock_hold_us.count == before + 1);
    CHECK(r.display.driver().metrics().lock_hold_us.max >= 4000);
    Pump(r.display, 500);
    const uint32_t after = r.display.driver().metrics().lock_hold_us.count;
    r.display.SetEmotion("sad");  // from the LVGL-side thread (this one ran the timers)
    CHECK(r.display.driver().metrics().lock_hold_us.count == after);
}

static void Screen() {
    Rig r;
    ScreenUpdates<TestGlyph> screen;
    auto frame = [&](uint32_t ms) {  // what the 50 ms UI hook does in the LVGL task
        Locked([&] { screen.ApplyTo(&r.display); });
        Pump(r.display, ms);
    };
    // The 2K.4 / 2K.5 writers: nobody takes the lock, the face follows in the LVGL task.
    g_state = kDeviceStateListening;
    screen.SetStatus("escuchando");
    screen.SetEmotion("neutral");
    frame(400);
    CHECK(r.model().visual() == Visual::kListening);
    screen.SetChatMessage("user", "que hora es");
    frame(300);
    CHECK(r.model().visual() == Visual::kThinking);
    CHECK(r.display.last_chat_content == "que hora es");  // text drawn as before
    g_state = kDeviceStateSpeaking;
    screen.SetStatus("hablando");
    screen.SetChatMessage("assistant", "son las tres");
    screen.SetEmotion("happy");
    frame(600);
    CHECK(r.model().visual() == Visual::kSpeaking);
    CHECK(r.model().mood(static_cast<uint32_t>(g_now_us / 1000)) == Mood::kHappy);
    CHECK(r.display.last_chat_content == "son las tres" && r.display.base_status_calls >= 2);
    // An alert is a barrier: it is drawn, and the face shows the error.
    screen.SetStatus("error");
    screen.SetEmotion("cancel");
    screen.SetChatMessage("system", "sin red");
    screen.Barrier();
    g_state = kDeviceStateIdle;
    frame(300);
    CHECK(r.model().visual() == Visual::kError);
    screen.SetEmotion("neutral");
    screen.SetStatus("en espera");
    frame(600);
    CHECK(r.model().visual() == Visual::kIdle);
    // Coalesced writes (two emotions before one draw) leave the last one: the face never errs.
    screen.SetEmotion("sad");
    screen.SetEmotion("surprised");
    frame(300);
    CHECK(screen.coalesced() >= 1);
    Metric("screen_coalesced", screen.coalesced());
}

static void Metrics_() {
    DriverConfig cfg;
    cfg.report_ms = 0;
    cfg.model.blink_min_ms = cfg.model.blink_max_ms = 600;
    cfg.governor = false;
    Rig r(cfg);
    g_render_cost_us = 300;  // fake CPU time per render (once per refresh, at RENDER_START)
    g_flush.cost_us = 700;   // fake duration of the flush callback: queueing the transfer
    g_flush.dma_us = 2000;   // fake transfer time, only seen when LVGL waits for it
    g_flush.async = true;
    g_state = kDeviceStateSpeaking;
    Pump(r.display, 500);
    r.display.driver().mutable_metrics() = Metrics();
    Pump(r.display, 3000);
    const Metrics m = r.display.driver().metrics();
    CHECK(m.refreshes_drawn > 10);
    // Each measure is what it says, and they do not overlap.
    CHECK(m.flush_cb_us.count == m.flushes);
    CHECK(m.flush_cb_us.sum ==
          static_cast<uint64_t>(m.flushes) * 700);  // the callback only, not the DMA
    CHECK(m.render_us.sum ==
          static_cast<uint64_t>(m.refreshes_drawn) * 300);  // without flushes/waits
    CHECK(m.flush_wait_us.sum % 2000 == 0 &&
          m.flush_wait_us.sum >= static_cast<uint64_t>(m.flushes) * 2000);
    CHECK(m.refresh_us.sum >= m.render_us.sum + m.flush_cb_us.sum + m.flush_wait_us.sum);
    CHECK(m.timer_cb_us.count == m.timer_runs && m.timer_cb_us.max < 700);  // cheap timer callback
    CHECK(m.flush_pixels > 0 && m.inv_events > 0 && m.inv_pixels > 0);
    Metric("refresh_p50_us", m.refresh_us.Percentile(50));
    Metric("render_mean_us", m.render_us.Mean());
    Metric("flush_cb_mean_us", m.flush_cb_us.Mean());
    Metric("flush_wait_mean_us", m.flush_wait_us.Mean());
    Metric("timer_cb_max_us", m.timer_cb_us.max);
    char line[400];
    const size_t n = r.display.driver().FormatReport(line, sizeof(line));
    CHECK(n > 40 && std::strstr(line, "fcb") && std::strstr(line, "fwait") &&
          std::strstr(line, "lock"));
    CHECK(r.display.driver().metrics().timer_runs == 0);  // the window was reset
    std::puts(line);
}

static void Governor() {
    DriverConfig cfg;
    cfg.report_ms = 0;
    Rig r(cfg);
    g_state = kDeviceStateSpeaking;
    Pump(r.display, 600);
    CHECK(!r.display.driver().degraded() && r.model().config().frame_ms == 50);
    g_flush.cost_us = 40000;  // each strip takes 40 ms: every refresh is far over 25 ms
    Pump(r.display, 3000);
    CHECK(r.display.driver().degraded());
    CHECK(r.model().config().frame_ms == 100 && !r.model().config().continuous_motion);
    // It tries again after the pause, and degrades again if drawing is still slow.
    Pump(r.display, 6000);
    CHECK(r.display.driver().degraded());
    // With a fast panel the retry holds.
    g_flush.cost_us = 100;
    Pump(r.display, 12000);
    CHECK(!r.display.driver().degraded());
    CHECK(r.model().config().frame_ms == 50 && r.model().config().continuous_motion);
}

static void ThemeColours() {
    Rig r;
    LvglTheme dark(lv_color_hex(0x000000), lv_color_hex(0xFFFFFF));
    r.display.SetTheme(&dark);
    Pump(r.display, 300);
    Locked([&] { lv_obj_invalidate(lv_screen_active()); });
    Pump(r.display, 300);
    CHECK(Px(64, 108) == kBlack);  // the pupil takes the new background colour
    CHECK(Px(64, 70) == kWhite);   // and the eyes the new text colour
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    lv_init();
    const std::string name = argv[1];
    if (name == "create")
        Create();
    else if (name == "layout")
        Layout();
    else if (name == "pixels")
        Pixels();
    else if (name == "blink")
        Blink();
    else if (name == "static")
        StaticFace();
    else if (name == "dirty")
        Dirty();
    else if (name == "alloc")
        Alloc();
    else if (name == "lock")
        LockContext();
    else if (name == "screen")
        Screen();
    else if (name == "metrics")
        Metrics_();
    else if (name == "governor")
        Governor();
    else if (name == "theme")
        ThemeColours();
    else {
        std::fprintf(stderr, "unknown scenario %s\n", name.c_str());
        return 2;
    }
    std::printf("scenario %s ok\n", name.c_str());
    return 0;
}
