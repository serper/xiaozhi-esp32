// P4 host regression: deterministic virtual-time simulation of the AFE ingress recovery.
//
// test_afe_recovery.py pastes the production AfeAudioEngine methods (Feed, FeedSynchronous,
// WakeProcessing, ResetInputSession, IngressCurrent, GetInputDiagnostics, IngressTask,
// ApplyPendingReset) at the METHODS marker and compiles this file once per recovery policy with
// the device flags (CONFIG_SPUC_ASYNC_CAPTURE, CONFIG_SPUC_AFE_FETCH_CREDITS) plus the P4 flags
// under test. FreeRTOS is replaced by a baton scheduler: one thread runs at a time and every
// blocking call advances a virtual clock, so each scenario is exactly reproducible.
//   capture     one 10 ms block (160 frames x 3 ch) every 10 ms -> production Feed()
//   afe_ingress production IngressTask() on its own thread
//   audio_afe   modelled step: ApplyPendingReset(); controls; credit-driven fetch of the fake
//               ring. Mirrors ProcessingTask (the source contract is checked by the test).
//   vendor AFE  feed() costs virtual time and checks the invariants on the PCM it receives.
// Invariants (counted, the test requires 0):
//   I1 splice_within   a 1024-frame chunk joins frames that were not consecutive at capture
//   I2 splice_no_reset consecutive chunks are discontinuous without a reset_buffer() between
//   I3 stale_fetch     a fetch returns a chunk written before the last reset_buffer()
//      credit_no_data  a credited fetch finds the ring empty (credit accounting out of step)
#include <algorithm>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "audio/afe_fetch_credits.h"
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
#include "audio/afe_recovery_diag.h"
#include "audio/afe_reset_epoch.h"
#endif
#include "audio/mmr_ingress.h"
#if CONFIG_SPUC_BARGEIN_DIAG
#include "audio/bargein_diag.h"
#endif

#ifndef CONFIG_SPUC_AFE_RECOVERY_PURGE_MS
#define POLICY_PURGE_MS 0
#else
#define POLICY_PURGE_MS CONFIG_SPUC_AFE_RECOVERY_PURGE_MS
#endif

// ------------------------------------------------------------------ virtual time + baton
static constexpr int64_t kInf = INT64_MAX / 4;
static constexpr unsigned kIngressWakeBit = 1u << 4;
static constexpr unsigned kFetchWakeBit = 1u << 3;
struct Sched {
    std::mutex m;
    std::condition_variable cv;
    bool turn = false, done = false;
    int64_t wake_at = kInf;
    bool on_notify = false, on_bit = false;
    unsigned notify = 0;
    unsigned bits = 0;  // event group bits other than the constant activity bits
    int64_t now = 0, t0 = 0;
    int64_t tick_phase = 0;
} S;
static int64_t NextTick(int64_t t, int ticks) {
    int64_t k = (t - S.tick_phase) / 10000 + 1;
    return S.tick_phase + (k + std::max(1, ticks) - 1) * 10000;
}
static void Block(int64_t wake_at, bool on_notify, bool on_bit) {  // ingress thread only
    std::unique_lock lk(S.m);
    S.wake_at = wake_at;
    S.on_notify = on_notify;
    S.on_bit = on_bit;
    S.turn = false;
    S.cv.notify_all();
    S.cv.wait(lk, [] { return S.turn; });
}
static bool IngressReady() {
    return (S.on_notify && S.notify > 0) || (S.on_bit && (S.bits & kIngressWakeBit)) ||
           S.now >= S.wake_at;
}
static void RunIngress() {
    std::unique_lock lk(S.m);
    S.turn = true;
    S.cv.notify_all();
    S.cv.wait(lk, [] { return !S.turn; });
}

// ------------------------------------------------------------------ FreeRTOS / IDF stubs
using EventBits_t = unsigned;
using TaskHandle_t = int;
using BaseType_t = int;
struct portMUX_TYPE {};
static int g_critical_depth = 0;
#define portENTER_CRITICAL(p) ((void)(p), ++g_critical_depth)
#define portEXIT_CRITICAL(p) ((void)(p), --g_critical_depth)
#define pdMS_TO_TICKS(ms) ((ms) / 10)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
constexpr int pdTRUE = 1, pdFALSE = 0, ESP_FAIL = -1;
static constexpr bool kUseAfeForVoiceProcessing = true;
static uint64_t g_wait_in_critical = 0;
static int64_t esp_timer_get_time() { return S.now; }
static unsigned g_active_bits = 0;
static unsigned xEventGroupGetBits(void*) { return g_active_bits | S.bits; }
static void xEventGroupClearBits(void*, unsigned bits) {
    g_active_bits &= ~bits;
    S.bits &= ~bits;
}
struct WakeFault {
    std::string mode = "none";  // none | lost | late | dup
    int64_t late_us = 30000, dup_period_us = 7000;
    int64_t pending_late_at = kInf;
} F;
static void xEventGroupSetBits(void*, unsigned bits) {
    if ((bits & kIngressWakeBit) && F.mode == "lost")
        bits &= ~kIngressWakeBit;  // the wake-up never arrives
    if ((bits & kIngressWakeBit) && F.mode == "late") {
        bits &= ~kIngressWakeBit;  // delivered late_us later
        F.pending_late_at = std::min(F.pending_late_at, S.now + F.late_us);
    }
    g_active_bits |= bits & 7u;  // wake-word / voice / kAfeActive
    S.bits |= bits & ~7u;
}
static unsigned xEventGroupWaitBits(void*, unsigned bits, int clear, int, int ticks) {
    // Only the ingress waits on the group in this harness (kIngressWake, P4 W).
    if (g_critical_depth)
        ++g_wait_in_critical;
    if (!(S.bits & bits))
        Block(NextTick(S.now, ticks), false, true);
    unsigned got = S.bits & bits;
    if (clear)
        S.bits &= ~bits;
    return got;
}
static void xTaskNotifyGive(int) { ++S.notify; }
static uint32_t ulTaskNotifyTake(int clear, int ticks) {
    if (g_critical_depth)
        ++g_wait_in_critical;
    if (S.notify == 0)
        Block(NextTick(S.now, ticks), true, false);
    uint32_t v = S.notify;
    if (v)
        S.notify = clear ? 0 : v - 1;
    return v;
}
static void vTaskDelay(int ticks) {
    if (g_critical_depth)
        ++g_wait_in_critical;
    Block(NextTick(S.now, ticks), false, false);
}
static void vTaskSuspend(void*) {}

// ------------------------------------------------------------------ scenario
struct Config {
    int64_t duration_us = 30'000'000;
    int64_t stage_us = 5000;    // capture end -> Feed()
    int64_t service_us = 1000;  // reset request -> audio_afe step
    int64_t feed_us = 45000;    // vendor feed() wall time per 1024-frame chunk
    int64_t jitter_us = 0;
    double ar = 0;
    int64_t ar_sd_us = 0;
    int64_t burst_a = -1, burst_b = -1, burst_us = 0;
    int64_t speak_us = 0, listen_us = 0, listen_feed_us = 48000;
    std::vector<uint32_t> lost;
    std::vector<int64_t> session_resets, controls, stops, deactivate, activate;
    std::vector<std::pair<int64_t, int64_t>> afe_stalls;
    uint32_t seq0 = 1;
    uint32_t epoch_seed = 0;
    bool epoch_seeded = false;
    unsigned seed = 1;
} C;
struct Stats {
    uint64_t captured = 0, fed_frames = 0, feeds = 0, resets = 0, rbusy = 0, fetches = 0;
    uint64_t splice_within = 0, splice_no_reset = 0, stale_fetch = 0, credit_no_data = 0;
    uint64_t controls_applied = 0;
    int64_t last_feed = -1, max_nofeed = 0, stop_requested = -1, stop_latency = -1;
    std::vector<int64_t> gap_times, feed_times;
    bool have_last = false;
    uint32_t last_seq = 0;
    int last_idx = 0;
    uint64_t resets_at_last_feed = 0;
    uint64_t fed_blocks = 0, fed_blocks_ge60 = 0;
    // UpdateActiveState scenarios: a vendor feed while kAfeActive is clear, or the first feed of
    // a re-activated session before a reset_buffer() served after the re-activation.
    uint64_t feed_inactive = 0, feed_before_session_reset = 0, activations = 0;
    bool awaiting_session_reset = false;
    uint64_t resets_at_activation = 0;
} T;
static std::map<uint32_t, int64_t> g_end;
static std::mt19937 g_rng;

static int64_t FeedCost() {
    int64_t base = C.feed_us;
    if (C.speak_us && ((S.now - S.t0) % (C.speak_us + C.listen_us)) >= C.speak_us)
        base = C.listen_feed_us;
    if (S.now - S.t0 >= C.burst_a && S.now - S.t0 < C.burst_b)
        base = C.burst_us;
    if (C.jitter_us) {
        std::uniform_int_distribution<int64_t> d(-C.jitter_us, C.jitter_us);
        base += d(g_rng);
    }
    if (C.ar_sd_us) {
        static double x = 0;
        std::normal_distribution<double> n(0.0, double(C.ar_sd_us));
        x = C.ar * x + n(g_rng);
        base += int64_t(x);
    }
    return std::clamp<int64_t>(base, 1000, 400000);
}
// Frame tag: mic1 = seq[14:0], mic2 = seq[29:15], ref = frame index | seq[31:30] << 8.
static uint32_t SeqOf(const int16_t* f) {
    return (uint32_t(uint16_t(f[0])) & 0x7fff) | ((uint32_t(uint16_t(f[1])) & 0x7fff) << 15) |
           (uint32_t((uint16_t(f[2]) >> 8) & 3) << 30);
}
static int IdxOf(const int16_t* f) { return uint16_t(f[2]) & 0xff; }
struct FakeCodec {
    int input_channels() const { return 3; }
};
struct RingEntry {
    uint64_t reset_epoch;
};
struct FakeAfe {
    std::deque<RingEntry> ring;  // ESP-SR output ring: 2 fetch chunks per accepted feed
    int get_feed_chunksize(void*) const { return 1024; }
    int get_fetch_chunksize(void*) const { return 512; }
    int reset_buffer(void*) {  // sr_rb_reset only (ESP-SR 2.4.7 disassembly)
        ++T.resets;
        ring.clear();
        return 1;
    }
    int feed(void*, const int16_t* in) {
        if (!(g_active_bits & (1u << 2)))
            ++T.feed_inactive;
        if (T.awaiting_session_reset) {
            if (T.resets == T.resets_at_activation)
                ++T.feed_before_session_reset;
            T.awaiting_session_reset = false;
        }
        for (int f = 0; f < 1024; ++f) {
            uint32_t seq = SeqOf(in + 3 * f);
            int idx = IdxOf(in + 3 * f);
            if (T.have_last) {
                bool next = (seq == T.last_seq && idx == T.last_idx + 1) ||
                            (seq == T.last_seq + 1 && idx == 0 && T.last_idx == 159);
                if (!next) {
                    if (f > 0)
                        ++T.splice_within;
                    else if (T.resets == T.resets_at_last_feed)
                        ++T.splice_no_reset;
                }
            }
            T.have_last = true;
            T.last_seq = seq;
            T.last_idx = idx;
            if (idx == 0 || f == 0) {
                auto it = g_end.find(seq);
                assert(it != g_end.end());
                int64_t age = S.now - it->second;
                ++T.fed_blocks;
                T.fed_blocks_ge60 += age >= 60000;
            }
        }
        T.resets_at_last_feed = T.resets;
        Block(S.now + FeedCost(), false, false);  // AEC/SE run in the caller
        ring.push_back({T.resets});
        ring.push_back({T.resets});
        ++T.feeds;
        T.fed_frames += 1024;
        if (T.last_feed >= 0)
            T.max_nofeed = std::max(T.max_nofeed, S.now - T.last_feed);
        T.last_feed = S.now;
        T.feed_times.push_back(S.now);
        return 1;
    }
};
static FakeAfe g_afe;
static FakeCodec g_codec;

class AfeAudioEngine {
public:
    static constexpr EventBits_t kWakeWordEnabled = 1 << 0;
    static constexpr EventBits_t kVoiceProcessingEnabled = 1 << 1;
    static constexpr EventBits_t kAfeActive = 1 << 2;
    static constexpr EventBits_t kFetchWake = kFetchWakeBit;
    static constexpr EventBits_t kIngressWake = kIngressWakeBit;
    audio_ingress::Queue queue_storage;
    audio_ingress::Queue* ingress_ = &queue_storage;
    portMUX_TYPE ingress_lock_;
    std::mutex input_buffer_mutex_;
    std::vector<int16_t> input_buffer_;
    void* event_group_ = this;
    int ingress_task_ = 1, processing_task_ = 2;
    std::atomic<bool> ingress_stop_{false}, ingress_exited_{false}, reset_pending_{false},
        output_reset_pending_{false}, afe_control_dirty_{false};
    std::atomic<uint32_t> control_generation_{0};
    FakeAfe* afe_iface_ = &g_afe;
    void* afe_data_ = this;
    FakeCodec* codec_ = &g_codec;
    bool credit_mode_ = true;
    audio_ingress::FetchCredits fetch_credits_{2};
    bool is_speaking_ = false;
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
    audio_ingress::ResetEpochs reset_epochs_;
#endif
    void OutputRawAudio(const std::vector<int16_t>&) {}
    void ApplyAfeControls() { ++T.controls_applied; }

    void Feed(std::vector<int16_t>&& data, AudioInputMetadata metadata);
    void FeedSynchronous(std::vector<int16_t>&& data, uint32_t generation);
    void WakeProcessing();
    void ResetInputSession();
    bool IngressCurrent(uint32_t generation);
    AudioIngressDiagnostics GetInputDiagnostics();
    void IngressTask();
    void ApplyPendingReset();
    void UpdateActiveState();

    // audio_afe step (mirrors ProcessingTask; ordering checked by the source contract test)
    void AfeStep() {
        ApplyPendingReset();
        if (afe_control_dirty_.exchange(false)) {
            ApplyAfeControls();
#if CONFIG_SPUC_AFE_RECOVERY_NOTIFY
            xEventGroupSetBits(event_group_, kIngressWake);
#endif
        }
        while (!reset_pending_.load()) {
            portENTER_CRITICAL(&ingress_lock_);
            unsigned outstanding = fetch_credits_.BeginFetchIfExpected();
            portEXIT_CRITICAL(&ingress_lock_);
            if (!outstanding)
                break;
            auto outcome = audio_ingress::FetchCredits::Outcome::Data;
            if (g_afe.ring.empty()) {
                ++T.credit_no_data;
                outcome = audio_ingress::FetchCredits::Outcome::Timeout;
            } else {
                if (g_afe.ring.front().reset_epoch != T.resets)
                    ++T.stale_fetch;
                g_afe.ring.pop_front();
                ++T.fetches;
            }
            portENTER_CRITICAL(&ingress_lock_);
            fetch_credits_.OnOutcome(outcome, outstanding);
            portEXIT_CRITICAL(&ingress_lock_);
        }
    }
};

// @METHODS@

static std::vector<int16_t> Pcm(uint32_t seq) {
    std::vector<int16_t> d(480);
    for (int i = 0; i < 160; ++i) {
        d[3 * i] = int16_t(seq & 0x7fff);
        d[3 * i + 1] = int16_t((seq >> 15) & 0x7fff);
        d[3 * i + 2] = int16_t(i | ((seq >> 30) << 8));
    }
    return d;
}
static std::vector<std::string> Split(const std::string& s, char c) {
    std::vector<std::string> out;
    size_t a = 0;
    while (a <= s.size()) {
        size_t b = s.find(c, a);
        if (b == std::string::npos)
            b = s.size();
        if (b > a)
            out.push_back(s.substr(a, b - a));
        a = b + 1;
    }
    return out;
}
static void Parse(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto eq = a.find('=');
        std::string k = a.substr(0, eq), v = a.substr(eq + 1);
        auto ms = [](const std::string& x) { return int64_t(std::stod(x) * 1000); };
        auto sec = [](const std::string& x) { return int64_t(std::stod(x) * 1e6); };
        if (k == "duration_s")
            C.duration_us = sec(v);
        else if (k == "feed_ms")
            C.feed_us = ms(v);
        else if (k == "jitter_ms")
            C.jitter_us = ms(v);
        else if (k == "ar")
            C.ar = std::stod(v);
        else if (k == "ar_sd_ms")
            C.ar_sd_us = ms(v);
        else if (k == "service_ms")
            C.service_us = ms(v);
        else if (k == "stage_ms")
            C.stage_us = ms(v);
        else if (k == "tick_phase_ms")
            S.tick_phase = ms(v);
        else if (k == "seed")
            C.seed = unsigned(std::stoul(v));
        else if (k == "seq0")
            C.seq0 = uint32_t(std::stoul(v));
        else if (k == "epoch0") {
            C.epoch_seed = uint32_t(std::stoul(v));
            C.epoch_seeded = true;
        } else if (k == "t0_s")
            S.t0 = sec(v);
        else if (k == "wake_fault")
            F.mode = v;
        else if (k == "burst") {
            auto p = Split(v, ':');
            C.burst_a = sec(p[0]);
            C.burst_b = sec(p[1]);
            C.burst_us = ms(p[2]);
        } else if (k == "turns") {
            auto p = Split(v, ':');
            C.speak_us = sec(p[0]);
            C.listen_us = sec(p[1]);
            C.listen_feed_us = ms(p[2]);
        } else if (k == "lost") {
            for (auto& x : Split(v, ',')) {
                auto p = Split(x, '-');
                uint32_t a0 = std::stoul(p[0]), b0 = p.size() > 1 ? std::stoul(p[1]) : a0;
                for (uint32_t s = a0; s <= b0; ++s)
                    C.lost.push_back(s);
            }
        } else if (k == "session") {
            for (auto& x : Split(v, ','))
                C.session_resets.push_back(sec(x));
        } else if (k == "controls") {
            for (auto& x : Split(v, ','))
                C.controls.push_back(sec(x));
        } else if (k == "stop") {
            C.stops.push_back(sec(v));
        } else if (k == "deactivate") {
            for (auto& x : Split(v, ','))
                C.deactivate.push_back(sec(x));
        } else if (k == "activate") {
            for (auto& x : Split(v, ','))
                C.activate.push_back(sec(x));
        } else if (k == "afe_stall") {
            for (auto& x : Split(v, ',')) {
                auto p = Split(x, ':');
                C.afe_stalls.push_back({sec(p[0]), sec(p[1])});
            }
        } else {
            std::fprintf(stderr, "unknown arg %s\n", k.c_str());
            std::exit(2);
        }
    }
    if (C.speak_us)
        for (int64_t t = C.speak_us; t < C.duration_us; t += C.speak_us + C.listen_us) {
            C.session_resets.push_back(t);
            if (t + C.listen_us < C.duration_us)
                C.session_resets.push_back(t + C.listen_us);
        }
    std::sort(C.session_resets.begin(), C.session_resets.end());
    std::sort(C.controls.begin(), C.controls.end());
    std::sort(C.deactivate.begin(), C.deactivate.end());
    std::sort(C.activate.begin(), C.activate.end());
    std::sort(C.lost.begin(), C.lost.end());
}

int main(int argc, char** argv) {
    Parse(argc, argv);
    g_rng.seed(C.seed);
    S.now = S.t0;
    g_active_bits = AfeAudioEngine::kAfeActive | AfeAudioEngine::kVoiceProcessingEnabled;
#if CONFIG_SPUC_BARGEIN_DIAG
    static bargein::Buffers bargein_buffers;
    bargein::g_buffers.store(&bargein_buffers);
#endif
    auto* e = new AfeAudioEngine();
    e->input_buffer_.reserve(1024 * 3 * 3 + 480);
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
    if (C.epoch_seeded)
        e->reset_epochs_.SeedForTest(C.epoch_seed);
#endif
    std::thread ingress([&] {
        {
            std::unique_lock lk(S.m);
            S.cv.wait(lk, [] { return S.turn; });
        }
        e->IngressTask();
        std::unique_lock lk(S.m);
        S.done = true;
        S.turn = false;
        S.cv.notify_all();
    });
    const int64_t end = S.t0 + C.duration_us;
    int64_t next_capture = S.t0 + 10000, next_afe = kInf, next_dup = kInf;
    if (F.mode == "dup")
        next_dup = S.t0 + F.dup_period_us;
    uint32_t seq = C.seq0, n = 0;
    size_t i_sess = 0, i_ctl = 0, i_stop = 0, i_off = 0, i_on = 0;
    auto stalled_until = [&](int64_t t) {
        for (auto& [a, b] : C.afe_stalls)
            if (t - S.t0 >= a && t - S.t0 < b)
                return S.t0 + b;
        return int64_t(-1);
    };
    auto rel = [&](const std::vector<int64_t>& v, size_t i) {
        return i < v.size() ? S.t0 + v[i] : kInf;
    };
    RunIngress();
    while (S.now < end && !S.done) {
        // audio_afe only runs while kAfeActive is set (ProcessingTask waits on it)
        const bool afe_active = g_active_bits & AfeAudioEngine::kAfeActive;
        bool work = afe_active && (e->reset_pending_.load() || e->afe_control_dirty_.load() ||
                                   (S.bits & kFetchWakeBit));
        if (work && next_afe == kInf)
            next_afe = S.now + C.service_us;
        int64_t t = std::min({next_capture, next_afe, next_dup, F.pending_late_at,
                              rel(C.session_resets, i_sess), rel(C.controls, i_ctl),
                              rel(C.stops, i_stop), rel(C.deactivate, i_off), rel(C.activate, i_on),
                              IngressReady() ? S.now : S.wake_at});
        S.now = std::max(S.now, t);
        if (S.now >= next_capture) {
            if (!std::binary_search(C.lost.begin(), C.lost.end(), n + 1)) {
                g_end[seq] = S.now - C.stage_us;
                e->Feed(Pcm(seq), {S.now - C.stage_us, seq, true});
                ++T.captured;
            }
            ++seq;  // wraps naturally (uint32)
            ++n;
            next_capture += 10000;
        }
        if (S.now >= rel(C.session_resets, i_sess)) {
            e->ResetInputSession();
            ++i_sess;
        }
        if (S.now >= rel(C.controls, i_ctl)) {
            e->afe_control_dirty_ = true;
            ++i_ctl;
        }
        if (S.now >= rel(C.deactivate, i_off)) {  // EnableVoiceProcessing(false), main task
            xEventGroupClearBits(e, AfeAudioEngine::kVoiceProcessingEnabled);
            e->UpdateActiveState();
            ++i_off;
        }
        if (S.now >= rel(C.activate, i_on)) {  // EnableVoiceProcessing(true), main task
            g_active_bits |= AfeAudioEngine::kVoiceProcessingEnabled;
            e->UpdateActiveState();
            T.awaiting_session_reset = true;
            T.resets_at_activation = T.resets;
            ++T.activations;
            ++i_on;
        }
        if (S.now >= rel(C.stops, i_stop)) {
            e->ingress_stop_ = true;
            T.stop_requested = S.now;
            ++i_stop;
        }
        if (S.now >= next_dup) {
            S.bits |= kIngressWakeBit;
            next_dup += F.dup_period_us;
        }  // spurious
        if (S.now >= F.pending_late_at) {
            S.bits |= kIngressWakeBit;
            F.pending_late_at = kInf;
        }
        if (S.now >= next_afe && !(g_active_bits & AfeAudioEngine::kAfeActive)) {
            next_afe = kInf;  // ProcessingTask is parked in xEventGroupWaitBits(kAfeActive)
        } else if (S.now >= next_afe) {
            int64_t until = stalled_until(S.now);
            if (until >= 0) {
                next_afe = until;
            } else {
                S.bits &= ~kFetchWakeBit;
                bool before = e->reset_pending_.load();
                e->AfeStep();
                if (before && e->reset_pending_.load())
                    ++T.rbusy;
                // production retries a deferred reset after kPendingWorkWaitMs (10 ms)
                next_afe = (e->reset_pending_.load() || e->afe_control_dirty_.load())
                               ? S.now + 10000
                               : kInf;
            }
        }
        if (!S.done && IngressReady()) {
            RunIngress();
            for (uint32_t g = e->ingress_->diagnostics.discontinuities; T.gap_times.size() < g;)
                T.gap_times.push_back(S.now);
            if (S.done && T.stop_requested >= 0)
                T.stop_latency = S.now - T.stop_requested;
        }
    }
    bool exited_in_run = S.done;
    e->ingress_stop_ = true;
    if (T.stop_requested < 0)
        T.stop_requested = S.now;
    while (!S.done) {
        S.now = std::max(S.now + 1000, std::min(S.wake_at, S.now + 10000));
        ++S.notify;
        S.bits |= kIngressWakeBit;
        RunIngress();
    }
    if (T.stop_latency < 0)
        T.stop_latency = S.now - T.stop_requested;
    ingress.join();

    auto d = e->GetInputDiagnostics();
    const double secs = C.duration_us / 1e6;
    int windows = int(secs / 5), storm = 0;
    std::vector<int> gw(windows + 1);
    for (auto t : T.gap_times) {
        auto w = (t - S.t0) / 5000000;
        if (w < windows)
            ++gw[w];
    }
    for (int i = 0; i < windows; ++i)
        storm += gw[i] >= 100;
    int episodes = 0;
    int64_t last = -1;
    for (auto t : T.gap_times) {
        if (last < 0 || t - last >= 1000000)
            ++episodes;
        last = t;
    }
    if (T.last_feed >= 0)
        T.max_nofeed = std::max(T.max_nofeed, std::min(end, S.now) - T.last_feed);
    std::printf(
        "{\"captured\":%llu,\"fed_frac\":%.4f,\"fed_ge60_frac\":%.4f,\"feeds\":%llu,\"resets\":%"
        "llu,"
        "\"expired\":%u,\"dropped\":%u,\"rejected\":%u,\"flushed\":%u,\"gaps\":%u,\"storm_"
        "windows\":%d,"
        "\"episodes_1s\":%d,\"max_nofeed_ms\":%lld,\"splice_within\":%llu,\"splice_no_reset\":%llu,"
        "\"stale_fetch\":%llu,\"credit_no_data\":%llu,\"wait_in_critical\":%llu,\"rbusy\":%llu,"
        "\"controls_applied\":%llu,\"stop_latency_ms\":%lld,\"exited_in_run\":%d,\"high_water\":%u,"
        "\"feed_inactive\":%llu,\"feed_before_session_reset\":%llu,\"activations\":%llu",
        (unsigned long long)T.captured, T.captured ? T.fed_frames / 160.0 / T.captured : 0.0,
        T.fed_blocks ? double(T.fed_blocks_ge60) / T.fed_blocks : 0.0, (unsigned long long)T.feeds,
        (unsigned long long)T.resets, d.expired, d.dropped, d.rejected, d.flushed,
        d.discontinuities, storm, episodes, (long long)(T.max_nofeed / 1000),
        (unsigned long long)T.splice_within, (unsigned long long)T.splice_no_reset,
        (unsigned long long)T.stale_fetch, (unsigned long long)T.credit_no_data,
        (unsigned long long)g_wait_in_critical, (unsigned long long)T.rbusy,
        (unsigned long long)T.controls_applied, (long long)(T.stop_latency / 1000),
        exited_in_run ? 1 : 0, d.high_water, (unsigned long long)T.feed_inactive,
        (unsigned long long)T.feed_before_session_reset, (unsigned long long)T.activations);
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
    const auto& g = audio_ingress::g_recovery;
    const uint32_t rec = g.recoveries.load();
    std::printf(
        ",\"p4_episodes\":%u,\"purged\":%u,\"recovery_timeouts\":%u,\"rst_req\":%u,\"rst_ok\":%u,"
        "\"recoveries\":%u,\"recovery_max_ms\":%.1f,\"recovery_avg_ms\":%.2f",
        unsigned(g.episodes.load()), unsigned(g.purged.load()), unsigned(g.timeouts.load()),
        unsigned(g.resets_requested.load()), unsigned(g.resets_served.load()), unsigned(rec),
        g.recovery_max_us.load() / 1000.0, rec ? g.recovery_sum_us.load() / 1000.0 / rec : 0.0);
#endif
#if CONFIG_SPUC_BARGEIN_DIAG
    {
        unsigned opened = 0, recovered = 0, lost = 0;
        const uint32_t head = bargein_buffers.events.Head();
        for (uint32_t i = 0; i < head; ++i) {
            bargein::EventRing::Record r;
            if (bargein_buffers.events.Read(i, r) != bargein::EventRing::Got::Ok) {
                ++lost;
                continue;
            }
            const auto ev = bargein::UnpackEvent(r);
            opened += ev.kind == bargein::kP4Open;
            recovered += ev.kind == bargein::kP4Recovered;
        }
        std::printf(",\"bi_open\":%u,\"bi_recovered\":%u,\"bi_lost\":%u", opened, recovered, lost);
    }
#endif
    std::printf("}\n");
    delete e;
    return 0;
}
