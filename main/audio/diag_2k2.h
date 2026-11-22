#pragma once
// 2K.2-diag: lightweight timing counters for the SPuC S3 board (CONFIG_SPUC_DIAG_2K2).
//
// Purpose: locate the ~300 ms stalls seen while a session closes and tell CPU starvation,
// blocking and upstream UDP loss apart, WITHOUT changing behaviour. Rules:
//  - every update is a handful of relaxed 32-bit atomics: no mutex, no allocation, no log;
//  - a background reporter (priority 0, idle time only) prints and resets the windows every
//    five seconds; nothing is printed per frame or per packet;
//  - durations are wall-clock microseconds; "at" is the start of the measured interval in
//    esp_timer milliseconds (the report prints esp_timer and log time together for mapping);
//  - for CPU-bound operations "aux" carries the change of the caller's FreeRTOS run-time
//    counter across the operation. The kernel updates that counter only when the task is
//    switched out, so aux == 0 proves the task ran without being switched out (the duration
//    is CPU plus ISR time) and aux > 0 means it was preempted or blocked at least once.
//    It is a discriminator, not a CPU-time measurement.
//  - a peak's value/at/aux are written one after another; a concurrent larger peak in the
//    same window can pair a value with another peak's timestamp. Accepted for diagnostics.
#include <atomic>
#include <cstdint>

#ifdef ESP_PLATFORM
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

namespace diag2k2 {

#ifdef ESP_PLATFORM
inline int64_t NowUs() { return esp_timer_get_time(); }
// Run-time counter of the calling task (µs, esp_timer based, updated on switch-out).
inline uint32_t SelfRunTime() {
    TaskStatus_t status;
    vTaskGetInfo(nullptr, &status, pdFALSE, eRunning);
    return uint32_t(status.ulRunTimeCounter);
}
// First four characters of the calling task's name, packed for the report.
inline uint32_t SelfTag() {
    const char* name = pcTaskGetName(nullptr);
    uint32_t tag = 0;
    for (int i = 0; i < 4 && name != nullptr && name[i] != '\0'; ++i)
        tag |= uint32_t(uint8_t(name[i])) << (8 * i);
    return tag;
}
#else
// Host tests provide these.
int64_t NowUs();
uint32_t SelfRunTime();
uint32_t SelfTag();
#endif

inline uint32_t Ms(int64_t us) { return uint32_t(us / 1000); }
inline uint32_t Clamp(int64_t us) {
    return us <= 0 ? 0 : us >= int64_t(UINT32_MAX) ? UINT32_MAX : uint32_t(us);
}

// Per-window maximum (with its start time and aux word), number of samples and number of
// samples at or above a "slow" threshold.
class Peak {
public:
    struct Snapshot {
        uint32_t value = 0, at_ms = 0, aux = 0, count = 0, slow = 0, switched = 0;
    };
    explicit constexpr Peak(uint32_t slow_threshold = UINT32_MAX)
        : slow_threshold_(slow_threshold) {}

    void Record(uint32_t value, int64_t start_us, uint32_t aux = 0, bool switched = false) {
        count_.fetch_add(1, std::memory_order_relaxed);
        if (value >= slow_threshold_)
            slow_.fetch_add(1, std::memory_order_relaxed);
        if (switched)
            switched_.fetch_add(1, std::memory_order_relaxed);
        uint32_t current = value_.load(std::memory_order_relaxed);
        while (value > current) {
            if (value_.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
                at_ms_.store(Ms(start_us), std::memory_order_relaxed);
                aux_.store(aux, std::memory_order_relaxed);
                break;
            }
        }
    }
    Snapshot Take() {
        Snapshot s;
        s.at_ms = at_ms_.load(std::memory_order_relaxed);
        s.aux = aux_.load(std::memory_order_relaxed);
        s.value = value_.exchange(0, std::memory_order_relaxed);
        s.count = count_.exchange(0, std::memory_order_relaxed);
        s.slow = slow_.exchange(0, std::memory_order_relaxed);
        s.switched = switched_.exchange(0, std::memory_order_relaxed);
        return s;
    }

private:
    uint32_t slow_threshold_;
    std::atomic<uint32_t> value_{0}, at_ms_{0}, aux_{0}, count_{0}, slow_{0}, switched_{0};
};

// Per-window event count with the first and last time it happened.
class Events {
public:
    struct Snapshot {
        uint32_t count = 0, hits = 0, first_ms = 0, last_ms = 0, total = 0;
    };
    // n = weight (e.g. missing packets); hits counts calls.
    void Hit(int64_t now_us, uint32_t n = 1) {
        const uint32_t ms = Ms(now_us) | 1u;  // never 0, so 0 means "none"
        uint32_t expected = 0;
        first_ms_.compare_exchange_strong(expected, ms, std::memory_order_relaxed);
        last_ms_.store(ms, std::memory_order_relaxed);
        count_.fetch_add(n, std::memory_order_relaxed);
        hits_.fetch_add(1, std::memory_order_relaxed);
        total_.fetch_add(n, std::memory_order_relaxed);
    }
    Snapshot Take() {
        Snapshot s;
        s.count = count_.exchange(0, std::memory_order_relaxed);
        s.hits = hits_.exchange(0, std::memory_order_relaxed);
        s.first_ms = first_ms_.exchange(0, std::memory_order_relaxed);
        s.last_ms = last_ms_.exchange(0, std::memory_order_relaxed);
        s.total = total_.load(std::memory_order_relaxed);
        return s;
    }

private:
    std::atomic<uint32_t> count_{0}, hits_{0}, first_ms_{0}, last_ms_{0}, total_{0};
};

// Oldest pending request time, cleared when served: measures "requested -> applied".
class Pending {
public:
    // Stored as ms + 1 so that 0 means "no request".
    void Request(int64_t now_us) {
        uint32_t expected = 0;
        since_ms_.compare_exchange_strong(expected, Ms(now_us) + 1u, std::memory_order_relaxed);
    }
    // Returns the latency in µs (ms resolution) of the oldest request, or -1 if none.
    int64_t Served(int64_t now_us) {
        const uint32_t stored = since_ms_.exchange(0, std::memory_order_relaxed);
        if (stored == 0)
            return -1;
        return int64_t(uint32_t(Ms(now_us) - (stored - 1u))) * 1000;
    }

private:
    std::atomic<uint32_t> since_ms_{0};
};

// Scoped wall-time measurement of an operation, recorded into a Peak on destruction (or End()).
// With track_cpu the caller's run-time counter is sampled before and after (two vTaskGetInfo
// calls, each a short kernel spinlock).
class Op {
public:
    Op(Peak& peak, bool track_cpu, uint32_t aux = 0)
        : peak_(&peak),
          track_cpu_(track_cpu),
          aux_(aux),
          start_us_(NowUs()),
          run_start_(track_cpu ? SelfRunTime() : 0) {}
    ~Op() { End(); }
    void SetAux(uint32_t aux) { aux_ = aux; }
    int64_t start_us() const { return start_us_; }
    uint32_t End() {
        if (peak_ == nullptr)
            return 0;
        const int64_t now = NowUs();
        const uint32_t value = Clamp(now - start_us_);
        uint32_t aux = aux_;
        bool switched = false;
        if (track_cpu_) {
            aux = SelfRunTime() - run_start_;
            switched = aux != 0;
        }
        peak_->Record(value, start_us_, aux, switched);
        peak_ = nullptr;
        return value;
    }

private:
    Peak* peak_;
    bool track_cpu_;
    uint32_t aux_;
    int64_t start_us_;
    uint32_t run_start_;
};

// All counters. Thresholds ("slow") are chosen per operation from the 2K.1 field data.
struct Counters {
    // --- AFE ingress (afe_ingress task) ---
    Peak ingress_wait{20000};  // reset/control wait loop; aux = reason bits 1=reset 2=control
    Peak ingress_feed{30000};  // FeedSynchronous incl. input mutex + vendor feed (AEC/SE)
    Peak ingress_lock{5000};   // wait for input_buffer_mutex_ inside FeedSynchronous
    Peak ingress_age{60000};   // MMR block age at pop (now - capture end)
    Peak ingress_gap{40000};   // interval between FeedSynchronous completions (< 5 s)
    Events mmr_drop;           // MMR queue full: oldest block dropped (audio_input context)
    Peak mmr_depth;            // MMR depth after each push
    // --- AFE processing (audio_afe task) ---
    Peak fetch{20000};                 // vendor fetch_with_delay (VAD/WakeNet run inside)
    Peak controls{5000};               // ApplyAfeControls (vendor enable/disable wakenet/aec)
    Peak reset{5000};                  // ApplyPendingReset (vendor reset_buffer)
    Peak voice{10000};                 // HandleVoiceResult (includes PushTaskToEncodeQueue lock)
    Events reset_busy, controls_busy;  // try_lock on input_buffer_mutex_ failed
    Pending reset_request, controls_request;
    Peak reset_latency{50000}, controls_latency{50000};  // requested -> applied
    Pending afe_inactive_since;
    Peak afe_inactive{100000};  // kAfeActive cleared -> set again (Feed() discards meanwhile)
    // --- main task ---
    Peak close_total{100000};    // audio-channel-closed callback -> idle state set
    Peak close_schedule{50000};  // callback end -> scheduled idle lambda start
    Peak close_chat{50000};      // SetChatMessage("system","") in the idle lambda (LVGL lock)
    Peak udp_close{20000};       // MqttProtocol::CloseAudioChannel udp.reset()
    Peak state_event{50000};     // HandleStateChangedEvent; aux = new state
    Peak clock_tick{20000};      // MAIN_EVENT_CLOCK_TICK handling (status bar, heap stats)
    Peak schedule_batch{50000};  // MAIN_EVENT_SCHEDULE batch; aux = number of tasks
    Peak lvgl_wait{20000};       // LcdDisplay::Lock wait (any task); aux = task tag
    Events lvgl_timeout;
#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING
    // 2K.3 only (flag-off keeps the 2K.2-diag layout). Every includer already has sdkconfig.h.
    Events visual_deferred;  // transition screen update postponed (lock busy)
    Events tick_skipped;     // status-bar refresh skipped (lock busy)
    Peak visual_recovery;    // postponed screen update applied after this long
#endif
#if CONFIG_SPUC_MAIN_LVGL_UI_CONTENT
    // 2K.5 only: screen content superseded before it was drawn (weight = writes), and
    // writes of an ended session dropped.
    Events visual_coalesced;
    Events visual_stale;
    Peak lvgl_refresh{100000};  // one LVGL refresh cycle (REFR_START -> REFR_READY, LVGL task)
#endif
    // --- Opus codec task ---
    Peak decode{20000};        // decode + resample of one packet; aux = run-time delta
    Peak encode{20000};        // encode of one frame; aux = run-time delta
    Peak encode_wait{120000};  // encode task age at pop (push -> pop)
    Peak encode_gap{120000};   // interval between consecutive encode pops
    Peak encode_depth;         // encode queue depth after push (capacity 2)
    Events encode_drop;        // encode queue full: oldest frame dropped
    Peak decode_depth;         // decode queue depth after push
    Events decode_full, decode_stale, decode_not_speaking;  // silent decode-path rejections
    // --- UDP receive (udp_receive task) ---
    Peak udp_gap{150000};     // interval between accepted audio datagrams
    Peak udp_burst;           // datagrams arriving < 5 ms apart right after a >= 150 ms gap
    Peak udp_process{10000};  // decrypt + hand-off of one datagram; aux = run-time delta
    Events udp_jump;          // sequence jumps (count = missing packets)
    Events udp_old;           // duplicate/old sequence
    // --- playback (audio_output task) ---
    Peak write_interval{40000};  // end of one I2S write -> end of the next, same generation
    Peak write_duration{20000};  // one i2s_channel_write
    // --- existing reporter ---
    Peak report{50000};  // DualMicI2sAudioCodec::LogDiagnostics (Tmr Svc)
};

inline Counters g;

// Receiver-side state of one UDP audio channel; touched only by that channel's receive task.
struct UdpRx {
    int64_t last_us = 0, gap_at_us = 0;
    uint32_t burst = 0;
    bool after_gap = false;
    void Arrival(int64_t now) {
        if (last_us != 0) {
            const int64_t gap = now - last_us;
            g.udp_gap.Record(Clamp(gap), last_us);
            if (after_gap && gap < 5000) {
                ++burst;
            } else {
                if (after_gap) {
                    g.udp_burst.Record(burst, gap_at_us);
                    after_gap = false;
                }
                if (gap >= 150000) {
                    after_gap = true;
                    burst = 0;
                    gap_at_us = last_us;
                }
            }
        }
        last_us = now;
    }
};

// Playback write cadence; touched only by the audio output task.
struct WriteCadence {
    int64_t last_end_us = 0;
    uint32_t generation = 0;
    void Written(int64_t start_us, int64_t end_us, uint32_t current_generation) {
        g.write_duration.Record(Clamp(end_us - start_us), start_us);
        if (last_end_us != 0 && generation == current_generation)
            g.write_interval.Record(Clamp(end_us - last_end_us), last_end_us);
        last_end_us = end_us;
        generation = current_generation;
    }
};

#ifdef ESP_PLATFORM
// Starts the priority-0 reporter. Call once; uses static storage only.
void StartReporter();
#endif

}  // namespace diag2k2
