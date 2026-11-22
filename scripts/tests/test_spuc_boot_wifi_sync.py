"""Phase 2J.1: confirmation-driven Wi-Fi portal entry, simulated on the host.

The production headers session_close.h and boot_wifi_config_model.h and the production
DeviceStateMachine are compiled as they are. The Application main loop, the MQTT teardown
and the Wi-Fi tasks are simulated (same event order as Application::Run: network events are
handled before scheduled tasks, scheduled tasks run in FIFO batches).
"""

import pathlib
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
APP = ROOT / "main/application.cc"

PROGRAM = r"""
#include "boot_wifi_config_model.h"
#include "device_state_machine.h"
#include "session_close.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

using namespace spuc::boot_wifi;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

struct Sim;
struct AppEnv;

// Simulated device: real state machine, simulated main loop and other tasks.
struct Sim {
    DeviceStateMachine sm;
    bool protocol_alive = true, channel_open = false;
    int uaf = 0, destroyed = 0, created = 0, reboots = 0, nvs_writes = 0, recovered = 0;
    int close_calls = 0, release_calls = 0, portals = 0;
    int64_t now = 0, destroy_cost_ms = 0, timeout_at = -1;
    std::vector<std::pair<int64_t, std::function<void()>>> ext;
    std::deque<std::function<void()>> tasks;
    bool ev_disconnected = false, ev_connected = false;
    bool legacy_disconnect = false, close_stuck = false, refuse_portal_state = false;
    bool station_up = true, ap_up = false, config_mode = false;
    std::vector<std::string> ssids{"test-ssid"};
    std::vector<std::string> log;
    std::vector<Note> notes;
    std::function<void()> pre_release_hook;
    std::function<void()> during_destroy_hook;

    void Force(DeviceState s) { sm.TransitionTo(kDeviceStateStarting); Walk(s); }
    void Walk(DeviceState s) {
        // Reach any state through legal transitions only.
        if (sm.GetState() == s) return;
        if (sm.GetState() == kDeviceStateUnknown) sm.TransitionTo(kDeviceStateStarting);
        if (s == kDeviceStateStarting) return;
        if (s == kDeviceStateWifiConfiguring || s == kDeviceStateAudioTesting) {
            sm.TransitionTo(kDeviceStateWifiConfiguring);
            if (s == kDeviceStateAudioTesting) sm.TransitionTo(kDeviceStateAudioTesting);
            return;
        }
        sm.TransitionTo(kDeviceStateActivating);
        if (s == kDeviceStateActivating) return;
        sm.TransitionTo(kDeviceStateIdle);
        if (s == kDeviceStateIdle) return;
        if (s == kDeviceStateUpgrading) { sm.TransitionTo(kDeviceStateUpgrading); return; }
        if (s == kDeviceStateNotifying) { sm.TransitionTo(kDeviceStateNotifying); return; }
        sm.TransitionTo(kDeviceStateConnecting);
        if (s == kDeviceStateConnecting) return;
        sm.TransitionTo(kDeviceStateListening);
        if (s == kDeviceStateListening) return;
        sm.TransitionTo(kDeviceStateSpeaking);
    }
    void StartSession(DeviceState s) {  // Idle -> ... -> s with an open audio channel
        Walk(s);
        channel_open = (s == kDeviceStateConnecting || s == kDeviceStateListening ||
                        s == kDeviceStateSpeaking);
    }
    DeviceState state() { return sm.GetState(); }

    void AddExt(int64_t at, std::function<void()> fn) {
        ext.emplace_back(at, std::move(fn));
        std::stable_sort(ext.begin(), ext.end(), [](auto& a, auto& b) { return a.first < b.first; });
    }
    void Advance(int64_t ms) {
        const int64_t target = now + ms;
        while (!ext.empty() && ext.front().first <= target) {
            auto e = std::move(ext.front());
            ext.erase(ext.begin());
            now = e.first;
            e.second();
        }
        now = target;
    }
    void Schedule(std::function<void()> fn) { tasks.push_back(std::move(fn)); }

    void CloseChannelSim() {
        if (!protocol_alive) { ++uaf; return; }
        log.push_back("close_channel");
        if (close_stuck) return;
        channel_open = false;
        Schedule([this] { sm.TransitionTo(kDeviceStateIdle); });  // OnAudioChannelClosed
    }
    void HandleConnected() {
        if (state() == kDeviceStateStarting || state() == kDeviceStateWifiConfiguring) {
            sm.TransitionTo(kDeviceStateActivating);
            AddExt(now + 300, [this] {  // activation task: protocol is created again
                protocol_alive = true; ++created; log.push_back("protocol_created");
                Schedule([this] { sm.TransitionTo(kDeviceStateIdle); });
            });
        }
    }
    void HandleDisconnected() {
        const DeviceState st = state();
        if (legacy_disconnect) {  // the code before 2J.1
            if (st == kDeviceStateConnecting || st == kDeviceStateListening || st == kDeviceStateSpeaking) {
                if (!protocol_alive) ++uaf; else CloseChannelSim();
            }
            return;
        }
        switch (session_close::OnNetworkDisconnected(st, protocol_alive)) {
            case session_close::DisconnectAction::CloseChannel: CloseChannelSim(); break;
            case session_close::DisconnectAction::RecoverIdle: ++recovered; sm.TransitionTo(kDeviceStateIdle); break;
            default: break;
        }
    }
    void RunIteration() {  // order of Application::Run: network events, then scheduled tasks
        if (ev_connected) { ev_connected = false; HandleConnected(); }
        if (ev_disconnected) { ev_disconnected = false; HandleDisconnected(); }
        auto batch = std::move(tasks);
        tasks.clear();
        for (auto& t : batch) t();
    }
    void Pump() {
        for (int i = 0; i < 100 && (!tasks.empty() || ev_connected || ev_disconnected); ++i) RunIteration();
    }
    void Step(int64_t ms) {  // main loop services events while time passes
        for (int64_t t = 0; t < ms; t += 10) {
            Advance(10);
            if (timeout_at >= 0 && now >= timeout_at) {
                timeout_at = -1;
                Schedule([this] { TimeoutFire(); });
            }
            Pump();
        }
    }
    struct TimeoutEnv {
        Sim* s;
        bool config_mode_active() { return s->config_mode; }
        void stop_portal() { s->StopConfigAp(); }
        void note(Note n, DeviceState) { s->notes.push_back(n); }
    };
    void TimeoutFire() { TimeoutEnv env{this}; ClosePortalOnTimeout(env, state()); }
    void StopConfigAp() {  // WifiManager::StopConfigAp -> TryWifiConnect with the saved list
        log.push_back("stop_config_ap");
        ap_up = false; config_mode = false;
        AddExt(now + 2000, [this] { station_up = true; ev_connected = true; });
    }

    // Application API used by the board (same code as session_close.h through an Env).
    void CloseAudioSessionThen(std::function<void(bool)> done);
    void ReleaseProtocolThen(std::function<void(bool)> done);
};

struct AppEnv {
    Sim* s;
    DeviceState state() { return s->state(); }
    bool protocol_present() { return s->protocol_alive; }
    bool channel_open() { return s->protocol_alive && s->channel_open; }
    void stop_notification() { s->sm.TransitionTo(kDeviceStateIdle); }
    void close_channel() { s->CloseChannelSim(); }
    void reset_protocol() {
        s->log.push_back("reset_protocol");
        if (s->during_destroy_hook) s->during_destroy_hook();
        s->Advance(s->destroy_cost_ms);  // MQTT stop blocks the main task; other tasks run
        s->protocol_alive = false; s->channel_open = false; ++s->destroyed;
    }
    bool set_idle() { return s->sm.TransitionTo(kDeviceStateIdle); }
    void schedule(std::function<void()> fn) { s->Schedule(std::move(fn)); }
    void note(session_close::Note) {}
};

void Sim::CloseAudioSessionThen(std::function<void(bool)> done) {
    Schedule([this, done] { ++close_calls; session_close::CloseSession(AppEnv{this}, done); });
}
void Sim::ReleaseProtocolThen(std::function<void(bool)> done) {
    Schedule([this, done] {
        ++release_calls;
        if (pre_release_hook) pre_release_hook();
        session_close::ReleaseProtocol(AppEnv{this}, done);
    });
}

// Board side: what BootButton/SpucS3Board do on the device.
struct BoardEnv {
    Sim* s;
    DeviceState state() { return s->state(); }
    bool config_mode_active() { return s->config_mode; }
    void close_session(std::function<void(bool)> cb) { s->CloseAudioSessionThen(std::move(cb)); }
    void release_protocol(std::function<void(bool)> cb) { s->ReleaseProtocolThen(std::move(cb)); }
    void start_portal(std::function<void(bool)> cb) {  // BeginPortal task, priority 2
        Sim* sim = s;
        s->AddExt(s->now + 20, [sim, cb] {
            const bool ok = !sim->refuse_portal_state && sim->sm.TransitionTo(kDeviceStateWifiConfiguring);
            if (ok) {
                sim->station_up = false; sim->ev_disconnected = true;  // StopStation
                sim->ap_up = true; sim->config_mode = true; ++sim->portals;
                sim->log.push_back("portal");
            }
            sim->Schedule([cb, ok] { cb(ok); });
        });
    }
    void arm_timeout() { s->timeout_at = s->now + 600000; }
    void recover() { ++s->reboots; }
    void note(Note n, DeviceState) { s->notes.push_back(n); }
};

static bool Has(const std::vector<Note>& v, Note n) { for (auto x : v) if (x == n) return true; return false; }
static int Index(const std::vector<std::string>& v, const char* k) {
    for (size_t i = 0; i < v.size(); ++i) if (v[i] == k) return (int)i;
    return -1;
}

// Old behaviour (2J): ResetProtocol on the main task + a task that waits one second.
static void LegacyEnter(Sim& s) {
    s.legacy_disconnect = true;
    s.Schedule([&s] {  // Application::ResetProtocol lambda
        AppEnv env{&s};
        if (s.state() == kDeviceStateNotifying) env.stop_notification();
        if (env.channel_open()) env.close_channel();
        env.reset_protocol();
    });
    s.AddExt(s.now + 1000 + 150, [&s] {  // wifi_cfg_delay: 1 s, then StopStation (+150 ms)
        s.station_up = false; s.ev_disconnected = true;
        if (s.sm.TransitionTo(kDeviceStateWifiConfiguring)) { s.config_mode = true; }
        s.ap_up = true; s.log.push_back("portal");  // StartConfigAp runs regardless of the state
    });
}

static void OpenFrom(DeviceState st, int64_t cost, bool* ok_out = nullptr) {
    Sim s; s.destroy_cost_ms = cost; s.StartSession(st);
    BoardEnv env{&s}; PortalEntry<BoardEnv> entry(env);
    CHECK(entry.Request() == RequestResult::Started);
    s.Step(5000);
    CHECK(s.uaf == 0);
    CHECK(s.state() == kDeviceStateWifiConfiguring && s.ap_up && s.config_mode);
    CHECK(!s.protocol_alive && s.destroyed == 1 && s.portals == 1);
    CHECK(Index(s.log, "reset_protocol") >= 0 && Index(s.log, "portal") > Index(s.log, "reset_protocol"));
    if (st == kDeviceStateSpeaking || st == kDeviceStateListening)
        CHECK(Index(s.log, "close_channel") >= 0 && Index(s.log, "close_channel") < Index(s.log, "reset_protocol"));
    CHECK(!entry.busy() && s.timeout_at >= 0);
    CHECK(s.nvs_writes == 0 && s.ssids.size() == 1 && s.ssids[0] == "test-ssid" && s.reboots == 0);
    if (ok_out) *ok_out = true;
}

static void ImmediateClose() {
    for (auto st : {kDeviceStateIdle, kDeviceStateListening, kDeviceStateSpeaking}) OpenFrom(st, 0);
}
static void SlowMqttClose() {
    for (auto st : {kDeviceStateIdle, kDeviceStateListening, kDeviceStateSpeaking})
        for (int64_t cost : {200, 999, 1000, 1500, 3000, 12000}) OpenFrom(st, cost);
}
static void LegacyFlowReproducesTheRace() {
    // Negative control: the old sequence plus the old disconnect handler dereference a
    // destroyed protocol when the MQTT close takes longer than the fixed second.
    for (auto st : {kDeviceStateListening, kDeviceStateSpeaking}) {
        Sim fast; fast.StartSession(st); LegacyEnter(fast); fast.Step(3000);
        CHECK(fast.uaf == 0 && fast.state() == kDeviceStateWifiConfiguring);  // quick close: fine
        Sim slow; slow.destroy_cost_ms = 1500; slow.StartSession(st); LegacyEnter(slow); slow.Step(3000);
        CHECK(slow.uaf >= 1);                                   // crash path of 2J
        CHECK(slow.state() != kDeviceStateWifiConfiguring);     // and a portal without state
        // Guarding only the handler hides the crash but leaves the inconsistent state.
        Sim guard; guard.destroy_cost_ms = 1500; guard.StartSession(st); LegacyEnter(guard);
        guard.legacy_disconnect = false; guard.Step(3000);
        CHECK(guard.uaf == 0 && guard.state() != kDeviceStateWifiConfiguring && guard.ap_up);
        CHECK(!guard.config_mode);  // portal open but not tracked: stuck until reboot
    }
}
static void DisconnectDuringResetProtocol() {
    for (auto st : {kDeviceStateListening, kDeviceStateSpeaking}) {
        // Wi-Fi drops while the protocol is being destroyed.
        Sim s; s.destroy_cost_ms = 1500; s.StartSession(st);
        s.during_destroy_hook = [&s] { s.AddExt(s.now + 100, [&s] { s.ev_disconnected = true; }); };
        BoardEnv env{&s}; PortalEntry<BoardEnv> entry(env);
        CHECK(entry.Request() == RequestResult::Started);
        s.Step(6000);
        CHECK(s.uaf == 0 && s.state() == kDeviceStateWifiConfiguring && s.portals == 1);
        // Wi-Fi drops before the request is even processed.
        Sim t; t.StartSession(st); t.ev_disconnected = true;
        BoardEnv env2{&t}; PortalEntry<BoardEnv> entry2(env2);
        CHECK(entry2.Request() == RequestResult::Started);
        t.Step(6000);
        CHECK(t.uaf == 0 && t.state() == kDeviceStateWifiConfiguring && t.portals == 1);
    }
    // The handler itself, for every state, with and without a protocol.
    for (int i = 0; i <= (int)kDeviceStateFatalError; ++i) {
        auto st = (DeviceState)i;
        CHECK(session_close::OnNetworkDisconnected(st, false) != session_close::DisconnectAction::CloseChannel);
        bool active = st == kDeviceStateConnecting || st == kDeviceStateListening || st == kDeviceStateSpeaking;
        CHECK((session_close::OnNetworkDisconnected(st, false) == session_close::DisconnectAction::RecoverIdle) == active);
        CHECK((session_close::OnNetworkDisconnected(st, true) == session_close::DisconnectAction::CloseChannel) == active);
    }
    // Protocol already gone while the state still shows a session: repaired, not dereferenced.
    Sim u; u.StartSession(kDeviceStateSpeaking); u.protocol_alive = false; u.ev_disconnected = true; u.Step(100);
    CHECK(u.uaf == 0 && u.state() == kDeviceStateIdle && u.recovered == 1);
}
static void RepeatedPresses() {
    Sim s; s.destroy_cost_ms = 1500; s.StartSession(kDeviceStateSpeaking);
    BoardEnv env{&s}; PortalEntry<BoardEnv> entry(env);
    CHECK(entry.Request() == RequestResult::Started);
    CHECK(entry.Request() == RequestResult::IgnoredBusy);
    CHECK(entry.Request() == RequestResult::IgnoredBusy);
    s.Step(6000);
    CHECK(s.close_calls == 1 && s.release_calls == 1 && s.portals == 1 && s.destroyed == 1 && s.uaf == 0);
    // Portal open: another request is ignored and touches nothing.
    CHECK(entry.Request() == RequestResult::IgnoredState);
    s.Step(500);
    CHECK(s.close_calls == 1 && s.release_calls == 1 && s.portals == 1);
    CHECK(Has(s.notes, Note::IgnoredBusy) && Has(s.notes, Note::IgnoredState));
}
static void SpeakingListeningNotifying() {
    OpenFrom(kDeviceStateSpeaking, 1200);
    OpenFrom(kDeviceStateListening, 1200);
    OpenFrom(kDeviceStateNotifying, 1200);
    OpenFrom(kDeviceStateStarting, 0);
}
static void OtaAndActivationAreIgnored() {
    for (auto st : {kDeviceStateUpgrading, kDeviceStateActivating, kDeviceStateConnecting,
                    kDeviceStateWifiConfiguring, kDeviceStateAudioTesting}) {
        Sim s;
        s.StartSession(st);
        BoardEnv env{&s}; PortalEntry<BoardEnv> entry(env);
        const DeviceState before = s.state();
        CHECK(entry.Request() == RequestResult::IgnoredState);
        s.Step(3000);
        CHECK(s.close_calls == 0 && s.release_calls == 0 && s.destroyed == 0 && s.protocol_alive);
        CHECK(s.state() == before && s.portals == 0 && s.station_up && !entry.busy());
    }
}
static void CancelWithoutTouchingData() {
    // The close does not complete: nothing is destroyed, nothing is written, retry works.
    Sim s; s.StartSession(kDeviceStateSpeaking); s.close_stuck = true;
    BoardEnv env{&s}; PortalEntry<BoardEnv> entry(env);
    CHECK(entry.Request() == RequestResult::Started);
    s.Step(3000);
    CHECK(Has(s.notes, Note::CloseFailed) && !entry.busy());
    CHECK(s.protocol_alive && s.destroyed == 0 && s.release_calls == 0 && s.portals == 0);
    CHECK(s.state() == kDeviceStateSpeaking && s.station_up && !s.ap_up && s.reboots == 0);
    CHECK(s.nvs_writes == 0 && s.ssids.size() == 1 && s.ssids[0] == "test-ssid" && s.uaf == 0);
    s.close_stuck = false;
    CHECK(entry.Request() == RequestResult::Started);
    s.Step(5000);
    CHECK(s.state() == kDeviceStateWifiConfiguring && s.portals == 1 && s.uaf == 0);

    // A new session starts between the close and the release: cancel, protocol intact.
    Sim t; t.StartSession(kDeviceStateSpeaking);
    t.pre_release_hook = [&t] { t.sm.TransitionTo(kDeviceStateConnecting); };  // wake word
    BoardEnv env2{&t}; PortalEntry<BoardEnv> entry2(env2);
    CHECK(entry2.Request() == RequestResult::Started);
    t.Step(3000);
    CHECK(Has(t.notes, Note::ReleaseFailed) && t.protocol_alive && t.destroyed == 0 && t.portals == 0);
    CHECK(t.uaf == 0 && !entry2.busy() && t.station_up && t.nvs_writes == 0);

    // The channel is reopened between the close and the release.
    Sim u; u.StartSession(kDeviceStateSpeaking);
    u.pre_release_hook = [&u] { u.sm.TransitionTo(kDeviceStateConnecting); u.sm.TransitionTo(kDeviceStateListening); u.channel_open = true; };
    BoardEnv env3{&u}; PortalEntry<BoardEnv> entry3(env3);
    entry3.Request(); u.Step(3000);
    CHECK(Has(u.notes, Note::ReleaseFailed) && u.protocol_alive && u.portals == 0 && !entry3.busy());

    // The state machine refuses the portal after the protocol was released: restart, NVS kept.
    Sim v; v.refuse_portal_state = true; v.StartSession(kDeviceStateListening);
    BoardEnv env4{&v}; PortalEntry<BoardEnv> entry4(env4);
    entry4.Request(); v.Step(3000);
    CHECK(Has(v.notes, Note::PortalStartFailed) && v.reboots == 1 && v.station_up && !v.ap_up);
    CHECK(v.nvs_writes == 0 && v.ssids.size() == 1 && v.uaf == 0 && !entry4.busy());
}
static void TimeoutReturnsToSavedNetwork() {
    Sim s; s.destroy_cost_ms = 800; s.StartSession(kDeviceStateSpeaking);
    BoardEnv env{&s}; PortalEntry<BoardEnv> entry(env);
    entry.Request(); s.Step(3000);
    CHECK(s.config_mode && s.state() == kDeviceStateWifiConfiguring && !s.station_up);
    s.Step(590000);
    CHECK(s.config_mode && s.ap_up);                      // still waiting for the user
    s.Step(12000);                                        // 600 s after the portal started
    CHECK(Has(s.notes, Note::TimeoutClosing) && !s.config_mode && !s.ap_up);
    s.Step(5000);
    CHECK(s.station_up && s.created == 1 && s.protocol_alive && s.state() == kDeviceStateIdle);
    CHECK(s.nvs_writes == 0 && s.ssids.size() == 1 && s.ssids[0] == "test-ssid" && s.uaf == 0);

    // The user finished first: the timeout finds the portal closed and does nothing.
    Sim t; t.StartSession(kDeviceStateIdle);
    BoardEnv env2{&t}; PortalEntry<BoardEnv> entry2(env2);
    entry2.Request(); t.Step(3000);
    t.Step(100000); t.StopConfigAp(); t.Step(5000);       // /exit from the portal
    CHECK(t.state() == kDeviceStateIdle && t.created == 1);
    t.Step(600000);
    CHECK(Has(t.notes, Note::TimeoutIgnored) && !Has(t.notes, Note::TimeoutClosing) && t.station_up);
    // A new request after recovery works again, and rearms the timeout.
    CHECK(entry2.Request() == RequestResult::Started);
    t.Step(5000);
    CHECK(t.config_mode && t.timeout_at >= 0 && t.uaf == 0);
}
static void ClosureTables() {
    using namespace session_close;
    CHECK(VerifyClosed(kDeviceStateIdle, false) == Verdict::Closed);
    CHECK(VerifyClosed(kDeviceStateStarting, false) == Verdict::Closed);
    for (auto st : {kDeviceStateConnecting, kDeviceStateListening, kDeviceStateSpeaking})
        CHECK(VerifyClosed(st, false) == Verdict::ForceIdle && VerifyClosed(st, true) == Verdict::Failed);
    for (auto st : {kDeviceStateNotifying, kDeviceStateActivating, kDeviceStateUpgrading,
                    kDeviceStateWifiConfiguring, kDeviceStateAudioTesting, kDeviceStateFatalError, kDeviceStateUnknown})
        CHECK(VerifyClosed(st, false) == Verdict::Failed);
    CHECK(CanReleaseProtocol(kDeviceStateIdle) && CanReleaseProtocol(kDeviceStateStarting));
    for (auto st : {kDeviceStateConnecting, kDeviceStateListening, kDeviceStateSpeaking, kDeviceStateNotifying,
                    kDeviceStateUpgrading, kDeviceStateActivating, kDeviceStateWifiConfiguring})
        CHECK(!CanReleaseProtocol(st));
}

int main(int argc, char** argv) {
    struct { const char* name; void (*fn)(); } cases[] = {
        {"immediate", ImmediateClose}, {"slow", SlowMqttClose}, {"legacy", LegacyFlowReproducesTheRace},
        {"disconnect", DisconnectDuringResetProtocol}, {"repeat", RepeatedPresses},
        {"states", SpeakingListeningNotifying}, {"ota", OtaAndActivationAreIgnored},
        {"cancel", CancelWithoutTouchingData}, {"timeout", TimeoutReturnsToSavedNetwork},
        {"tables", ClosureTables},
    };
    for (auto& c : cases) if (argc == 2 && !std::strcmp(argv[1], c.name)) { c.fn(); return 0; }
    return 2;
}
"""

ESP_LOG_STUB = """#pragma once
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
"""

CASES = ["immediate", "slow", "legacy", "disconnect", "repeat", "states", "ota", "cancel", "timeout", "tables"]


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class PortalEntrySimulationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = pathlib.Path(cls.tmp.name)
        (tmp / "stub").mkdir()
        (tmp / "stub/esp_log.h").write_text(ESP_LOG_STUB)
        (tmp / "sim.cc").write_text("#include <algorithm>\n" + PROGRAM)
        cls.binary = tmp / "sim"
        subprocess.run([
            "c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(tmp / "stub"),
            "-I", str(ROOT / "main"), "-I", str(BOARD), str(tmp / "sim.cc"),
            str(ROOT / "main/device_state_machine.cc"), "-o", str(cls.binary)],
            check=True, timeout=180)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, name):
        subprocess.run([str(self.binary), name], check=True, timeout=60)

    def test_immediate_close(self):
        self.run_case("immediate")

    def test_slow_mqtt_close_over_one_second(self):
        self.run_case("slow")

    def test_old_sequence_reproduces_the_race_and_both_fixes_are_needed(self):
        self.run_case("legacy")

    def test_disconnect_during_reset_protocol(self):
        self.run_case("disconnect")

    def test_repeated_presses(self):
        self.run_case("repeat")

    def test_speaking_listening_notifying_and_starting(self):
        self.run_case("states")

    def test_ota_activation_and_other_states_are_ignored(self):
        self.run_case("ota")

    def test_cancellation_leaves_protocol_and_nvs_untouched(self):
        self.run_case("cancel")

    def test_portal_timeout_returns_to_saved_network(self):
        self.run_case("timeout")

    def test_verification_tables(self):
        self.run_case("tables")

    def test_every_case_is_registered(self):
        self.assertEqual(set(CASES), set(re.findall(r'\{"(\w+)", \w+\}', PROGRAM)))


def strip(source):
    source = re.sub(r'R"\((?:.|\n)*?\)"', '""', source)
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
    source = re.sub(r"//[^\n]*", "", source)
    source = re.sub(r'"(?:\\.|[^"\\\n])*"', '""', source)
    return re.sub(r"'(?:\\.|[^'\\\n])'", "''", source)


def functions(source, owner):
    """Return {name: body} for member functions `owner::name(...) {...}`."""
    text = strip(source)
    found = {}
    pattern = re.compile(rf"^[\w:<>,\s\*&~]+\s+{owner}::(\w+)\s*\([^;{{]*?\)\s*(?:const)?\s*\{{", re.M)
    for match in pattern.finditer(text):
        depth, i = 0, match.end() - 1
        while True:
            depth += text[i] == "{"
            depth -= text[i] == "}"
            i += 1
            if depth == 0:
                break
        found[match.group(1)] = text[match.end() - 1:i]
    return found


GUARD = re.compile(r"!\s*protocol_\b(?!\s*->)|\bprotocol_\s*&&|&&\s*protocol_\s*\)|protocol_\s*!=\s*nullptr|if\s*\(\s*protocol_\s*\)")
DEREF = re.compile(r"protocol_\s*->")


class ProtocolDereferenceAuditTests(unittest.TestCase):
    ALLOWED_UNGUARDED = {
        # protocol_ is assigned (make_unique) in the same function before any use.
        "InitializeProtocol",
    }

    def test_every_protocol_dereference_in_application_is_guarded(self):
        bodies = functions(APP.read_text(), "Application")
        self.assertIn("HandleNetworkDisconnectedEvent", bodies)
        audited = []
        for name, body in bodies.items():
            match = DEREF.search(body)
            if not match:
                continue
            audited.append(name)
            if name in self.ALLOWED_UNGUARDED:
                continue
            guard = GUARD.search(body)
            self.assertTrue(guard and guard.start() < match.start(),
                            f"{name}: protocol_-> without a preceding null check")
        for name in ("HandleNetworkDisconnectedEvent", "BeginWakeWordInvoke", "ContinueOpenAudioChannel",
                     "ContinueWakeWordInvoke", "StartListeningAudio", "HandleToggleChatEvent",
                     "HandleStartListeningEvent", "HandleStopListeningEvent", "HandleWakeWordDetectedEvent"):
            self.assertIn(name, bodies)
        self.assertGreaterEqual(len(audited), 8)

    def test_disconnect_handler_derefs_only_in_the_close_case(self):
        body = functions(APP.read_text(), "Application")["HandleNetworkDisconnectedEvent"]
        self.assertIn("session_close::OnNetworkDisconnected(state, protocol_ != nullptr)", body)
        derefs = [m.start() for m in DEREF.finditer(body)]
        self.assertEqual(len(derefs), 1)
        case_close = body.index("DisconnectAction::CloseChannel")
        case_recover = body.index("DisconnectAction::RecoverIdle")
        self.assertTrue(case_close < derefs[0] < case_recover)
        self.assertIn("SetDeviceState(kDeviceStateIdle)", body[case_recover:])  # repaired, and logged
        self.assertIn("ESP_LOGW", body[case_recover:])

    def test_new_application_api_is_scheduled_and_never_waits(self):
        source = APP.read_text()
        bodies = functions(source, "Application")
        for name, helper in (("CloseAudioSessionThen", "CloseSession"), ("ReleaseProtocolThen", "ReleaseProtocol")):
            self.assertIn("Schedule(", bodies[name])
            self.assertIn(f"session_close::{helper}(", bodies[name])
        env = source[source.index("struct ApplicationSessionEnv"):source.index("void Application::CloseAudioSessionThen")]
        self.assertNotRegex(strip(env), r"vTaskDelay|xEventGroupWaitBits|xSemaphoreTake|sleep|wait_for|portMAX_DELAY")
        # The legacy ResetProtocol() is unchanged for the other boards.
        legacy = bodies["ResetProtocol"]
        self.assertEqual(legacy.count("protocol_.reset()"), 1)
        self.assertIn("Schedule(", legacy)


class NoFixedWaitContractTests(unittest.TestCase):
    WAITS = re.compile(r"vTaskDelay|usleep|\bsleep|esp_rom_delay|xEventGroupWaitBits|xSemaphoreTake|"
                       r"std::this_thread|wait_for|wait_until|condition_variable|portMAX_DELAY|"
                       r"esp_timer_start_once\(\s*\w+\s*,\s*\d{1,7}\s*\)")

    def test_headers_contain_no_waits(self):
        for path in (ROOT / "main/session_close.h", BOARD / "boot_wifi_config_model.h"):
            self.assertNotRegex(strip(path.read_text()), self.WAITS, path.name)

    def test_poll_callback_only_samples_debounces_and_schedules(self):
        glue = strip((BOARD / "boot_wifi_config_button.h").read_text())
        poll = glue[glue.index("static void Poll("):glue.index("void HandleTrigger()")]
        for needed in ("gpio_get_level", "detector_.Sample", "Schedule("):
            self.assertIn(needed, poll)
        for forbidden in ("EnterWifiConfigMode", "Request(", "CloseAudioSessionThen", "ReleaseProtocolThen",
                          "xTaskCreate", "StopStation", "StartConfigAp", "StopConfigAp", "Reboot"):
            self.assertNotIn(forbidden, poll)
        self.assertNotRegex(poll, self.WAITS)

    def test_sync_branch_never_calls_the_fixed_delay_procedure(self):
        glue = (BOARD / "boot_wifi_config_button.h").read_text()
        trigger = strip(glue)
        trigger = trigger[trigger.index("void HandleTrigger()"):trigger.index("void ArmConfigTimeout()")]
        sync, _, legacy = trigger.partition("#else")
        self.assertIn("entry_.Request()", sync)
        self.assertNotIn("EnterWifiConfigMode", sync)
        self.assertIn("EnterWifiConfigMode", legacy)  # 2J path stays available behind the flag
        env = strip(glue)
        env = env[env.index("struct Env {"):env.index("WifiBoard& board_;")]
        self.assertNotIn("EnterWifiConfigMode", env)
        self.assertNotRegex(env, self.WAITS)

    def test_begin_portal_has_no_delay_and_orders_state_before_station_stop(self):
        board = strip((BOARD / "spuc_s3_board.cc").read_text())
        body = board[board.index("void BeginPortal("):board.index("#if CONFIG_SPUC_BOOT_WIFI_CONFIG\n    spuc::boot_wifi::BootButton")]
        self.assertNotRegex(body, self.WAITS)
        self.assertNotIn("EnterWifiConfigMode", body)
        order = [body.index(x) for x in ("SetDeviceState(kDeviceStateWifiConfiguring)", "StopStation()",
                                         "StartWifiConfigMode()", "->done(ok)")]
        self.assertEqual(order, sorted(order))
        self.assertIn("vTaskDelete(nullptr)", body)

    def test_nothing_in_the_new_path_erases_or_rewrites_credentials(self):
        destructive = re.compile(r"nvs_flash_erase|nvs_erase|nvs_set|esp_wifi_restore|SsidManager|RemoveSsid|AddSsid|"
                                 r"\bClear\s*\(|SystemReset|FactoryReset|esp_partition_erase|EraseAll")
        for path in (ROOT / "main/session_close.h", BOARD / "boot_wifi_config_model.h",
                     BOARD / "boot_wifi_config_button.h"):
            self.assertIsNone(destructive.search(strip(path.read_text())), path.name)
        board = strip((BOARD / "spuc_s3_board.cc").read_text())
        self.assertIsNone(destructive.search(board[board.index("void BeginPortal("):]))
        app = functions(APP.read_text(), "Application")
        for name in ("CloseAudioSessionThen", "ReleaseProtocolThen", "HandleNetworkDisconnectedEvent"):
            self.assertIsNone(destructive.search(app[name]), name)


if __name__ == "__main__":
    unittest.main()
