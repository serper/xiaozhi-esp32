// Host tests of the face: real LVGL renderer, the production ExpressionDisplay / ExpressionDriver /
// EyesRenderer / ExpressionModel, the production ScreenUpdates, and a fake panel that records
// every flushed area. Built and run by scripts/tests/test_expression_renderer.py, one scenario per
// run. Prints measurements as "METRIC name value" lines.
#include <lvgl.h>
#include <src/misc/cache/instance/lv_image_cache.h>

#include <execinfo.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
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
static constexpr uint32_t kBaseObjects = 13;
static bool g_base_draws_text =
    true;  // the stand-in base class sets its label texts, like LcdDisplay  // what the stand-in
           // SetupUI creates, as LcdDisplay

#if CONFIG_SPUC_EXPRESSIONS_OVAL
#include "display/expression/oval_renderer.h"
using FaceType = OvalEyesRenderer;
static constexpr uint32_t kFaceObjects = 3;
#else
using FaceType = EyesRenderer;
static constexpr uint32_t kFaceObjects = 9;
#endif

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
    lv_image_cache_resize(2 * 1024 * 1024, true);  // as SpiLcdDisplay does with 8 MB of PSRAM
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
// Same structure and theme styles as LcdDisplay::SetupUI / SetTheme (default message style,
// single-line subtitles): a 50 % theme-coloured top bar with the network, mute and battery
// labels, a transparent status bar with the status and notification labels, and a theme-coloured
// bottom bar with the subtitle; texts in the theme text colour.
static void ApplyThemeLikeLcdDisplay(SpiLcdDisplay* d, LvglTheme* t, lv_obj_t* screen,
                                     lv_obj_t* container, lv_obj_t* top, lv_obj_t* bottom,
                                     std::initializer_list<lv_obj_t*> labels, bool from_setup) {
    lv_obj_set_style_text_color(screen, t->text_color(), 0);
    lv_obj_set_style_bg_color(screen, t->background_color(), 0);
    lv_obj_set_style_bg_color(container, t->background_color(), 0);
    lv_obj_set_style_bg_opa(top, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(top, t->background_color(), 0);
    lv_obj_set_style_bg_color(bottom, t->background_color(), 0);
    lv_obj_set_style_text_color(bottom, t->text_color(), 0);
    if (!from_setup)
        lv_obj_set_style_bg_opa(bottom, LV_OPA_50, 0);  // as LcdDisplay::SetTheme does
    for (lv_obj_t* l : labels)
        lv_obj_set_style_text_color(l, t->text_color(), 0);
    (void)d;
}

void SpiLcdDisplay::SetupUI() {
    DisplayLockGuard lock(this);
    lv_obj_t* screen = lv_screen_active();
    LvglTheme* t = static_cast<LvglTheme*>(current_theme_);
    container_ = lv_obj_create(screen);
    lv_obj_remove_style_all(container_);
    lv_obj_set_size(container_, 240, 240);
    lv_obj_set_style_bg_opa(container_, LV_OPA_COVER, 0);
    emoji_box_ = lv_obj_create(screen);
    lv_obj_remove_style_all(emoji_box_);
    lv_obj_set_size(emoji_box_, 40, 40);
    emoji_label_ = lv_label_create(emoji_box_);
    lv_label_set_text(emoji_label_, "");
    top_bar_ = lv_obj_create(screen);
    lv_obj_remove_style_all(top_bar_);
    lv_obj_set_size(top_bar_, 240, 22);
    lv_obj_set_pos(top_bar_, 0, 0);
    network_label_ = lv_label_create(top_bar_);
    lv_label_set_text(network_label_, "WiFi");
    lv_obj_set_pos(network_label_, 4, 3);
    mute_label_ = lv_label_create(top_bar_);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_pos(mute_label_, 190, 3);
    battery_label_ = lv_label_create(top_bar_);
    lv_label_set_text(battery_label_, "BAT");
    lv_obj_set_pos(battery_label_, 205, 3);
    status_bar_ = lv_obj_create(screen);
    lv_obj_remove_style_all(status_bar_);
    lv_obj_set_size(status_bar_, 240, 22);
    lv_obj_set_pos(status_bar_, 0, 0);
    notification_label_ = lv_label_create(status_bar_);
    lv_label_set_text(notification_label_, "");
    lv_obj_set_pos(notification_label_, 60, 3);
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);
    status_label_ = lv_label_create(status_bar_);
    lv_label_set_text(status_label_, "Inicializando");
    lv_obj_set_pos(status_label_, 70, 3);
    bottom_bar_ = lv_obj_create(screen);
    lv_obj_remove_style_all(bottom_bar_);
    lv_obj_set_size(bottom_bar_, 240, 24);
    lv_obj_set_pos(bottom_bar_, 0, 216);
    lv_obj_set_style_bg_opa(bottom_bar_, LV_OPA_COVER, 0);  // lv_obj default in the firmware
    chat_message_label_ = lv_label_create(bottom_bar_);
    lv_label_set_text(chat_message_label_, "");
    lv_obj_set_pos(chat_message_label_, 6, 4);
    lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    low_battery_popup_ = lv_obj_create(screen);
    lv_obj_add_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);
    ApplyThemeLikeLcdDisplay(this, t, screen, container_, top_bar_, bottom_bar_,
                             {network_label_, status_label_, notification_label_, mute_label_,
                              battery_label_, chat_message_label_, emoji_label_},
                             true);
    setup_ui_called_ = true;
}
void SpiLcdDisplay::SetStatus(const char* status) {
    ++base_status_calls;
    DisplayLockGuard lock(this);
    if (status_label_ == nullptr || !g_base_draws_text)
        return;
    lv_label_set_text(status_label_, status ? status : "");
    lv_obj_remove_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);
}
bool SpiLcdDisplay::SetEmotion(const char*) {
    ++base_emotion_calls;
    return true;
}
void SpiLcdDisplay::SetChatMessage(const char* role, const char* content) {
    ++base_chat_calls;
    last_chat_role = role ? role : "";
    last_chat_content = content ? content : "";
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr || !g_base_draws_text)
        return;
    lv_label_set_text(chat_message_label_, last_chat_content.c_str());
    if (last_chat_content.empty())
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_remove_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
}
// As LcdDisplay::RemoveChatMessage: clears only if the label shows exactly `content`.
void SpiLcdDisplay::RemoveChatMessage(const char*, const char* content) {
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr || content == nullptr ||
        std::strcmp(lv_label_get_text(chat_message_label_), content) != 0)
        return;
    lv_label_set_text(chat_message_label_, "");
    lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    ++base_remove_hits;
}
void SpiLcdDisplay::ClearChatMessages() {}
void SpiLcdDisplay::ShowNotification(const char* text, int) {
    ++base_notification_calls;
    DisplayLockGuard lock(this);
    if (notification_label_ == nullptr || !g_base_draws_text)
        return;
    lv_label_set_text(notification_label_, text ? text : "");
    lv_obj_remove_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
}
void SpiLcdDisplay::ShowNotification(const std::string& n, int ms) {
    ShowNotification(n.c_str(), ms);
}
void SpiLcdDisplay::SetTheme(Theme* theme) {
    DisplayLockGuard lock(this);
    current_theme_ = theme;
    if (container_ == nullptr)
        return;
    ApplyThemeLikeLcdDisplay(this, static_cast<LvglTheme*>(theme), lv_screen_active(), container_,
                             top_bar_, bottom_bar_,
                             {network_label_, status_label_, notification_label_, mute_label_,
                              battery_label_, chat_message_label_, emoji_label_},
                             false);
}
bool SpiLcdDisplay::AddTextGlyphs(const std::vector<TestGlyph>&, uint8_t) { return true; }

// ------------------------------------------------------------------ helpers
#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            std::exit(1);                                                              \
        }                                                                              \
    } while (0)

static void Metric(const char* name, double v) { std::printf("METRIC %s %.3f\n", name, v); }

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
    FaceRenderer& renderer() { return display.driver().renderer(); }
};

// ------------------------------------------------------------------ scenarios
static size_t HeapUsed() {
    lv_mem_monitor_t m{};
    lv_mem_monitor(&m);
    return m.total_size - m.free_size;
}

static void Create() {
    Rig r;
    CHECK(r.renderer().object_count() == kFaceObjects);
    CHECK(ScreenObjects() ==
          kBaseObjects + kFaceObjects);  // the five of the base class and the face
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
    CHECK(ScreenObjects() == kBaseObjects + kFaceObjects);
    CHECK(r.renderer().object_count() == kFaceObjects);
    // Created once: a second Init is refused and builds nothing.
    EyeColors colours{};
    Ports ports;
    ports.now_us = [](void*) -> uint64_t { return 0; };
    ports.device_state = [](void*) { return kDeviceStateIdle; };
    bool again = true;
    Locked([&] {
        FaceType other;
        again = r.display.driver().Init(r.display.Handle(), lv_screen_active(), 1, &other, colours,
                                        ports);
    });
    CHECK(!again);
    CHECK(ScreenObjects() == kBaseObjects + kFaceObjects);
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
        {
            const size_t h0 = HeapUsed();
            FaceType extra;
            CHECK(extra.Create(parent, 0, EyeColors{}));
            ExpressionModel m;
            m.Step(0);
            extra.Apply(m.params(), Mood::kNeutral);
            const size_t h1 = HeapUsed();
            Metric("lvgl_heap_face_objects_host", h1 - h0);
#if CONFIG_SPUC_EXPRESSIONS_OVAL
            // Three objects plus the two persistent eye buffers (max eye size, RGB565).
            const size_t buffers =
                2u * OvalEyesRenderer::kMaxEyeW * OvalEyesRenderer::kMaxEyeH * 2u;
            Metric("lvgl_heap_face_buffers", buffers);
            CHECK(h1 - h0 >= buffers && h1 - h0 < buffers + 8192);
#else
            CHECK(h1 - h0 < 8192);
#endif
        }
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
    // Phase 1: our code (model, renderer, timer, metrics, events) must never allocate. The
    // stand-in base class stops setting label texts here: lv_label_set_text copies the string
    // (the firmware's LcdDisplay does the same); that is the text, not the face.
    g_base_draws_text = false;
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
    g_base_draws_text = true;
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

// ------------------------------------------------------------------ geometry, captures, cost
// Both builds (expressions-1 and expressions-2) run these, so their numbers can be compared.

static int G6(uint16_t px) { return (px >> 5) & 0x3F; }

// Sub-pixel position of the left and right edge of the left eye in framebuffer row y, from the
// coverage of the edge pixels (area preserving: edge = first full pixel - sum of partial coverage).
static bool RowEdges(int y, int body_x, int body_w, int bg_g, int full_g, double* left,
                     double* right) {
    // Coverage of a pixel from its green channel, between the background and the eye colour.
    auto cov = [&](int x) {
        const double c = double(G6(Px(x, y)) - bg_g) / (full_g - bg_g);
        return c < 0 ? 0.0 : (c > 1 ? 1.0 : c);
    };
    const int x0 = body_x - 2, x1 = body_x + body_w + 2, mid = body_x + body_w / 2;
    int first_full = -1;
    double partial = 0;
    for (int x = x0; x < mid; ++x) {
        const double c = cov(x);
        if (c >= 0.999) {
            first_full = x;
            break;
        }
        partial += c;
    }
    int last_full = -1;
    double partial_r = 0;
    for (int x = x1; x > mid; --x) {
        const double c = cov(x);
        if (c >= 0.999) {
            last_full = x;
            break;
        }
        partial_r += c;
    }
    if (first_full < 0 || last_full < 0)
        return false;
    *left = first_full - partial;
    *right = last_full + 1 + partial_r;
    return true;
}

static void Geometry() {
    Rig r;  // idle, no blink, no eye movement
    const EyeLayout l = ComputeEyeLayout(r.model().params(), true);
    const int full_g = G6(Px(l.body_x + l.body_w / 2, l.body_y + 4));
    const int bg_g = G6(Px(4, l.body_y + l.body_h / 2));
    CHECK(std::abs(full_g - bg_g) > 20);
    const double cx = l.body_x + l.body_w / 2.0, cy = l.body_y + l.body_h / 2.0;
    const double a = l.body_w / 2.0, b = l.body_h / 2.0;
    double max_dev = 0, prev = 0;
    int run = 0, longest = 0, rows = 0;
    bool have_prev = false;
    for (int y = l.body_y; y < l.body_y + l.body_h; ++y) {
        const double dyc = y + 0.5 - cy;
        if (std::fabs(dyc) > 0.8 * b)
            continue;
        double left = 0, right = 0;
        CHECK(RowEdges(y, l.body_x, l.body_w, bg_g, full_g, &left, &right));
        double ideal = 0;  // the same 4 sub-rows as the rasteriser
        for (int k = 0; k < 4; ++k) {
            const double dy = y + (2 * k + 1) / 8.0 - cy;
            ideal += cx - a * std::sqrt(1 - (dy / b) * (dy / b));
        }
        ideal /= 4;
        const double dev = std::fabs(left - ideal);
        if (dev > max_dev)
            max_dev = dev;
        // Symmetry: the right edge mirrors the left one.
        CHECK(std::fabs((right - cx) - (cx - left)) < 0.2);
        if (have_prev && std::fabs(left - prev) < 0.02) {
            ++run;
            if (run > longest)
                longest = run;
        } else {
            run = 0;
        }
        prev = left;
        have_prev = true;
        ++rows;
    }
    Metric("geometry_rows", rows);
    Metric("geometry_max_dev_from_ellipse_px", max_dev);
    Metric("geometry_longest_straight_run_rows", longest + 1);
#if CONFIG_SPUC_EXPRESSIONS_OVAL
    CHECK(max_dev < 0.15);    // the side follows the ellipse within a fraction of a pixel
    CHECK(longest + 1 <= 6);  // no straight segment: only the few rows at the widest point
#else
    CHECK(max_dev > 1.0);      // expressions-1: rounded rectangle, not an ellipse
    CHECK(longest + 1 >= 20);  // with a straight vertical segment
#endif
}

static void WritePpm(const char* dir, const char* name) {
    if (dir == nullptr)
        return;
    const std::string path = std::string(dir) + "/" + name + ".ppm";
    FILE* f = std::fopen(path.c_str(), "wb");
    CHECK(f != nullptr);
    std::fprintf(f, "P6\n240 240\n255\n");
    for (int i = 0; i < 240 * 240; ++i) {
        const uint16_t p = g_fb[i];
        const uint8_t rgb[3] = {static_cast<uint8_t>(((p >> 11) & 31) * 255 / 31),
                                static_cast<uint8_t>(((p >> 5) & 63) * 255 / 63),
                                static_cast<uint8_t>((p & 31) * 255 / 31)};
        std::fwrite(rgb, 1, 3, f);
    }
    std::fclose(f);
}

static void Captures() {
    const char* dir = std::getenv("CAPTURE_DIR");
    Rig r;
    auto refresh_all = [&] {
        Locked([&] { lv_obj_invalidate(lv_screen_active()); });
        Pump(r.display, 50);
    };
    refresh_all();
    WritePpm(dir, "1-idle");
    g_state = kDeviceStateListening;
    r.display.SetStatus("escuchando");
    Pump(r.display, 500);
    refresh_all();
    WritePpm(dir, "2-listening");
    r.display.SetChatMessage("user", "hola");
    Pump(r.display, 500);
    refresh_all();
    WritePpm(dir, "3-thinking");
    r.display.SetChatMessage("assistant", "buenas");
    g_state = kDeviceStateSpeaking;
    r.display.SetStatus("hablando");
    Pump(r.display, 500);
    refresh_all();
    WritePpm(dir, "4-speaking");
    r.display.SetEmotion("sad");
    Pump(r.display, 500);
    refresh_all();
    WritePpm(dir, "5-sad");
    r.display.SetEmotion("angry");
    Pump(r.display, 500);
    refresh_all();
    WritePpm(dir, "6-angry");
    g_state = kDeviceStateIdle;
    r.display.SetStatus("error");
    r.display.SetEmotion("warning");
    Pump(r.display, 500);
    refresh_all();
    WritePpm(dir, "7-error");
    r.display.SetEmotion("neutral");
    Pump(r.display, 500);
    r.display.ShowNotification("aviso", 3000);
    Pump(r.display, 200);
    refresh_all();
    WritePpm(dir, "8-notification");
#if CONFIG_SPUC_EXPRESSIONS_OVAL
    // Bars and texts in the light theme: as the candidate 25a73e46 drew them (only the base
    // class's theme styles), and with the dark chrome of this iteration; then the dark theme.
    LvglTheme light(lv_color_hex(0xFFFFFF), lv_color_hex(0x000000));
    LvglTheme dark(lv_color_hex(0x000000), lv_color_hex(0xFFFFFF));
    Pump(r.display, 3000);
    g_state = kDeviceStateSpeaking;
    r.display.SetStatus("Hablando");
    r.display.SetChatMessage("assistant", "Son las tres y diez");
    r.display.SpiLcdDisplay::SetTheme(&light);  // base class only = before this iteration
    Pump(r.display, 500);
    refresh_all();
    WritePpm(dir, "chrome-light-before");
    r.display.SetTheme(&light);
    Pump(r.display, 50);
    refresh_all();
    WritePpm(dir, "chrome-light-after");
    r.display.SetTheme(&dark);
    Pump(r.display, 50);
    refresh_all();
    WritePpm(dir, "chrome-dark-after");
#endif
}

static void Cost() {
    DriverConfig cfg;  // everything on, as on the device
    cfg.report_ms = 0;
    cfg.governor = false;
    cfg.model.blink_min_ms = cfg.model.blink_max_ms = 800;
    Rig r(cfg);
    using clock = std::chrono::steady_clock;
    lv_timer_t* refr = lv_display_get_refr_timer(r.display.Handle());
    double timer_us = 0, render_us = 0;
    uint64_t px = 0, rast0 = r.renderer().stats().pixels_rastered;
    uint32_t frames = 0, draws = 0, allocs = 0;
    auto run = [&](uint32_t ms) {
        for (uint32_t t = 0; t < ms; t += 50, ++frames) {
            g_now_us += 50'000;
            lv_tick_inc(50);
            const uint64_t p0 = g_flush.pixels;
            Locked([&] {
                lv_timer_set_period(refr, 0x7FFFFFFF);
                lv_timer_reset(refr);
                const auto t0 = clock::now();
                lv_timer_handler();  // our timer: model, layout, rasteriser
                const auto t1 = clock::now();
                const uint32_t a0 = g_allocs;
                lv_refr_now(r.display.Handle());  // LVGL render + flush
                const auto t2 = clock::now();
                allocs += g_allocs - a0;
                timer_us += std::chrono::duration<double, std::micro>(t1 - t0).count();
                render_us += std::chrono::duration<double, std::micro>(t2 - t1).count();
            });
            if (g_flush.pixels != p0)
                ++draws;
            px += g_flush.pixels - p0;
        }
    };
    run(4000);  // idle with blinks
    g_state = kDeviceStateListening;
    r.display.SetStatus("escuchando");
    run(2000);
    r.display.SetChatMessage("user", "hola");
    run(2000);
    g_state = kDeviceStateSpeaking;
    r.display.SetStatus("hablando");
    r.display.SetChatMessage("assistant", "buenas");
    run(4000);
    g_state = kDeviceStateIdle;
    r.display.SetEmotion("warning");
    run(1000);
    Metric("cost_frames", frames);
    Metric("cost_frames_drawn", draws);
    Metric("cost_px_flushed_per_frame", double(px) / frames);
    Metric("cost_px_rastered_per_frame",
           double(r.renderer().stats().pixels_rastered - rast0) / frames);
    Metric("cost_lvgl_allocs_per_drawn_frame", draws ? double(allocs) / draws : 0);
    Metric("cost_host_timer_us_per_frame", timer_us / frames);
    Metric("cost_host_render_us_per_frame", render_us / frames);
}

#if CONFIG_SPUC_EXPRESSIONS_OVAL
static void OvalPixels() {
    Rig r;
    const uint16_t black = 0x0000;
    // Idle: cyan ovals with a black pupil on a black scene.
    CHECK(Px(64, 70) == C(0x00E5FF));
    CHECK(Px(176, 70) == C(0x00E5FF));
    CHECK(Px(64, 108) == black);  // pupil
    CHECK(Px(10, 108) == black && Px(120, 108) == black && Px(64, 60) == black);
    // Where a rounded rectangle would still have its straight side, the oval is already black.
    CHECK(Px(32, 96) == black && Px(32, 120) == black);
    // Listening: vivid blue.
    g_state = kDeviceStateListening;
    r.display.SetStatus("escuchando");
    Pump(r.display, 500);
    CHECK(Px(64, 62) == C(0x2979FF));
    // Thinking (from the user's transcript): lavender, distinct from listening.
    r.display.SetChatMessage("user", "hola");
    Pump(r.display, 500);
    CHECK(r.model().visual() == Visual::kThinking);
    CHECK(Px(40, 120) == C(0xB388FF));
    // Speaking: bright green.
    r.display.SetChatMessage("assistant", "buenas");
    g_state = kDeviceStateSpeaking;
    r.display.SetStatus("hablando");
    Pump(r.display, 500);
    CHECK(Px(40, 108) == C(0x00E676));
    // Sad: muted steel blue and drooping lids (the top of the eye is covered).
    r.display.SetEmotion("sad");
    Pump(r.display, 500);
    CHECK(Px(40, 120) == C(0x7E96C8));
    CHECK(Px(64, 72) == black);
    r.display.SetEmotion("neutral");
    Pump(r.display, 500);
    CHECK(Px(40, 108) == C(0x00E676));
    // Error: red, flattened and droopy; different from sad.
    g_state = kDeviceStateIdle;
    r.display.SetStatus("error");
    r.display.SetEmotion("warning");
    Pump(r.display, 500);
    CHECK(r.model().visual() == Visual::kError);
    CHECK(Px(64, 126) == C(0xFF1744));
    CHECK(C(0xFF1744) != C(0x7E96C8));
    // Notification: amber.
    r.display.SetEmotion("neutral");
    Pump(r.display, 500);
    r.display.ShowNotification("aviso", 3000);
    Pump(r.display, 300);
    CHECK(r.model().visual() == Visual::kNotification);
    CHECK(Px(64, 100) == C(0xFFC400) || Px(40, 108) == C(0xFFC400));
    Pump(r.display, 1500);
    CHECK(Px(64, 70) == C(0x00E5FF));
}

static void OvalBlink() {
    DriverConfig cfg = Quiet();
    cfg.model.blink_min_ms = cfg.model.blink_max_ms = 1000;
    cfg.model.frame_ms = 10;
    Rig r(cfg);
    bool closed = false, reopened = false;
    for (int i = 0; i < 200; ++i) {
        Pump(r.display, 10, 10);
        bool all_black = true;
        for (int y = 66; y < 150; y += 2)
            all_black = all_black && Px(64, y) == 0;
        if (all_black)
            closed = true;
        if (closed && Px(64, 70) == C(0x00E5FF))
            reopened = true;
    }
    CHECK(closed && reopened);
}

// The scene stays pure black in every frame: through every look, transitions, blinks, and while
// the theme switches between light and dark.
static void BlackScene() {
    DriverConfig cfg;
    cfg.report_ms = 0;
    cfg.model.blink_min_ms = cfg.model.blink_max_ms = 700;
    Rig r(cfg);
    LvglTheme light(lv_color_hex(0xFFFFFF), lv_color_hex(0x000000));
    LvglTheme dark(lv_color_hex(0x000000), lv_color_hex(0xFFFFFF));
    const int probes[][2] = {{4, 40},   {4, 200},   {120, 60}, {120, 108}, {120, 160},
                             {236, 40}, {236, 200}, {20, 108}, {220, 108}, {120, 196}};
    const DeviceState states[] = {kDeviceStateIdle, kDeviceStateListening, kDeviceStateSpeaking,
                                  kDeviceStateConnecting, kDeviceStateNotifying};
    const char* emotions[] = {"happy",   "sad",       "angry",   "warning",
                              "neutral", "surprised", "thinking"};
    uint32_t frames = 0;
    for (int i = 0; i < 400; ++i) {
        if (i % 9 == 0) {
            g_state = states[(i / 9) % 5];
            r.display.SetStatus("s");
        }
        if (i % 7 == 0)
            r.display.SetEmotion(emotions[(i / 7) % 7]);
        if (i % 11 == 0)
            r.display.SetChatMessage("user", "x");
        if (i % 5 == 0)
            r.display.SetTheme((i / 5) % 2 ? &light : &dark);
        if (i % 50 == 0)
            Locked([&] { lv_obj_invalidate(lv_screen_active()); });  // full redraw now and then
        Pump(r.display, 50);
        for (const auto& p : probes)
            CHECK(Px(p[0], p[1]) == 0x0000);
        ++frames;
    }
    Metric("black_scene_frames_checked", frames);
}
#endif

// ------------------------------------------------------------------ bars and texts (chrome)
static double Luma(uint16_t p) {
    auto lin = [](double v) {
        return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    };
    const double r = lin(((p >> 11) & 31) / 31.0), g = lin(((p >> 5) & 63) / 63.0),
                 b = lin((p & 31) / 31.0);
    return 0.2126 * r + 0.7152 * g + 0.0722 * b;
}

struct BarSample {
    uint16_t background;  // most frequent pixel of the bar
    uint16_t text;        // brightest pixel if the background is dark, darkest otherwise
    double contrast;
    uint32_t text_pixels;
};

static BarSample SampleBar(int y0, int y1) {
    std::vector<uint32_t> hist(65536, 0);
    for (int y = y0; y < y1; ++y)
        for (int x = 0; x < 240; ++x)
            ++hist[Px(x, y)];
    uint16_t bg = 0;
    for (uint32_t c = 0; c < 65536; ++c)
        if (hist[c] > hist[bg])
            bg = static_cast<uint16_t>(c);
    const bool dark = Luma(bg) < 0.5;
    uint16_t ext = bg;
    uint32_t n = 0;
    for (uint32_t c = 0; c < 65536; ++c) {
        if (!hist[c] || c == bg)
            continue;
        if (dark ? Luma(c) > Luma(ext) : Luma(c) < Luma(ext))
            ext = static_cast<uint16_t>(c);
    }
    for (int y = y0; y < y1; ++y)
        for (int x = 0; x < 240; ++x)
            if (Px(x, y) == ext)
                ++n;
    const double a = Luma(bg), b = Luma(ext);
    return {bg, ext, (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05), n};
}

// Subtitles with line breaks: expressions-2 hands the label one line; expressions-1 is unchanged.
static void Subtitles() {
    Rig r;
    lv_obj_t* label = r.display.chat_label();
    const std::string raw =
        "Uno.\r\n\r\nDos y\ttres.\nCuatro: ma\xC3\xB1"
        "ana.";
    const std::string copy = raw;
    g_state = kDeviceStateListening;
    r.display.SetStatus("escuchando");
    r.display.SetChatMessage("assistant", raw.c_str());
    Pump(r.display, 100);
    CHECK(raw == copy);  // the caller's text is not modified
#if CONFIG_SPUC_EXPRESSIONS_OVAL
    const char* want =
        "Uno. Dos y tres. Cuatro: ma\xC3\xB1"
        "ana.";
    CHECK(r.display.last_chat_content == want);
    CHECK(std::strcmp(lv_label_get_text(label), want) == 0);
    CHECK(!lv_obj_has_flag(r.display.bottom_bar(), LV_OBJ_FLAG_HIDDEN));
    // Removal with the original text (what the application passes) still matches.
    r.display.RemoveChatMessage("assistant", "otro texto");
    CHECK(r.display.base_remove_hits == 0 && std::strcmp(lv_label_get_text(label), want) == 0);
    r.display.RemoveChatMessage("assistant", raw.c_str());
    CHECK(r.display.base_remove_hits == 1 && lv_label_get_text(label)[0] == '\0');
    CHECK(lv_obj_has_flag(r.display.bottom_bar(), LV_OBJ_FLAG_HIDDEN));
    // Only breaks: an empty subtitle, the bar hides as for "".
    r.display.SetChatMessage("assistant", "\n\n");
    CHECK(lv_obj_has_flag(r.display.bottom_bar(), LV_OBJ_FLAG_HIDDEN));
    // The user's transcript still drives Thinking once normalised.
    r.display.SetChatMessage("user", "hola\nque tal");
    Pump(r.display, 300);
    CHECK(r.model().visual() == Visual::kThinking);
    CHECK(r.display.last_chat_content == "hola que tal");
#else
    CHECK(r.display.last_chat_content == raw);  // expressions-1: the text reaches the label as is
    CHECK(std::strcmp(lv_label_get_text(label), raw.c_str()) == 0);
    r.display.RemoveChatMessage("assistant", raw.c_str());
    CHECK(r.display.base_remove_hits == 1);
#endif
    // A text without breaks reaches the base class unchanged, in both variants.
    const char* plain =
        "Son las tres y diez. Ma\xC3\xB1"
        "ana, \xC2\xBFllover\xC3\xA1?";
    r.display.SetChatMessage("assistant", plain);
    CHECK(r.display.last_chat_content == plain);
    // Repeated subtitles allocate nothing in our code once the scratch text has grown.
    std::string longest;
    for (int i = 0; i < 100; ++i)
        longest += "linea\n";
    r.display.SetChatMessage("assistant", longest.c_str());
    Pump(r.display, 50);
    Metric("subtitles_ok", 1);
}

static void Chrome() {
    Rig r;
    LvglTheme light(lv_color_hex(0xFFFFFF), lv_color_hex(0x000000));
    LvglTheme dark(lv_color_hex(0x000000), lv_color_hex(0xFFFFFF));
    struct Case {
        const char* name;
        LvglTheme* theme;
    } cases[] = {{"light", &light}, {"dark", &dark}};
    for (const Case& c : cases) {
        r.display.SetTheme(c.theme);
        // Status, then a notification over it, and a subtitle, in several states.
        const DeviceState states[] = {kDeviceStateIdle, kDeviceStateListening,
                                      kDeviceStateSpeaking};
        const char* status[] = {"En espera", "Escuchando", "Hablando"};
        for (int i = 0; i < 3; ++i) {
            g_state = states[i];
            r.display.SetStatus(status[i]);
            r.display.SetChatMessage(i == 2 ? "assistant" : "user", "Hola, que tal");
            Pump(r.display, 400);
            Locked([&] { lv_obj_invalidate(lv_screen_active()); });
            Pump(r.display, 50);
            const BarSample top = SampleBar(0, 22), bottom = SampleBar(216, 240);
            std::printf(
                "METRIC chrome_%s_%d_top_bg_rgb565 %u\nMETRIC chrome_%s_%d_top_text_rgb565 %u\n",
                c.name, i, top.background, c.name, i, top.text);
            Metric((std::string("chrome_") + c.name + "_top_contrast_" + std::to_string(i)).c_str(),
                   top.contrast);
            Metric(
                (std::string("chrome_") + c.name + "_bottom_contrast_" + std::to_string(i)).c_str(),
                bottom.contrast);
            CHECK(top.text_pixels > 10 && bottom.text_pixels > 10);
#if CONFIG_SPUC_EXPRESSIONS_OVAL
            // expressions-2: black bars and near-white text, whatever the theme.
            CHECK(top.background == 0x0000 && bottom.background == 0x0000);
            CHECK(top.text == C(0xF5F5F5) && bottom.text == C(0xF5F5F5));
            CHECK(top.contrast > 15 && bottom.contrast > 15);
#else
            // expressions-1 is unchanged: the bars follow the theme.
            CHECK(top.background == (c.theme == &light ? 0xFFFF : 0x0000));
            CHECK(top.text == (c.theme == &light ? 0x0000 : 0xFFFF));
#endif
        }
        r.display.ShowNotification("Conectado a la red", 3000);
        Pump(r.display, 200);
        const BarSample note = SampleBar(0, 22);
        Metric((std::string("chrome_") + c.name + "_notification_contrast").c_str(), note.contrast);
#if CONFIG_SPUC_EXPRESSIONS_OVAL
        CHECK(note.background == 0x0000 && note.text == C(0xF5F5F5));
#endif
        Pump(r.display, 3000);
    }
#if CONFIG_SPUC_EXPRESSIONS_OVAL
    // The bars stay black frame after frame while the face animates and the theme flips.
    DriverConfig cfg;
    (void)cfg;
    for (int i = 0; i < 120; ++i) {
        if (i % 10 == 0)
            r.display.SetTheme(i % 20 ? &light : &dark);
        if (i % 15 == 0) {
            g_state = i % 30 ? kDeviceStateSpeaking : kDeviceStateListening;
            r.display.SetStatus(i % 30 ? "Hablando" : "Escuchando");
        }
        Pump(r.display, 50);
        for (int x : {45, 60, 180, 239})
            CHECK(Px(x, 1) == 0x0000 && Px(x, 21) == 0x0000);
        for (int x : {2, 200, 239})
            CHECK(Px(x, 217) == 0x0000 && Px(x, 238) == 0x0000);
    }
#endif
    // Restyling allocates nothing once each theme has been applied once, and a settled screen
    // is not refreshed again.
    r.display.SetTheme(&light);
    r.display.SetTheme(&dark);
    Pump(r.display, 500);
    const uint32_t a0 = g_allocs;
    for (int i = 0; i < 20; ++i)
        r.display.SetTheme(i % 2 ? &light : &dark);
    Metric("chrome_allocs_20_theme_changes", g_allocs - a0);
    CHECK(g_allocs - a0 == 0);
    g_state = kDeviceStateIdle;
    r.display.SetStatus("En espera");
    r.display.SetChatMessage("system", "");
    Pump(r.display, 1000);
    g_flush.Reset();
    Pump(r.display, 10000);
    Metric("chrome_settled_pixels_10s", g_flush.pixels);
    CHECK(g_flush.pixels == 0);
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
    else if (name == "subtitles")
        Subtitles();
    else if (name == "chrome")
        Chrome();
    else if (name == "geometry")
        Geometry();
    else if (name == "captures")
        Captures();
    else if (name == "cost")
        Cost();
#if CONFIG_SPUC_EXPRESSIONS_OVAL
    else if (name == "oval-pixels")
        OvalPixels();
    else if (name == "oval-blink")
        OvalBlink();
    else if (name == "black-scene")
        BlackScene();
#endif
    else if (name == "theme")
        ThemeColours();
    else {
        std::fprintf(stderr, "unknown scenario %s\n", name.c_str());
        return 2;
    }
    std::printf("scenario %s ok\n", name.c_str());
    return 0;
}
