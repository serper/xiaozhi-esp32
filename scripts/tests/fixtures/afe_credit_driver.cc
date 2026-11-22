// Host driver for the production AFE fetch path (Phase 2K.1).
//
// Compiles the real Feed -> IngressTask -> FeedSynchronous -> ProcessingTask chain (and
// ResetInputSession/ApplyPendingReset/UpdateAecState/GetInputDiagnostics) against:
//  - a real event group (mutex + condition variable, FreeRTOS semantics used by the engine);
//  - a *synchronous* fake ESP-SR AFE modelled on the ESP-SR 2.4.7 esp_afe_sr_2mic disassembly:
//      feed():  own lock; spends the AEC/SE time in the caller; if the ring cannot take the
//               block -> "FEED full" warning, vTaskDelay(1), return 0 (block dropped);
//               otherwise writes feed/fetch chunks that are readable immediately, returns bytes.
//      fetch_with_delay(): own lock; sets data_size and ret_value = 0 *before* reading; on a
//               short read -> "Ringbuffer of AFE is empty" warning, ret_value = ESP_FAIL,
//               data_size left > 0, non-NULL result; fetch disabled -> vTaskDelay(3), NULL.
//      reset_buffer(): clears the ring.
//  - wall-clock time (FREERTOS_HZ = 100, so one tick = 10 ms).
// Every chunk carries the reset epoch it was written in and a sequence number, so the
// driver can prove that no pre-reset chunk is processed after a reset and that no valid
// chunk is lost. Built twice by the Python test: with and without
// CONFIG_SPUC_AFE_FETCH_CREDITS. Prints one line of key=value metrics for argv[1].
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "audio/mmr_ingress.h"
#if CONFIG_SPUC_AFE_FETCH_CREDITS
#include "audio/afe_fetch_credits.h"
#endif
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
static const Clock::time_point t0 = Clock::now();
static int64_t esp_timer_get_time() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count() +
           1'000'000;
}
#if CONFIG_SPUC_DIAG_2K2
// 2K.2-diag host shims: wall clock as esp_timer, thread CPU time as the run-time counter.
#include <time.h>
#include "audio/diag_2k2.h"
int64_t diag2k2::NowUs() { return esp_timer_get_time(); }
uint32_t diag2k2::SelfRunTime() {
    timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return uint32_t(uint64_t(ts.tv_sec) * 1000000u + uint64_t(ts.tv_nsec) / 1000u);
}
uint32_t diag2k2::SelfTag() { return 0x74736f68; }  // "host"
#endif

// ---- lock with owner tracking: no wait/SDK call may run while it is held -------------------
struct Mux {
    std::mutex m;
    std::atomic<std::thread::id> owner{};
    void lock() {
        m.lock();
        owner = std::this_thread::get_id();
    }
    void unlock() {
        owner = std::thread::id{};
        m.unlock();
    }
    bool mine() const { return owner.load() == std::this_thread::get_id(); }
};
using portMUX_TYPE = Mux;
#define portENTER_CRITICAL(p) (p)->lock()
#define portEXIT_CRITICAL(p) (p)->unlock()
#define pdMS_TO_TICKS(ms) ((ms) / 10)
using EventBits_t = unsigned;
using TaskHandle_t = int;
constexpr int pdTRUE = 1, pdFALSE = 0, portMAX_DELAY = -1, ESP_FAIL = -1;
constexpr bool kUseAfeForVoiceProcessing = true;
[[maybe_unused]] static const char* TAG = "AFE";

static std::atomic<bool> g_stop{false};
struct Stop {};
static Mux* g_engine_lock = nullptr;
static std::atomic<int> lock_violations{0};
static void AssertNoEngineLock() {
    if (g_engine_lock && g_engine_lock->mine())
        ++lock_violations;
}

// ---- event group -----------------------------------------------------------------------------
static std::mutex eg_mutex;
static std::condition_variable eg_cv;
static unsigned eg_bits = 0;
static unsigned xEventGroupGetBits(void*) {
    std::lock_guard l(eg_mutex);
    return eg_bits;
}
static void xEventGroupSetBits(void*, unsigned b) {
    std::lock_guard l(eg_mutex);
    eg_bits |= b;
    eg_cv.notify_all();
}
[[maybe_unused]] static void xEventGroupClearBits(void*, unsigned b) {
    std::lock_guard l(eg_mutex);
    eg_bits &= ~b;
}
static unsigned xEventGroupWaitBits(void*, unsigned want, int clear, int all, int ticks) {
    AssertNoEngineLock();
    std::unique_lock l(eg_mutex);
    auto ok = [&] { return all ? (eg_bits & want) == want : (eg_bits & want) != 0; };
    auto deadline = ticks < 0 ? Clock::time_point::max() : Clock::now() + ticks * 10ms;
    while (!ok() && !g_stop && Clock::now() < deadline)
        eg_cv.wait_until(l, std::min(deadline, Clock::now() + 5ms));
    if (g_stop)
        throw Stop{};
    unsigned bits = eg_bits;
    if (ok() && clear)
        eg_bits &= ~want;
    return bits;
}

// ---- task notifications (ingress task only) ---------------------------------------------------
static std::mutex nt_mutex;
static std::condition_variable nt_cv;
static unsigned nt_count = 0;
static std::atomic<int> notify_targets_other{0};
static void xTaskNotifyGive(int task) {
    if (task != 1)
        ++notify_targets_other;  // only the ingress task (handle 1) may be notified
    std::lock_guard l(nt_mutex);
    ++nt_count;
    nt_cv.notify_all();
}
static void ulTaskNotifyTake(int, int ticks) {
    std::unique_lock l(nt_mutex);
    nt_cv.wait_for(l, ticks * 10ms, [] { return nt_count > 0; });
    nt_count = 0;
}
static void vTaskDelay(int ticks) { std::this_thread::sleep_for(ticks * 10ms); }
static void vTaskSuspend(void*) {}
static std::atomic<int> own_warnings{0};
#define ESP_LOGW(tag, fmt, ...) \
    (void(tag), void(std::snprintf(nullptr, 0, fmt, __VA_ARGS__)), ++own_warnings)

// ---- synchronous fake ESP-SR AFE ---------------------------------------------------------------
struct Chunk {
    int epoch;  // number of ResetInputSession() calls when the chunk was written
    int seq;
};
struct Result {
    int ret_value = 0;
    int data_size = 0;
    Chunk chunk{};
};
static std::atomic<int> reset_requests{0};
struct FakeAfe {
    std::mutex feed_lock, fetch_lock, m;
    std::condition_variable cv;
    std::deque<Chunk> ring;
    size_t capacity = 8;   // chunks (4 feeds)
    int feed_cost_ms = 8;  // AEC + SE run inside feed(), in the caller
    int per_feed = 2;      // chunks written per accepted feed (feed 1024 / fetch 512)
    std::atomic<bool> null_mode{false}, reject_mode{false};
    std::atomic<int> short_every{0};  // >0: every Nth feed writes one chunk but returns > 0
    std::function<void()> after_write;
    std::atomic<int> feeds{0}, accepted{0}, rejected{0}, written{0}, cleared{0}, fetch_calls{0},
        vendor_warnings{0}, full_warnings{0}, resets{0}, seq{0};
    int get_feed_chunksize(void*) { return 1024; }
    int get_fetch_chunksize(void*) { return 512; }
    int feed(void*, const int16_t*) {
        AssertNoEngineLock();
        std::lock_guard fl(feed_lock);
        ++feeds;
        if (reject_mode) {  // e.g. not initialised: logs, waits, writes nothing
            ++rejected;
            vTaskDelay(1);
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(feed_cost_ms));
        {
            std::unique_lock l(m);
            if (ring.size() + per_feed > capacity) {
                l.unlock();
                ++rejected;
                ++full_warnings;  // "Ringbuffer of AFE(FEED) is full"
                vTaskDelay(1);
                return 0;
            }
            int n = per_feed;
            if (short_every > 0 && (accepted + 1) % short_every == 0)
                n = 1;  // injected accounting mismatch: fewer chunks than the geometry says
            for (int k = 0; k < n; ++k) {
                ring.push_back({reset_requests.load(), ++seq});
                ++written;
            }
            ++accepted;
            cv.notify_all();
        }
        if (after_write)
            after_write();
        return 2048;
    }
    Result* fetch_with_delay(void*, int ticks) {
        AssertNoEngineLock();
        static Result r;
        ++fetch_calls;
        if (null_mode) {
            vTaskDelay(3);
            return nullptr;
        }
        std::lock_guard fl(fetch_lock);
        r.data_size = 512 * 2;  // set before the read, exactly like ESP-SR 2.4.7
        r.ret_value = 0;
        std::unique_lock l(m);
        auto deadline = Clock::now() + ticks * 10ms;
        while (ring.empty() && !g_stop && Clock::now() < deadline)
            cv.wait_until(l, std::min(deadline, Clock::now() + 5ms));
        if (g_stop)
            throw Stop{};
        if (ring.empty()) {
            ++vendor_warnings;  // "Ringbuffer of AFE is empty, Please use feed() to write data"
            r.ret_value = ESP_FAIL;
            return &r;  // non-NULL, data_size still > 0
        }
        r.chunk = ring.front();
        ring.pop_front();
        return &r;
    }
    void reset_buffer(void*) {
        std::lock_guard l(m);
        cleared += int(ring.size());
        ring.clear();
        ++resets;
    }
} afe;

struct FakeCodec {
    int input_channels() const { return 3; }
    bool input_reference() const { return true; }
} codec;

// ---- engine shell (members used by the production methods) ------------------------------------
class AfeAudioEngine {
public:
    // Same values as afe_audio_engine.h (checked by the source-contract test).
    static constexpr unsigned kWakeWordEnabled = 1 << 0, kVoiceProcessingEnabled = 1 << 1,
                              kAfeActive = 1 << 2;
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    static constexpr EventBits_t kFetchWake = 1 << 3;
    static constexpr int kCreditFetchTimeoutMs = 20;
    static constexpr int kIdleWaitMs = 100;
    static constexpr int kPendingWorkWaitMs = 10;
    audio_ingress::FetchCredits fetch_credits_;
    bool credit_mode_ = false;
    audio_ingress::RateLimit fetch_warning_limit_;
    void WakeProcessing();
#endif
    audio_ingress::Queue queue;
    audio_ingress::Queue* ingress_ = &queue;
    Mux ingress_lock_;
    std::mutex input_buffer_mutex_;
    std::vector<int16_t> input_buffer_;
    int dummy_group = 0;
    void* event_group_ = &dummy_group;
    int ingress_task_ = 1;
    std::atomic<bool> ingress_stop_{false}, ingress_exited_{false}, reset_pending_{false},
        output_reset_pending_{false}, afe_control_dirty_{false};
    std::atomic<uint32_t> control_generation_{0};
    FakeAfe* afe_iface_ = &afe;
    void* afe_data_ = &dummy_group;
    FakeCodec* codec_ = &codec;
    bool is_speaking_ = false;
    // measurements
    std::atomic<int> results{0}, controls_applied{0}, old_epoch_processed{0}, order_errors{0},
        stall_ms{0};
    int last_seq = 0;
    void Feed(std::vector<int16_t>&&, AudioInputMetadata);
    void FeedSynchronous(std::vector<int16_t>&& data, uint32_t generation);
    void ResetInputSession();
    bool IngressCurrent(uint32_t);
    AudioIngressDiagnostics GetInputDiagnostics();
    void IngressTask();
    void ApplyPendingReset();
    void ProcessingTask();
    void UpdateAecState();
    void OutputRawAudio(const std::vector<int16_t>&) {}
    void ApplyAfeControls() { ++controls_applied; }
    void HandleWakeWordResult(Result*) {}
    void HandleVoiceResult(Result* r) {
        // A chunk written before the latest reset request must never be processed.
        if (r->chunk.epoch != reset_requests.load())
            ++old_epoch_processed;
        if (r->chunk.seq <= last_seq)
            ++order_errors;
        last_seq = r->chunk.seq;
        ++results;
        if (int ms = stall_ms.exchange(0))
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));  // slow consumer
    }
};
// @METHODS@

// ---- scenario runner ---------------------------------------------------------------------------
struct Producer {
    AfeAudioEngine& e;
    std::atomic<bool> run{false}, quit{false};
    uint32_t seq = 0;
    std::atomic<bool> fresh_session{false};
    std::thread t;
    explicit Producer(AfeAudioEngine& engine) : e(engine) {
        t = std::thread([this] {
            std::vector<int16_t> pcm(audio_ingress::Queue::kValues, 7);
            Clock::time_point start;
            int64_t start_us = 0, k = 0;
            while (!quit) {
                if (!run) {
                    std::this_thread::sleep_for(2ms);
                    continue;
                }
                if (fresh_session.exchange(false)) {
                    start = Clock::now();
                    start_us = esp_timer_get_time();
                    k = 0;
                }
                ++k;
                std::this_thread::sleep_until(start + k * 10ms);
                // Exact 10 ms spacing, always 5 ms in the past (sleep_until is never early),
                // so host scheduling jitter cannot create false gaps or "future" blocks.
                auto copy = pcm;
                e.Feed(std::move(copy), {start_us + k * 10000 - 5000, ++seq, true});
            }
        });
    }
    void Start() {
        fresh_session = true;
        run = true;
    }
    void Pause() { run = false; }
    ~Producer() {
        quit = true;
        t.join();
    }
};

static void Reset(AfeAudioEngine& e) {
    ++reset_requests;  // epoch first: chunks written from now on belong to the new session
    e.ResetInputSession();
}

int main(int argc, char** argv) {
    const std::string scenario = argc > 1 ? argv[1] : "steady";
    AfeAudioEngine e;
    g_engine_lock = &e.ingress_lock_;
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    // Mirrors Initialize(): exact 1024/512 ratio -> credit mode, 2 results per accepted feed.
    e.credit_mode_ = true;
    e.fetch_credits_ = audio_ingress::FetchCredits(2);
#endif
    if (scenario == "error")
        afe.null_mode = true;
    if (scenario == "desync")
        afe.short_every = 5;
    xEventGroupSetBits(e.event_group_,
                       AfeAudioEngine::kAfeActive | AfeAudioEngine::kVoiceProcessingEnabled);
    std::thread ingress([&] { e.IngressTask(); });
    std::thread processing([&] {
        try {
            e.ProcessingTask();
        } catch (const Stop&) {
        }
    });
    Producer producer(e);
    auto sleep_ms = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    long window_calls = -1, window_warnings = -1;
    int64_t reset_latency = -1, control_latency = -1;
    auto measure_reset = [&] {
        int before = afe.resets;
        auto start = esp_timer_get_time();
        Reset(e);
        while (afe.resets == before && esp_timer_get_time() - start < 1'000'000)
            sleep_ms(1);
        reset_latency = esp_timer_get_time() - start;
    };
    auto measure_control = [&] {
        int before = e.controls_applied;
        auto start = esp_timer_get_time();
        e.UpdateAecState();
        while (e.controls_applied == before && esp_timer_get_time() - start < 1'000'000)
            sleep_ms(1);
        control_latency = esp_timer_get_time() - start;
    };
    auto window = [&](int ms) {
        int c0 = afe.fetch_calls, w0 = afe.vendor_warnings;
        sleep_ms(ms);
        window_calls = afe.fetch_calls - c0;
        window_warnings = afe.vendor_warnings - w0;
    };
    // Every scenario starts with a session reset, as UpdateActiveState() does.
    Reset(e);
    sleep_ms(50);

    if (scenario == "steady" || scenario == "error" || scenario == "desync") {
        producer.Start();
        sleep_ms(1200);
        producer.Pause();
        sleep_ms(300);
    } else if (scenario == "idle") {
        window(600);  // AFE active, nothing captured: no fetch at all
        measure_reset();
        sleep_ms(30);
        measure_control();
    } else if (scenario == "stopresume") {
        producer.Start();
        sleep_ms(500);
        producer.Pause();
        sleep_ms(150);
        window(500);       // capture stopped: no fetch
        producer.Start();  // resumes with a time gap -> IngressTask gap reset
        sleep_ms(500);
        producer.Pause();
        sleep_ms(300);
    } else if (scenario == "full") {
        // Consumer stalls 400 ms -> the AFE ring fills -> feed() is rejected (returns 0).
        producer.Start();
        sleep_ms(300);
        e.stall_ms = 400;
        sleep_ms(900);
        producer.Pause();
        sleep_ms(300);
    } else if (scenario == "reject") {
        producer.Start();
        sleep_ms(300);
        afe.reject_mode = true;
        window(400);  // every feed() returns 0: no credit, so no fetch
        afe.reject_mode = false;
        sleep_ms(400);
        producer.Pause();
        sleep_ms(300);
    } else if (scenario == "streamreset") {
        producer.Start();
        sleep_ms(500);
        measure_reset();
        sleep_ms(300);
        measure_control();
        sleep_ms(400);
        producer.Pause();
        sleep_ms(300);
    } else if (scenario == "resetrace") {
        // A reset requested right after feed() wrote its chunks and before the engine credits
        // them: the credits and the chunks are pre-reset and must both disappear.
        std::atomic<int> armed{0};
        afe.after_write = [&] {
            if (armed.exchange(0)) {
                ++reset_requests;  // the chunks this feed just wrote are now pre-reset
                e.ResetInputSession();
            }
        };
        producer.Start();
        for (int i = 0; i < 10; ++i) {
            sleep_ms(110);
            armed = 1;
            int before = afe.resets;
            for (int w = 0; w < 400 && (armed || afe.resets == before); ++w)
                sleep_ms(1);
        }
        producer.Pause();
        sleep_ms(300);
        afe.after_write = {};
    }

    g_stop = true;
    e.ingress_stop_ = true;
    ingress.join();
    processing.join();
    auto d = e.GetInputDiagnostics();
    int pending;
    {
        std::lock_guard l(afe.m);
        pending = int(afe.ring.size());
    }
    std::printf(
        "scenario=%s feeds=%d accepted=%d rejected=%d written=%d cleared=%d results=%d "
        "pending=%d fetch_calls=%d vendor_warnings=%d full_warnings=%d resets=%d "
        "old_epoch_processed=%d order_errors=%d own_warnings=%d lock_violations=%d "
        "notify_other=%d mmr_dropped=%u mmr_expired=%u mmr_gaps=%u window_calls=%ld "
        "window_warnings=%ld reset_latency_us=%lld control_latency_us=%lld",
        scenario.c_str(), afe.feeds.load(), afe.accepted.load(), afe.rejected.load(),
        afe.written.load(), afe.cleared.load(), e.results.load(), pending, afe.fetch_calls.load(),
        afe.vendor_warnings.load(), afe.full_warnings.load(), afe.resets.load(),
        e.old_epoch_processed.load(), e.order_errors.load(), own_warnings.load(),
        lock_violations.load(), notify_targets_other.load(), d.dropped, d.expired,
        d.discontinuities, window_calls, window_warnings, (long long)reset_latency,
        (long long)control_latency);
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    std::printf(
        " c_feeds=%u c_rejects=%u c_attempts=%u c_results=%u c_timeouts=%u c_errors=%u "
        "c_stale=%u c_invalidated=%u c_warnings=%u",
        d.fetch_feeds, d.fetch_rejects, d.fetch_attempts, d.fetch_results, d.fetch_timeouts,
        d.fetch_errors, d.fetch_stale, d.fetch_invalidated, d.fetch_warnings);
#endif
#if CONFIG_SPUC_DIAG_2K2
    {
        auto feed = diag2k2::g.ingress_feed.Take();
        auto fetch = diag2k2::g.fetch.Take();
        auto voice = diag2k2::g.voice.Take();
        auto reset = diag2k2::g.reset.Take();
        auto rlat = diag2k2::g.reset_latency.Take();
        auto wait = diag2k2::g.ingress_wait.Take();
        auto depth = diag2k2::g.mmr_depth.Take();
        auto drop = diag2k2::g.mmr_drop.Take();
        std::printf(
            " d_feed_n=%u d_feed_max=%u d_fetch_n=%u d_voice_n=%u d_reset_n=%u d_rlat_n=%u "
            "d_wait_n=%u d_wait_max=%u d_depth_n=%u d_depth_max=%u d_drop=%u",
            feed.count, feed.value, fetch.count, voice.count, reset.count, rlat.count, wait.count,
            wait.value, depth.count, depth.value, drop.count);
    }
#endif
    std::printf("\n");
    return 0;
}
