// 2K.4 harness: production Application screen/state/close/tick code + production AFE path.
//
// Appended by scripts/tests/test_lvgl_2k4.py to the session-close AFE driver (real
// Feed/Ingress/Processing, synchronous fake ESP-SR, optional "pi" coupling gate). The
// Application members and methods, the clock-tick block of Run(), the OnAudioChannelClosed
// callback, Alert() and the server "llm"/"sentence_start" callbacks are extracted from
// main/application.{h,cc} for one configuration (off / 2K.3 / 2K.4) and compiled against:
//  - Display: a recursive timed mutex standing in for the LVGL lock, with esp_lvgl_port
//    timeout semantics at FREERTOS_HZ=100 (0 = forever, ms/10 ticks, 0 ticks = try). Every
//    setter takes its own lock (like LcdDisplay's DisplayLockGuard) and logs with a timestamp.
//  - LVGL task (thread): the esp_lvgl_port loop - lock (forever), lv_timer_handler (runs the
//    50 ms UI-task hook timer when registered, then renders for the current frame time),
//    unlock, vTaskDelay(1). Frames: idle (no render), one long render, or continuous
//    rendering (200 ms frames, like the subtitle/emoji load seen on the device).
//  - Optional coupling model ("pi"): while the main task waits for the LVGL lock, the AFE
//    ProcessingTask does not run (the 2K.2-diag field observation; a model, not FreeRTOS).
// The calling thread plays the main task: Schedule'd tasks, then STATE_CHANGED, then the tick.
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#undef ESP_LOGW
#define ESP_LOGW(tag, ...) ((void)(tag), ++own_warnings)
#ifndef ESP_LOGE
#define ESP_LOGE(tag, ...) ((void)(tag), ++own_warnings)
#endif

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
enum class PowerSaveLevel { LOW_POWER, BALANCED, PERFORMANCE };
#define MAIN_EVENT_CLOCK_TICK (1 << 6)
struct TextGlyph {};

static std::thread::id g_main_id;
static bool g_pi_model = false;
static int64_t g_t0 = 0;

class Display {
public:
    std::recursive_timed_mutex lv;
    std::atomic<std::thread::id> owner{};
    int depth = 0;
    // main-task waits and failures
    std::atomic<int64_t> main_wait_max_us{0}, main_wait_sum_us{0};
    std::atomic<int> main_timeouts{0}, status_bar_updates{0};
    // visual state (guarded by lv)
    std::string status, emotion, chat;
    std::vector<std::pair<int64_t, std::string>> log;
    std::function<void()> ui_hook;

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
            main_wait_sum_us += waited;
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
    void Log(std::string entry) { log.emplace_back(esp_timer_get_time() - g_t0, std::move(entry)); }
    void SetStatus(const char* s) {
        Guard g(this);
        status = s;
        Log(std::string("status:") + s);
    }
    void ClearChatMessages() {
        Guard g(this);
        chat.clear();
        Log("clear");
    }
    bool SetEmotion(const char* e) {
        Guard g(this);
        emotion = e;
        Log(std::string("emotion:") + e);
        return true;
    }
    void SetChatMessage(const char* role, const char* content) {
        Guard g(this);
        chat = content;
        Log(std::string("chat:") + role + ":" + content);
    }
    bool AddTextGlyphs(const std::vector<TextGlyph>&, uint8_t) { return false; }
    void ShowNotification(const char* n, int = 3000) {
        Guard g(this);
        Log(std::string("notification:") + n);
    }
    void RemoveChatMessage(const char*, const char* content) {
        Guard g(this);
        if (chat == content) {
            chat.clear();
            Log("remove");
        }
    }
    void UpdateStatusBar() {
        Guard g(this);
        ++status_bar_updates;
    }
    void SetUiTaskHook(std::function<void()> hook) {
        Guard g(this);
        ui_hook = std::move(hook);
    }
};

// @GUARDS@
#if CONFIG_SPUC_MAIN_LVGL_UI_CONTENT
#include "display/screen_updates.h"
#endif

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
    void SetPowerSaveLevel(PowerSaveLevel) {}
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
    void Mark() {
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
    void PlaySound(std::string_view) {}
};

class Application {
public:
    static Application* instance;
    static Application& GetInstance() { return *instance; }
    StateMachine state_machine_;
    ListeningMode listening_mode_ = kListeningModeRealtime;
    std::string last_error_message_;
    FakeAudioService audio_service_;
    std::unique_ptr<FakeProtocol> protocol_ = std::make_unique<FakeProtocol>();
    bool play_popup_on_listening_ = false;
    bool pending_listening_start_ = false;
    int clock_ticks_ = 0;
    std::vector<std::function<void()>> scheduled;
    void Schedule(std::function<void()> f) { scheduled.push_back(std::move(f)); }
    // @APPMEMBERS@
    DeviceState GetDeviceState() const { return state_machine_.GetState(); }
    bool SetDeviceState(DeviceState state);
    void HandleStateChangedEvent();
    void StartListeningAudio();
    void ConfigureWakeWordForListening();
    void Alert(const char* status, const char* message, const char* emotion,
               const std::string_view& sound);
    void Register();  // the SetUiTaskHook call of Initialize() (2K.4)
    void CloseCallback();
    void ClockTickBlock();
    void ServerEmotion(const char* value);
    void ServerSentence(const char* value);
    void ServerStt(const char* value);
    void DismissAlert();
};
Application* Application::instance = nullptr;

// @PRELUDE@

// @APPMETHODS@

// ---- main-loop emulation --------------------------------------------------------------------
struct Request {
    int64_t t;
    std::string status;  // expected status text, empty if the state draws none
};
static std::vector<Request> g_requests;
static const char* StatusFor(DeviceState s) {
    switch (s) {
        case kDeviceStateIdle:
            return "standby";
        case kDeviceStateConnecting:
            return "connecting";
        case kDeviceStateListening:
            return "listening";
        case kDeviceStateSpeaking:
            return "speaking";
        default:
            return "";
    }
}
static void Loop(Application& app) {
    auto tasks = std::move(app.scheduled);
    app.scheduled.clear();
    for (auto& t : tasks)
        t();
    while (app.state_machine_.changed) {
        app.state_machine_.changed = false;
        g_requests.push_back({esp_timer_get_time() - g_t0, StatusFor(app.GetDeviceState())});
        app.HandleStateChangedEvent();
    }
}
static void Transition(Application& app, DeviceState s) {
    app.SetDeviceState(s);
    Loop(app);
}
static void Close(Application& app) {  // OnAudioChannelClosed callback, then the main loop
    app.CloseCallback();
    Loop(app);
}

// esp_lvgl_port's task loop.
struct LvglTask {
    Display& d;
    std::atomic<bool> stop{false};
    std::atomic<int> one_shot_ms{0}, frame_ms{0};
    std::atomic<bool> one_shot_started{false};
    std::atomic<int> hook_runs{0};
    std::thread t;
    explicit LvglTask(Display& display) : d(display) {
        t = std::thread([this] {
            int64_t last_hook = 0;
            while (!stop) {
                d.Lock(0);  // lvgl_port_lock(0): waits forever
                const int64_t now = esp_timer_get_time();
                if (d.ui_hook && now - last_hook >= 50000) {  // the 50 ms LVGL timer
                    last_hook = now;
                    d.ui_hook();
                    ++hook_runs;
                }
                int ms = one_shot_ms.exchange(0);
                if (ms) {
                    one_shot_started = true;
                } else {
                    ms = frame_ms;
                }
                if (ms)
                    std::this_thread::sleep_for(std::chrono::milliseconds(ms));  // render+flush
                d.Unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));  // vTaskDelay(1)
            }
        });
    }
    void Hold(int ms) {  // returns once the render holds the lock
        if (ms <= 0)
            return;
        one_shot_started = false;
        one_shot_ms = ms;
        while (!one_shot_started)
            std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    ~LvglTask() {
        stop = true;
        t.join();
    }
};

int main(int argc, char** argv) {
    const std::string scenario = argc > 1 ? argv[1] : "free";
    g_pi_model = argc > 2 && std::string(argv[2]) == "pi";
    g_main_id = std::this_thread::get_id();
    g_t0 = esp_timer_get_time();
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
    Application app;
    Application::instance = &app;
    app.audio_service_.engine = &e;
    Display& display = Board::GetInstance().display;
    app.Register();
    LvglTask lvgl(display);

    // The main task: runs scheduled work and transitions, and the 1 Hz clock tick.
    int64_t next_tick = esp_timer_get_time() + 1000000;
    auto run_for = [&](int ms) {
        const int64_t end = esp_timer_get_time() + int64_t(ms) * 1000;
        while (esp_timer_get_time() < end) {
            if (esp_timer_get_time() >= next_tick) {
                next_tick += 1000000;
                app.ClockTickBlock();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    };

    afe.feed_cost_ms = 55;  // field-like vendor feed (AEC+SE) during playback
    app.state_machine_.state = kDeviceStateIdle;
    ++reset_requests;
    app.audio_service_.EnableWakeWordDetection(true);
    run_for(30);
    producer.Start();
    Transition(app, kDeviceStateConnecting);
    Transition(app, kDeviceStateListening);
    Transition(app, kDeviceStateSpeaking);
    run_for(600);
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
#if CONFIG_SPUC_MAIN_LVGL_UI_CONTENT
    diag2k2::g.visual_coalesced.Take();
    diag2k2::g.visual_stale.Take();
#endif
    display.main_wait_max_us = 0;
    display.main_wait_sum_us = 0;
    display.main_timeouts = 0;
    const int bars_before = display.status_bar_updates;
    const int hooks_before = lvgl.hook_runs;
    size_t log_mark;
    {
        std::lock_guard l(display.lv);
        log_mark = display.log.size();
    }
    g_requests.clear();
    const int64_t window_start = esp_timer_get_time() - g_t0;

    int hold = 0, cycles = 1, contention_ms = 0, subtitles = 0, gates_entered = 0;
    bool late_emotion = false, late_alert = false;
    if (scenario == "hold80")
        hold = 80;
    if (scenario == "hold310")
        hold = 310;
    if (scenario == "hold1200")
        hold = 1200;
    if (scenario == "seq5") {
        hold = 150;
        cycles = 5;
    }
    if (scenario == "cont5")
        contention_ms = 5000;
    if (scenario == "cont30")
        contention_ms = 30000;
    if (scenario == "subs") {
        contention_ms = 5000;
        subtitles = 1;
    }
    if (scenario == "lateemotion") {
        contention_ms = 3000;
        late_emotion = true;
    }
    if (scenario == "latealert") {
        contention_ms = 3000;
        late_alert = true;
    }

    // 2K.5 scenarios (also run on 2K.4 for comparison).
    const bool k5_scenario =
        scenario == "spksub" || scenario == "spksub30" || scenario == "subsfast" ||
        scenario == "emotions" || scenario == "alertburst" || scenario == "stale" ||
        scenario == "flood" || scenario == "restart" || scenario == "tickstate" ||
        scenario == "alert2sub" || scenario == "alertclosealert" || scenario.rfind("race", 0) == 0;
    if (k5_scenario) {
        if (scenario == "spksub") {  // Speaking + its first subtitle while a 250 ms render runs
            for (int c = 0; c < 3; ++c) {
                Transition(app, kDeviceStateListening);
                run_for(300);
                lvgl.Hold(250);
                Transition(app, kDeviceStateSpeaking);  // session reset requested
                app.ServerSentence(("reply " + std::to_string(c)).c_str());
                Loop(app);
                run_for(600);
            }
            Close(app);
        } else if (scenario == "spksub30") {  // the same, 30 s of continuous 250 ms frames
            lvgl.frame_ms = 250;
            const int64_t end = esp_timer_get_time() + 30000000;
            for (int c = 0; esp_timer_get_time() < end - 3000000; ++c) {
                Transition(app, kDeviceStateListening);
                app.ServerStt(("user " + std::to_string(c)).c_str());
                Loop(app);
                run_for(600);
                Transition(app, kDeviceStateSpeaking);
                app.ServerSentence(("reply " + std::to_string(c)).c_str());
                Loop(app);
                run_for(1900);
            }
            Close(app);
            while (esp_timer_get_time() < end)
                run_for(20);
            lvgl.frame_ms = 0;
        } else if (scenario == "subsfast" || scenario == "flood") {
            // subsfast: 100 subtitles 20 ms apart; flood: 30 back to back (saturation).
            lvgl.frame_ms = scenario == "flood" ? 100 : 200;
            Transition(app, kDeviceStateSpeaking);
            const int n = scenario == "flood" ? 30 : 100;
            if (scenario == "flood")
                lvgl.Hold(300);  // the burst arrives during a render
            for (int k = 0; k < n; ++k) {
                app.ServerSentence(("fast " + std::to_string(k)).c_str());
                Loop(app);
                if (scenario == "subsfast")
                    run_for(20);
            }
            run_for(800);
            lvgl.frame_ms = 0;
            run_for(300);
            Close(app);
        } else if (scenario == "emotions") {  // six emotions 30 ms apart while rendering
            lvgl.frame_ms = 200;
            Transition(app, kDeviceStateSpeaking);
            for (int k = 0; k < 6; ++k) {
                app.ServerEmotion(("e" + std::to_string(k)).c_str());
                Loop(app);
                run_for(30);
            }
            run_for(1000);
            lvgl.frame_ms = 0;
            run_for(300);
            Close(app);
        } else if (scenario == "alertburst") {  // alert, immediately dismissed (reconnect)
            lvgl.frame_ms = 200;
            run_for(300);
            Close(app);
            app.Alert("error", "network down", "sad", "");
            Loop(app);
            app.last_error_message_.clear();
            app.DismissAlert();
            Loop(app);
            run_for(1500);
            lvgl.frame_ms = 0;
        } else if (scenario == "stale") {  // an old-session subtitle reaches main after Idle
            lvgl.frame_ms = 200;
            Transition(app, kDeviceStateSpeaking);
            run_for(300);
            app.ServerSentence("old");  // received for this session
            auto held = std::move(app.scheduled);
            app.scheduled.clear();
            Close(app);  // the session ends first
            run_for(100);
            for (auto& t : held)
                t();  // ... and the old content is executed afterwards
            Loop(app);
            run_for(1500);
            lvgl.frame_ms = 0;
        } else if (scenario == "restart") {  // goodbye and a new session while LVGL renders
            lvgl.frame_ms = 200;
            Transition(app, kDeviceStateListening);
            run_for(300);
            Close(app);
            run_for(30);
            Transition(app, kDeviceStateConnecting);
            Transition(app, kDeviceStateListening);
            app.ServerStt("new");
            Loop(app);
            run_for(1500);
            lvgl.frame_ms = 0;
            run_for(300);
            Close(app);
        } else if (scenario == "alert2sub") {  // two alerts and a subtitle before a frame
            lvgl.frame_ms = 200;
            Transition(app, kDeviceStateSpeaking);
            run_for(300);
            lvgl.Hold(300);
            app.Alert("error", "network down", "sad", "");
            app.Alert("error", "server down", "sad", "");
            app.ServerSentence("after");
            Loop(app);
            run_for(1200);
            lvgl.frame_ms = 0;
            run_for(300);
            Close(app);
        } else if (scenario == "alertclosealert") {  // alert, session close, new alert
            lvgl.frame_ms = 200;
            Transition(app, kDeviceStateSpeaking);
            run_for(300);
            lvgl.Hold(300);
            app.Alert("error", "network down", "sad", "");
            Close(app);
            app.Alert("error", "server down", "sad", "");
            Loop(app);
            run_for(1500);
            lvgl.frame_ms = 0;
        } else if (scenario.rfind("race", 0) == 0) {
            // Deterministic interleaving: a session reset is requested while ProcessingTask is
            // inside HandleVoiceResult (race_handle) or fetch after reading a chunk
            // (race_fetch), or while the ingress is inside the vendor feed after its
            // generation check (race_feed). Then the gate opens.
            // "_close": the reset comes from the session close (Idle) instead of Listening.
            const bool by_close = scenario.size() > 6 && scenario.ends_with("_close");
            const int point = scenario.rfind("race_handle", 0) == 0 ? 1
                              : scenario.rfind("race_feed", 0) == 0 ? 2
                                                                    : 3;
            for (int round = 0; round < 3; ++round) {
                if (by_close && round > 0) {
                    Transition(app, kDeviceStateConnecting);
                    Transition(app, kDeviceStateListening);
                }
                Transition(app, kDeviceStateSpeaking);
                run_for(300);
                g_gate_point = point;
                g_gate_state = 1;
                const int64_t deadline = esp_timer_get_time() + 2000000;
                while (g_gate_state.load() != 2 && esp_timer_get_time() < deadline)
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                gates_entered += g_gate_state.load() == 2;
                if (by_close)
                    Close(app);  // goodbye: Idle -> ResetInputSession (+controls)
                else
                    Transition(app, kDeviceStateListening);  // ResetInputSession (+controls)
                g_gate_state = 3;
                run_for(400);
                g_gate_state = 0;
                g_gate_point = 0;
            }
            if (!by_close)
                Close(app);
        } else if (scenario == "tickstate") {  // state changes right on the 1 Hz tick
            lvgl.frame_ms = 150;
            for (int k = 0; k < 4; ++k) {
                const int64_t tick = next_tick;
                while (next_tick == tick)
                    run_for(1);  // returns right after the tick ran
                Transition(app, k % 2 ? kDeviceStateSpeaking : kDeviceStateListening);
            }
            run_for(500);
            Close(app);
            run_for(800);
            lvgl.frame_ms = 0;
        }
    } else if (contention_ms) {
        // Continuous rendering (200 ms frames) with a conversation, the 1 Hz tick and, at the
        // end, the server goodbye - all while LVGL is busy.
        lvgl.frame_ms = 200;
        const int64_t end = esp_timer_get_time() + int64_t(contention_ms) * 1000;
        int step = 0;
        if (late_emotion) {
            run_for(300);
            Transition(app, kDeviceStateListening);  // its "neutral" is postponed
            run_for(150);
            app.ServerEmotion("happy");  // newer content from the server
            Loop(app);
        } else if (late_alert) {
            run_for(300);
            Close(app);  // Idle visuals postponed
            run_for(150);
            app.Alert("error", "network down", "sad", "");  // newer content
            Loop(app);
        } else {
            while (esp_timer_get_time() < end - 1500000) {
                Transition(app, step % 2 ? kDeviceStateSpeaking : kDeviceStateListening);
                for (int k = 0; k < (subtitles ? 3 : 1); ++k) {
                    if (subtitles && step % 2) {
                        app.ServerSentence(("sentence " + std::to_string(step * 3 + k)).c_str());
                        Loop(app);
                    }
                    run_for(subtitles ? 233 : 700);
                }
                ++step;
            }
            Close(app);
        }
        while (esp_timer_get_time() < end)
            run_for(20);
        lvgl.frame_ms = 0;
    } else {
        for (int c = 0; c < cycles; ++c) {
            if (c > 0) {  // back into a session for the next cycle
                Transition(app, kDeviceStateConnecting);
                Transition(app, kDeviceStateListening);
                Transition(app, kDeviceStateSpeaking);
                run_for(250);
            }
            Transition(app, kDeviceStateListening);  // tts stop: speaking -> listening
            lvgl.Hold(hold);  // the listening screen makes LVGL render; the close finds it busy
            Close(app);       // server goodbye: close task, then STATE_CHANGED(Idle)
            run_for(hold > 0 ? hold + 100 : 50);
        }
    }
    run_for(1500);  // lock free again: everything postponed is drawn by now

    g_stop = true;
    e.ingress_stop_ = true;
    ingress.join();
    processing.join();
    auto d = e.GetInputDiagnostics();
    auto rlat = diag2k2::g.reset_latency.Take();
    auto clat = diag2k2::g.controls_latency.Take();
    auto wait = diag2k2::g.ingress_wait.Take();
    auto depth = diag2k2::g.mmr_depth.Take();
#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING
    auto vrec = diag2k2::g.visual_recovery.Take();
    auto vdef = diag2k2::g.visual_deferred.Take();
    auto tskip = diag2k2::g.tick_skipped.Take();
#else
    struct {
        uint32_t value = 0, count = 0, hits = 0;
    } vrec, vdef, tskip;
#endif
    std::lock_guard l(display.lv);
    // Screen log analysis: duplicates, and for every requested state the delay until its status
    // was drawn (superseded = a newer state was requested first; undrawn = never drawn).
    int dup_status = 0, standby = 0;
    std::string last_status;
    std::vector<std::pair<int64_t, std::string>> statuses;
    for (size_t i = log_mark; i < display.log.size(); ++i) {
        const auto& [t, s] = display.log[i];
        if (s.rfind("status:", 0) == 0) {
            dup_status += s == last_status;
            last_status = s;
            statuses.emplace_back(t, s.substr(7));
        }
        standby += s == "status:standby";
    }
    // Content checks: subtitles/emotions drawn in order, alert drawn, stale content drawn.
    int order_violations = 0, fast_drawn = 0, alert_drawn = 0, stale_drawn = 0;
    int alert2_drawn = 0, alert_order_violations = 0;
    int last_fast = -1, last_emotion = -1;
    for (size_t i = log_mark; i < display.log.size(); ++i) {
        const auto& s = display.log[i].second;
        if (s.rfind("chat:assistant:fast ", 0) == 0) {
            const int k = std::stoi(s.substr(20));
            order_violations += k <= last_fast;
            last_fast = k;
            ++fast_drawn;
        }
        if (s.size() == 10 && s.rfind("emotion:e", 0) == 0) {
            const int k = s[9] - '0';
            order_violations += k <= last_emotion;
            last_emotion = k;
        }
        alert_drawn += s == "chat:system:network down";
        alert2_drawn += s == "chat:system:server down";
        if (s == "chat:system:network down" && alert2_drawn > 0)
            ++alert_order_violations;  // an older alert drawn after a newer one
        stale_drawn += s == "chat:assistant:old";
    }
#if CONFIG_SPUC_MAIN_LVGL_UI_CONTENT
    const uint32_t vcoal = diag2k2::g.visual_coalesced.Take().count;
    const uint32_t vstale = diag2k2::g.visual_stale.Take().count;
#else
    const uint32_t vcoal = 0, vstale = 0;
#endif
    int64_t vis_lat_max = 0;
    int superseded = 0, undrawn = 0, drawn = 0;
    for (size_t i = 0; i < g_requests.size(); ++i) {
        const auto& r = g_requests[i];
        if (r.status.empty())
            continue;
        const int64_t next = i + 1 < g_requests.size() ? g_requests[i + 1].t : INT64_MAX;
        bool found = false;
        for (const auto& [t, s] : statuses) {
            if (t >= r.t && t < next && s == r.status) {
                vis_lat_max = std::max(vis_lat_max, t - r.t);
                found = true;
                ++drawn;
                break;
            }
        }
        if (!found)
            (next == INT64_MAX ? undrawn : superseded) += 1;
    }
    std::string final_chat = display.chat.empty() ? "-" : display.chat;
    std::replace(final_chat.begin(), final_chat.end(), ' ', '_');
    std::printf(
        "scenario=%s pi=%d window_start_us=%lld main_wait_max_us=%lld main_wait_sum_us=%lld "
        "main_timeouts=%d rlat_max=%u clat_max=%u ing_wait_max=%u mmr_drop=%u mmr_depth_max=%u "
        "vdef=%u tskip=%u vrec_max=%u vrec_n=%u vis_lat_max_us=%lld vis_drawn=%d "
        "vis_superseded=%d vis_undrawn=%d hook_runs=%d bars=%d status_standby=%d dup_status=%d "
        "final_state=%d final_status=%s final_emotion=%s final_chat=%s audio_under_lvgl=%d "
        "lock_violations=%d old_epoch_processed=%d order_errors=%d vendor_warnings=%d "
        "c_invalidated=%u order_violations=%d fast_drawn=%d last_fast=%d alert_drawn=%d "
        "stale_drawn=%d vcoal=%u vstale=%u stale_after_reset=%d tagged_delivered=%d "
        "gates_entered=%d alert2_drawn=%d alert_order_violations=%d\n",
        scenario.c_str(), int(g_pi_model), (long long)window_start,
        (long long)display.main_wait_max_us.load(), (long long)display.main_wait_sum_us.load(),
        display.main_timeouts.load(), rlat.value, clat.value, wait.value,
        d.dropped - before.dropped, depth.value, vdef.hits, tskip.hits, vrec.value, vrec.count,
        (long long)vis_lat_max, drawn, superseded, undrawn, lvgl.hook_runs - hooks_before,
        display.status_bar_updates - bars_before, standby, dup_status, int(app.GetDeviceState()),
        display.status.c_str(), display.emotion.c_str(), final_chat.c_str(),
        audio_under_lvgl.load(), lock_violations.load(), e.old_epoch_processed.load(),
        e.order_errors.load(), afe.vendor_warnings.load(), d.fetch_invalidated, order_violations,
        fast_drawn, last_fast, alert_drawn, stale_drawn, vcoal, vstale,
        afe.stale_after_reset.load(), afe.tagged_delivered.load(), gates_entered, alert2_drawn,
        alert_order_violations);
    return 0;
}
