// 2K.3 harness: production Application state/close/tick methods + production AFE path.
//
// Appended by scripts/tests/test_lvgl_2k3.py to the session-close AFE driver (real
// Feed/Ingress/Processing, synchronous fake ESP-SR). The Application methods below are extracted
// from main/application.cc (2K.3 version with CONFIG_SPUC_MAIN_LVGL_NONBLOCKING, or the
// original otherwise) and compiled against these fakes:
//  - Display: a recursive timed mutex standing in for the LVGL lock, with the same timeout
//    semantics as esp_lvgl_port at FREERTOS_HZ=100 (0 = forever, ms/10 ticks, 0 ticks = try).
//    Every setter takes its own lock (like LcdDisplay's DisplayLockGuard). A helper thread
//    plays the LVGL task holding the lock while it renders.
//  - Optional coupling model ("pi"): while the main task waits for the LVGL lock, the AFE
//    ProcessingTask does not run. This reproduces the effect observed on the device in 2K.2-diag
//    (ProcessingTask idle exactly while main waited, attributed to mutex priority inheritance);
//    it is a model of that observation, not a FreeRTOS scheduler.
// The calling thread plays the main task and runs the main-loop order (Schedule'd close task,
// then STATE_CHANGED). Prints one key=value line per scenario.
#include <mutex>
#include <string>

// The production Application methods log without format arguments.
#undef ESP_LOGW
#define ESP_LOGW(tag, ...) ((void)(tag), ++own_warnings)

namespace Lang {
namespace Strings {
constexpr const char* STANDBY = "standby";
constexpr const char* CONNECTING = "connecting";
constexpr const char* LISTENING = "listening";
constexpr const char* SPEAKING = "speaking";
}  // namespace Strings
namespace Sounds {
constexpr const char* OGG_POPUP = "popup";
}
}  // namespace Lang

enum DeviceState {
    kDeviceStateUnknown,
    kDeviceStateStarting,
    kDeviceStateWifiConfiguring,
    kDeviceStateIdle,
    kDeviceStateConnecting,
    kDeviceStateListening,
    kDeviceStateSpeaking,
    kDeviceStateNotifying,
    kDeviceStateUpgrading,
    kDeviceStateActivating,
    kDeviceStateAudioTesting,
    kDeviceStateFatalError
};
enum ListeningMode { kListeningModeAutoStop, kListeningModeManualStop, kListeningModeRealtime };

static std::thread::id g_main_id;
static bool g_pi_model = false;

class Display {
public:
    std::recursive_timed_mutex lv;
    std::atomic<std::thread::id> owner{};
    int depth = 0;
    // main-task waits and failures
    std::atomic<int64_t> main_wait_max_us{0};
    std::atomic<int> main_timeouts{0}, status_bar_updates{0};
    // visual state (guarded by lv)
    std::string status, emotion, chat;
    std::vector<std::string> log;

    bool Lock(int timeout_ms) {
        const bool main = std::this_thread::get_id() == g_main_id;
        const auto start = Clock::now();
        bool ok = lv.try_lock();
        if (!ok) {
            const int ticks = timeout_ms == 0 ? -1 : timeout_ms / 10;  // pdMS_TO_TICKS at 100 Hz
            if (main && g_pi_model)
                g_pi_freeze = true;
            if (ticks < 0) {
                lv.lock();
                ok = true;
            } else if (ticks > 0) {
                ok = lv.try_lock_for(std::chrono::milliseconds(ticks * 10));
            }
            if (main)
                g_pi_freeze = false;
        }
        if (main) {
            const int64_t waited =
                std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
            if (waited > main_wait_max_us)
                main_wait_max_us = waited;
            if (!ok)
                ++main_timeouts;
        }
        if (ok) {
            owner = std::this_thread::get_id();
            ++depth;
        }
        return ok;
    }
    void Unlock() {
        if (--depth == 0)
            owner = std::thread::id{};
        lv.unlock();
    }
    bool HeldByMe() const { return owner.load() == std::this_thread::get_id(); }

    struct Guard {  // LcdDisplay's DisplayLockGuard (30 s)
        Display* d;
        bool ok;
        explicit Guard(Display* display) : d(display), ok(d->Lock(30000)) {}
        ~Guard() {
            if (ok)
                d->Unlock();
        }
    };
    void SetStatus(const char* s) {
        Guard g(this);
        status = s;
        log.push_back(std::string("status:") + s);
    }
    void ClearChatMessages() {
        Guard g(this);
        chat.clear();
        log.push_back("clear");
    }
    void SetEmotion(const char* e) {
        Guard g(this);
        emotion = e;
        log.push_back(std::string("emotion:") + e);
    }
    void SetChatMessage(const char* role, const char* content) {
        Guard g(this);
        chat = content;
        log.push_back(std::string("chat:") + role + ":" + content);
    }
    void UpdateStatusBar() {
        Guard g(this);
        ++status_bar_updates;
    }
};

// @TRYLOCKGUARD@

struct Led {
    void OnStateChanged() {}
};
struct Board {
    Display display;
    Led led;
    static Board& GetInstance() {
        static Board b;
        return b;
    }
    Display* GetDisplay() { return &display; }
    Led* GetLed() { return &led; }
};
struct SystemInfo {
    static void PrintHeapStats() {}
};
struct FakeProtocol {
    void SendStartListening(ListeningMode) {}
};
struct StateMachine {
    DeviceState state = kDeviceStateIdle;
    bool changed = false;
    DeviceState GetState() const { return state; }
    bool TransitionTo(DeviceState s) {  // same-state transitions succeed without notifying
        if (s == state)
            return true;
        state = s;
        changed = true;
        return true;
    }
};

static std::atomic<int> audio_under_lvgl{0};
struct FakeAudioService {
    AfeAudioEngine* engine = nullptr;
    bool voice = false;
    int64_t first_call_us = 0;
    void Mark() {
        if (first_call_us == 0)
            first_call_us = esp_timer_get_time();
        if (Board::GetInstance().display.HeldByMe())
            ++audio_under_lvgl;  // the main task must never hold LVGL during audio work
    }
    void EnableVoiceProcessing(bool enable) {
        Mark();
        voice = enable;
        if (enable)
            ++reset_requests;
        engine->EnableVoiceProcessing(enable);
    }
    void EnableWakeWordDetection(bool enable) {
        Mark();
        ++reset_requests;  // UpdateActiveState() resets the input session
        engine->EnableWakeWordDetection(enable);
    }
    void ResetDecoder() {
        Mark();
        ++reset_requests;
        engine->ResetInputSession();
    }
    bool IsAudioProcessorRunning() const { return voice; }
    bool IsPlaybackIdle() const { return true; }
    bool IsAfeWakeWord() const { return true; }
    void PlaySound(const char*) {}
};

class Application {
public:
    StateMachine state_machine_;
    ListeningMode listening_mode_ = kListeningModeRealtime;
    std::string last_error_message_;
    FakeAudioService audio_service_;
    std::unique_ptr<FakeProtocol> protocol_ = std::make_unique<FakeProtocol>();
    bool play_popup_on_listening_ = false;
    bool pending_listening_start_ = false;
    int clock_ticks_ = 0;
#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING
    bool state_visual_pending_ = false;
    bool clear_system_chat_pending_ = false;
    int64_t visual_deferred_since_us_ = 0;
    void ApplyStateVisuals(DeviceState state);
    bool TryApplyStateVisuals(int timeout_ms);
    void HandleClockTick();
    void FinishAudioChannelClosed();
#endif
    DeviceState GetDeviceState() const { return state_machine_.GetState(); }
    bool SetDeviceState(DeviceState state);
    void HandleStateChangedEvent();
    void StartListeningAudio();
    void ConfigureWakeWordForListening();
    void OffClockTick();
    void OffClose();
};

// @APPMETHODS@

// ---- main-loop emulation --------------------------------------------------------------------
static void Loop(Application& app) {
    if (app.state_machine_.changed) {
        app.state_machine_.changed = false;
        app.HandleStateChangedEvent();
    }
}
static void Transition(Application& app, DeviceState s) {
    app.SetDeviceState(s);
    Loop(app);
}
static void Close(Application& app) {  // the Schedule'd task of OnAudioChannelClosed
#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING
    app.FinishAudioChannelClosed();
#else
    app.OffClose();
#endif
    Loop(app);
}
static void Tick(Application& app) {
#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING
    app.HandleClockTick();
#else
    app.OffClockTick();
#endif
}

// The LVGL task rendering: holds the lock for `ms` (returns once the lock is held).
struct LvglHold {
    std::thread t;
    LvglHold(Display& d, int ms) {
        if (ms <= 0)
            return;
        std::atomic<bool> held{false};
        t = std::thread([&d, ms, &held] {
            d.lv.lock();
            held = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            d.lv.unlock();
        });
        while (!held)
            std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    ~LvglHold() {
        if (t.joinable())
            t.join();
    }
};

int main(int argc, char** argv) {
    const std::string scenario = argc > 1 ? argv[1] : "free";
    g_pi_model = argc > 2 && std::string(argv[2]) == "pi";
    g_main_id = std::this_thread::get_id();
    AfeAudioEngine e;
    g_engine_lock = &e.ingress_lock_;
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    e.credit_mode_ = true;
    e.fetch_credits_ = audio_ingress::FetchCredits(2);
#endif
    std::thread ingress([&] { e.IngressTask(); });
    std::thread processing([&] {
        g_processing_id = std::this_thread::get_id();
        try {
            e.ProcessingTask();
        } catch (const Stop&) {
        }
    });
    Producer producer(e);
    g_ingress_generation = [&e] {
        portENTER_CRITICAL(&e.ingress_lock_);
        const uint32_t g = e.ingress_->Generation();
        portEXIT_CRITICAL(&e.ingress_lock_);
        return g;
    };
    auto sleep_ms = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    Application app;
    app.audio_service_.engine = &e;
    Display& display = Board::GetInstance().display;

    // Field-like AFE load: during playback each vendor feed (AEC+SE) took 55-75 ms on the
    // device, so a feed is almost always in flight when a reset is requested.
    afe.feed_cost_ms = 55;
    // Session: Idle -> Connecting -> Listening -> Speaking (realtime), streaming capture.
    app.state_machine_.state = kDeviceStateIdle;
    ++reset_requests;
    app.audio_service_.EnableWakeWordDetection(true);
    sleep_ms(30);
    producer.Start();
    Transition(app, kDeviceStateConnecting);
    Transition(app, kDeviceStateListening);
    Transition(app, kDeviceStateSpeaking);
    sleep_ms(400);
    Tick(app);
    sleep_ms(200);
    // Window under test starts here.
    auto before = e.GetInputDiagnostics();
    for (auto* p : {&diag2k2::g.reset_latency, &diag2k2::g.controls_latency,
                    &diag2k2::g.ingress_wait, &diag2k2::g.ingress_gap, &diag2k2::g.mmr_depth})
        p->Take();
    diag2k2::g.mmr_drop.Take();
#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING
    diag2k2::g.visual_recovery.Take();
    diag2k2::g.visual_deferred.Take();
    diag2k2::g.tick_skipped.Take();
#endif
    display.main_wait_max_us = 0;
    display.main_timeouts = 0;
    const int bars_before = display.status_bar_updates;
    size_t log_mark;
    {
        std::lock_guard l(display.lv);
        log_mark = display.log.size();
    }
    int hold = 0, cycles = 1, ticks_during = 0;
    bool tick_first = false;
    if (scenario == "hold80")
        hold = 80;
    if (scenario == "hold310")
        hold = 310;
    if (scenario == "hold1200")
        hold = 1200;
    if (scenario == "tickclose") {
        hold = 310;
        tick_first = true;
    }
    if (scenario == "resetpending") {
        hold = 310;
        afe.feed_spike_ms = 60;
    }
    if (scenario == "seq") {
        hold = 150;
        cycles = 5;
    }
    if (scenario == "ticksfail") {
        hold = 3500;
        ticks_during = 3;
    }

    int64_t close_start = 0, close_end = 0, idle_audio_us = 0, listen_audio_us = 0;
    for (int c = 0; c < cycles; ++c) {
        if (c > 0) {  // back into a session for the next cycle
            Transition(app, kDeviceStateConnecting);
            Transition(app, kDeviceStateListening);
            Transition(app, kDeviceStateSpeaking);
            sleep_ms(250);
        }
        const int64_t t0 = esp_timer_get_time();
        app.audio_service_.first_call_us = 0;
        Transition(app, kDeviceStateListening);  // tts stop: speaking -> listening
        if (app.audio_service_.first_call_us)
            listen_audio_us = std::max(listen_audio_us, app.audio_service_.first_call_us - t0);
        // The listening screen update makes LVGL render (flush at 1 MHz on the device): the
        // close that follows finds the lock busy, as in the 2K.2-diag close at 1298.5 s.
        LvglHold render(display, hold);
        if (tick_first)
            Tick(app);  // clock tick right before the close
        const int64_t t1 = esp_timer_get_time();
        app.audio_service_.first_call_us = 0;
        Close(app);  // server goodbye: close task, then STATE_CHANGED(Idle)
        const int64_t t2 = esp_timer_get_time();
        if (app.audio_service_.first_call_us)
            idle_audio_us = std::max(idle_audio_us, app.audio_service_.first_call_us - t1);
        if (c == 0)
            close_start = t0;
        close_end = std::max(close_end, t2 - t0);
        for (int k = 0; k < ticks_during; ++k) {
            sleep_ms(1000);
            Tick(app);  // the lock is still held: the refresh is skipped
        }
    }
    sleep_ms(400);
    Tick(app);  // lock free again: postponed screen work is drawn here (2K.3)
    sleep_ms(500);

    g_stop = true;
    e.ingress_stop_ = true;
    ingress.join();
    processing.join();
    auto d = e.GetInputDiagnostics();
    auto rlat = diag2k2::g.reset_latency.Take();
    auto clat = diag2k2::g.controls_latency.Take();
    auto wait = diag2k2::g.ingress_wait.Take();
    auto gap = diag2k2::g.ingress_gap.Take();
    auto depth = diag2k2::g.mmr_depth.Take();
#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING
    auto vrec = diag2k2::g.visual_recovery.Take();
    auto vdef = diag2k2::g.visual_deferred.Take();
    auto tskip = diag2k2::g.tick_skipped.Take();
#else
    // Flag off keeps the 2K.2-diag counter layout: these counters do not exist.
    struct {
        uint32_t value = 0, count = 0, hits = 0;
    } vrec, vdef, tskip;
#endif
    std::lock_guard l(display.lv);
    int standby = 0, listening = 0, clears = 0, sys_chat = 0, dup_status = 0;
    std::string last_status;
    for (size_t i = log_mark; i < display.log.size(); ++i) {
        if (display.log[i].rfind("status:", 0) == 0) {
            dup_status += display.log[i] == last_status;
            last_status = display.log[i];
        }
        standby += display.log[i] == "status:standby";
        listening += display.log[i] == "status:listening";
        clears += display.log[i] == "clear";
        sys_chat += display.log[i] == "chat:system:";
    }
    std::printf(
        "scenario=%s pi=%d hold_ms=%d cycles=%d close_total_us=%lld listen_audio_us=%lld "
        "idle_audio_us=%lld main_wait_max_us=%lld main_timeouts=%d rlat_max=%u clat_max=%u "
        "ing_wait_max=%u ing_gap_max=%u mmr_drop=%u mmr_depth_max=%u vdef=%u tskip=%u "
        "vrec_max=%u vrec_n=%u bars=%d status_standby=%d status_listening=%d clears=%d "
        "sys_chat=%d dup_status=%d final_state=%d final_status=%s final_emotion=%s "
        "final_chat_empty=%d "
        "audio_under_lvgl=%d lock_violations=%d old_epoch_processed=%d order_errors=%d "
        "vendor_warnings=%d c_invalidated=%u stale_after_reset=%d\n",
        scenario.c_str(), int(g_pi_model), hold, cycles, (long long)close_end,
        (long long)listen_audio_us, (long long)idle_audio_us,
        (long long)display.main_wait_max_us.load(), display.main_timeouts.load(), rlat.value,
        clat.value, wait.value, gap.value, d.dropped - before.dropped, depth.value, vdef.hits,
        tskip.hits, vrec.value, vrec.count, display.status_bar_updates - bars_before, standby,
        listening, clears, sys_chat, dup_status, int(app.GetDeviceState()), display.status.c_str(),
        display.emotion.c_str(), int(display.chat.empty()), audio_under_lvgl.load(),
        lock_violations.load(), e.old_epoch_processed.load(), e.order_errors.load(),
        afe.vendor_warnings.load(), d.fetch_invalidated, afe.stale_after_reset.load());
    (void)close_start;
    return 0;
}
