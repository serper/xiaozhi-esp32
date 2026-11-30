// Shadow uplink gate (CONFIG_SPUC_SHADOW_GATE, diagnostic only, off by default).
//
// Simulates, while the device is Speaking, the decisions an uplink gate "VAD persistence +
// pre-roll" would take, WITHOUT changing anything that is sent: the PCM handed to Opus, the
// encode/send queues, the packets, their sequence numbers and their timing are untouched. Listening
// and Idle are never gated (only observed, to measure how a simulated delay would be recovered).
//
// Inputs, all read-only:
//   * every AFE fetch result (audio_afe task): its local VAD state and sample count, the same
//     stream that becomes the uplink;
//   * the 60 ms uplink frame boundaries, derived from the same sample count and base as the real
//     output buffer (no hook between the AFE output and the encoder);
//   * every AFE reset served (same task): an audio discontinuity (session reset or P4 episode);
//   * the device state (Speaking or not), set by the state-change listener;
//   * the time of the last loud playback-reference block (audio_input task). The reference is only
//     recorded next to the decisions; no policy uses it.
//
// Detector (per policy, independent, simulated in parallel): a VAD run must last persist_ms to
// open the gate; VAD-off gaps up to bridge_ms keep a run alive; an open gate closes after kCloseMs
// of VAD off or when Speaking ends.
//
// Simulated delay line (per policy; no audio is held anywhere): a transmitter sends one uplink
// frame per 60 ms slot. While the gate is closed and nothing is queued, the current frame would be
// replaced by silence ("silenced") but kept in the line (the last kMaxDelayFrames + 1 frames). At
// an opening, the transmitter rewinds over the contiguous silenced frames back to the run start
// minus kOnsetLeadMs, so those frames are sent late, in order, and the uplink runs with a delay of
// that many frames. Frames already sent are never sent again and frames never change order. While
// the gate is closed and frames are queued, the frame at the HEAD of the queue is dropped if its
// VAD was off (never if it was on); this is how the delay is recovered. An opening is "covered"
// only if every frame from the run start minus the lead is still deliverable or was already
// delivered: a dropped frame, a silenced frame behind an already delivered one, or a frame older
// than the line makes it uncovered. Keeping VAD-on frames does not prove that all human speech is
// kept: the local VAD can miss speech (double talk, soft voice) and the lead is an assumption.
//
// Concurrency: one producer (audio_afe) for the detector, the delay line, the counters and the
// event ring; one consumer (the 2K.2 reporter, priority 0). g_speaking (main task) and
// g_ref_last_ms (audio_input) are 1- and 4-byte atomics. Only aligned loads and stores are used
// on any shared atomic: no read-modify-write, CAS, exchange or fetch_*, and no 64-bit atomics.
// On the ESP32-S3 with CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND the compiler reports these types
// as only "sometimes lock-free" (ATOMIC_*_LOCK_FREE == 1): read-modify-write operations would go
// to libatomic (a critical section), while aligned 1/4-byte loads and stores stay single native
// instructions (memw + l8ui/s8i or l32i/s32i). The static_asserts below only check ">= 1", size
// and alignment, which does NOT guarantee lock-free operations in general; the guarantee for this
// code rests on the load/store-only contract (tests) and on the inspection of the ELF (no
// __atomic_* call, no s32c1i and no critical section added by the shadow gate). On the host,
// is_always_lock_free is checked as well. No locks, no allocation, no logging in the producers.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace shadowgate {

constexpr uint32_t kSamplesPerMs = 16;   // 16 kHz AFE output
constexpr uint32_t kFrameSamples = 960;  // 60 ms uplink frame (OPUS_FRAME_DURATION_MS)
constexpr uint32_t kFrameMs = 60;
// Speech may precede the VAD edge (ESP-SR vad_delay_ms default): an assumption, not a measure.
constexpr uint32_t kOnsetLeadMs = 128;
constexpr uint32_t kMaxDelayFrames = 12;  // simulated latency cap: 12 x 60 = 720 ms
constexpr uint32_t kHistFrames = 32;      // per-frame history (> kMaxDelayFrames + 2)
constexpr uint32_t kCloseMs = 600;        // VAD off this long closes an open gate
// Spacing between fetches counted as an audio interruption.
constexpr uint32_t kDiscontinuityMs = 200;
constexpr uint32_t kRefHoldMs = 300;      // "reference active": a loud block in the last 300 ms
constexpr int kRefPeak = 328;             // block peak >= -40 dBFS counts as loud playback
constexpr uint32_t kRefAgeCapMs = 60000;  // ages are reported up to 60 s
constexpr uint32_t kRefNone = 0;          // g_ref_last_ms value: no loud block observed yet
static_assert(kHistFrames > kMaxDelayFrames + 2, "history must cover the line and the opening");

struct Policy {
    uint16_t persist_ms;
    uint16_t bridge_ms;
};
constexpr size_t kPolicies = 3;
constexpr std::array<Policy, kPolicies> kPolicy{{{300, 0}, {500, 0}, {500, 96}}};

enum Kind : uint8_t { kSpeakStart = 1, kSpeakEnd, kRun, kOpen, kClose, kLagClear, kDisc };
enum Reason : uint8_t { kNoReason = 0, kVadOff = 1, kStateExit = 2 };
constexpr uint8_t kNoPolicy = 0xFF;
constexpr uint8_t kFlagRef = 1;      // reference active at the event
constexpr uint8_t kFlagCovered = 2;  // open: every frame from the run start minus the lead kept
constexpr uint8_t kFlagListening = 4;

// Per-frame state of the simulated transmitter (one per policy).
enum FrameState : uint8_t { kPending = 0, kSilenced = 1, kDelivered = 2, kDropped = 3 };

// Event fields by kind (times in esp_timer us):
//   kSpeakStart  -
//   kSpeakEnd    a=Speaking ms, b=bitmask of gates open at the exit, c=largest delay (frames)
//   kRun         t=run start, a=VAD-on length ms, b=permille of chunks with the reference active,
//                d=reference age at the run start (ms)
//   kOpen        a=detector persistence reached (ms of audio since the run start),
//                b=frames from the run start minus the lead to the opening frame,
//                c=simulated delay after the opening (frames; latency = c x 60 ms),
//                l=frames lost for the coverage, d=reference age (ms), flags Ref/Covered
//   kClose       a=open duration (ms), b=delay outstanding (frames), reason
//   kLagClear    a=ms from the first opening of the delay to delay 0, flags Listening
//   kDisc        a=gap ms (0: AFE reset served)
struct Event {
    int64_t t_us = 0;
    uint32_t a = 0, b = 0, d = 0;
    uint16_t c = 0, l = 0;
    uint8_t kind = 0, policy = kNoPolicy, flags = 0, reason = kNoReason;
};

// Single-producer / single-consumer ring; drops (and counts) when full, never blocks.
template <typename T, size_t N>
class SpscRing {
public:
    static constexpr size_t kCapacity = N;
    bool Push(const T& v) {
        const uint32_t h = head_.load(std::memory_order_relaxed);
        if (h - tail_.load(std::memory_order_acquire) >= N) {
            dropped_.store(dropped_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            return false;
        }
        buf_[h % N] = v;
        head_.store(h + 1, std::memory_order_release);
        return true;
    }
    bool Pop(T& v) {
        const uint32_t t = tail_.load(std::memory_order_relaxed);
        if (t == head_.load(std::memory_order_acquire))
            return false;
        v = buf_[t % N];
        tail_.store(t + 1, std::memory_order_release);
        return true;
    }
    uint32_t dropped() const { return dropped_.load(std::memory_order_relaxed); }

private:
    std::array<T, N> buf_{};
    std::atomic<uint32_t> head_{0}, tail_{0}, dropped_{0};
};

// Cumulative counters (single writer, relaxed): the reporter prints deltas between reports.
struct PolicyCounters {
    std::atomic<uint32_t> opens{0}, open_ms{0}, uncovered{0}, lost_frames{0}, max_lag{0},
        closes_vad{0}, closes_state{0}, lag_cleared{0}, lag_clear_max_ms{0}, dropped{0};
};
struct Counters {
    std::atomic<uint32_t> chunks{0}, frames{0}, speaking_ms{0}, ref_ms{0}, vad_ms{0}, runs{0},
        disc{0}, speak_starts{0}, hook_n{0}, hook_sum_us{0}, hook_max_us{0};
    std::array<PolicyCounters, kPolicies> p{};
};

// ">= 1" means "sometimes lock-free" (see the header comment): only loads/stores are used.
static_assert(ATOMIC_INT_LOCK_FREE >= 1 && ATOMIC_BOOL_LOCK_FREE >= 1 &&
                  ATOMIC_POINTER_LOCK_FREE >= 1,
              "shared atomics must not be library-only");
static_assert(sizeof(std::atomic<uint32_t>) == 4 && alignof(std::atomic<uint32_t>) == 4,
              "4-byte aligned word: a native load/store");
static_assert(sizeof(std::atomic<bool>) == 1, "1-byte flag: a native load/store");
#if !defined(ESP_PLATFORM)
static_assert(std::atomic<uint32_t>::is_always_lock_free && std::atomic<bool>::is_always_lock_free,
              "host: always lock-free");
#endif

inline void Add(std::atomic<uint32_t>& a, uint32_t v) {
    a.store(a.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
}
inline void Max(std::atomic<uint32_t>& a, uint32_t v) {
    if (v > a.load(std::memory_order_relaxed))
        a.store(v, std::memory_order_relaxed);
}

// Pure decision logic. Not thread-safe by itself: driven by one task.
class Core {
public:
    // One AFE fetch result. ref_age_ms: ms since the last loud reference block (capped).
    template <typename Sink>
    void Chunk(int64_t t_us, uint32_t samples, bool vad, bool speaking, uint32_t ref_age_ms,
               Counters& c, Sink& sink) {
        const bool ref = ref_age_ms < kRefHoldMs;
        if (speaking != speaking_)
            SpeakingEdge(t_us, speaking, c, sink);
        Add(c.chunks, 1);
        sub_ms_ += samples;
        const uint32_t whole_ms = sub_ms_ / kSamplesPerMs;
        sub_ms_ %= kSamplesPerMs;
        if (speaking_) {
            Add(c.speaking_ms, whole_ms);
            if (ref)
                Add(c.ref_ms, whole_ms);
            if (vad)
                Add(c.vad_ms, whole_ms);
            RawRun(t_us, samples, vad, ref, ref_age_ms, c, sink);
            for (size_t i = 0; i < kPolicies; ++i)
                Decide(i, t_us, samples, vad, ref, ref_age_ms, c, sink);
        }
        pos_ += samples;
        frame_vad_ = frame_vad_ || vad;
        // Uplink frames completed by this chunk: the real output buffer starts at the same base
        // and emits one frame per kFrameSamples, so the boundaries are identical.
        while (FrameOf(pos_) > frames_done_) {
            ++frames_done_;
            Slot(t_us, c, sink);
        }
    }

    // An AFE reset was served or the fetch stream had a gap: runs cannot continue across it.
    // The simulated delay line is not affected (frames already completed stay as they are).
    template <typename Sink>
    void Discontinuity(int64_t t_us, uint32_t gap_ms, Counters& c, Sink& sink) {
        for (auto& s : st_) {
            s.in_run = false;
            s.run_samples = s.gap_samples = 0;
        }
        if (!speaking_)
            return;  // only interruptions during Speaking are counted and reported
        Add(c.disc, 1);
        Event e;
        e.t_us = t_us;
        e.kind = kDisc;
        e.a = gap_ms;
        sink(e);
        EndRawRun(c, sink);
    }

    // The real output buffer was cleared: the partial frame is discarded and frame boundaries
    // restart here. Frame numbers keep increasing.
    void OutputReset() {
        frame_base_ = pos_;
        base_frame_ = frames_done_;
        frame_vad_ = false;
    }

    // Observation accessors (tests and reporting).
    bool open(size_t i) const { return st_[i].open; }
    uint32_t lag(size_t i) const {
        return st_[i].delayed ? uint32_t(frames_done_ - st_[i].next) : 0;
    }
    uint64_t next(size_t i) const { return st_[i].next; }
    uint64_t frames() const { return frames_done_; }
    uint8_t frame_state(size_t i, uint64_t f) const { return st_[i].fstate[f % kHistFrames]; }
    bool frame_vad(uint64_t f) const { return fvad_[f % kHistFrames] != 0; }
    bool speaking() const { return speaking_; }
    uint64_t position() const { return pos_; }
    uint64_t FrameOf(uint64_t pos) const {
        return base_frame_ + (pos - frame_base_) / kFrameSamples;
    }

    static uint32_t Ms(int64_t us) { return us > 0 ? uint32_t(us / 1000) : 0; }

private:
    struct State {
        bool in_run = false, open = false, delayed = false;
        uint64_t run_start_pos = 0, next = 0;
        int64_t run_start_us = 0, open_us = 0, lag_since_us = 0;
        uint32_t run_samples = 0, gap_samples = 0, off_samples = 0;
        std::array<uint8_t, kHistFrames> fstate{};
    };

    // One 60 ms slot of the simulated transmitter, for frame f = frames_done_ - 1.
    template <typename Sink>
    void Slot(int64_t t_us, Counters& c, Sink& sink) {
        Add(c.frames, 1);
        const uint64_t f = frames_done_ - 1;
        fvad_[f % kHistFrames] = frame_vad_ ? 1 : 0;
        frame_vad_ = false;
        for (size_t i = 0; i < kPolicies; ++i) {
            auto& s = st_[i];
            s.fstate[f % kHistFrames] = kPending;  // new frame: clear the slot it reuses
            if (!s.delayed) {
                // Live: sent as is, or replaced by silence while Speaking with the gate closed.
                s.fstate[f % kHistFrames] = (speaking_ && !s.open) ? kSilenced : kDelivered;
                s.next = f + 1;
                continue;
            }
            uint64_t h = s.next;  // head of the queue (oldest frame not yet sent)
            if (!s.open && !frame_vad(h)) {
                s.fstate[h % kHistFrames] = kDropped;  // only VAD-off frames, only while closed
                Add(c.p[i].dropped, 1);
                ++h;
            }
            if (h <= f) {
                s.fstate[h % kHistFrames] = kDelivered;
                s.next = h + 1;
            } else {
                s.next = f + 1;  // queue emptied by the drop: this slot carries silence
            }
            if (s.next == f + 1) {
                s.delayed = false;
                const uint32_t ms = Ms(t_us - s.lag_since_us);
                Event e;
                e.t_us = t_us;
                e.kind = kLagClear;
                e.policy = uint8_t(i);
                e.a = ms;
                e.flags = speaking_ ? 0 : kFlagListening;
                Add(c.p[i].lag_cleared, 1);
                Max(c.p[i].lag_clear_max_ms, ms);
                sink(e);
            }
        }
    }

    template <typename Sink>
    void SpeakingEdge(int64_t t_us, bool speaking, Counters& c, Sink& sink) {
        Event e;
        e.t_us = t_us;
        if (speaking) {
            speaking_ = true;
            speak_start_us_ = t_us;
            speak_start_pos_ = pos_;
            Add(c.speak_starts, 1);
            e.kind = kSpeakStart;
            sink(e);
            return;
        }
        EndRawRun(c, sink);
        uint32_t mask = 0, max_lag = 0;
        for (size_t i = 0; i < kPolicies; ++i) {
            auto& s = st_[i];
            if (s.open) {
                mask |= 1u << i;
                Close(i, t_us, kStateExit, c, sink);
            }
            s.in_run = false;
            s.run_samples = s.gap_samples = s.off_samples = 0;
            if (lag(i) > max_lag)
                max_lag = lag(i);
        }
        speaking_ = false;
        e.kind = kSpeakEnd;
        e.a = Ms(t_us - speak_start_us_);
        e.b = mask;
        e.c = uint16_t(max_lag);
        sink(e);
    }

    template <typename Sink>
    void RawRun(int64_t t_us, uint32_t samples, bool vad, bool ref, uint32_t ref_age_ms,
                Counters& c, Sink& sink) {
        if (vad) {
            if (!raw_in_run_) {
                raw_in_run_ = true;
                raw_start_us_ = t_us;
                raw_samples_ = raw_chunks_ = raw_ref_chunks_ = 0;
                raw_ref_age_ = ref_age_ms;
            }
            raw_samples_ += samples;
            ++raw_chunks_;
            raw_ref_chunks_ += ref ? 1 : 0;
        } else {
            EndRawRun(c, sink);
        }
    }

    template <typename Sink>
    void EndRawRun(Counters& c, Sink& sink) {
        if (!raw_in_run_)
            return;
        raw_in_run_ = false;
        Add(c.runs, 1);
        Event e;
        e.t_us = raw_start_us_;
        e.kind = kRun;
        e.a = raw_samples_ / kSamplesPerMs;
        e.b = raw_chunks_ ? raw_ref_chunks_ * 1000 / raw_chunks_ : 0;
        e.d = raw_ref_age_;
        sink(e);
    }

    template <typename Sink>
    void Decide(size_t i, int64_t t_us, uint32_t samples, bool vad, bool ref, uint32_t ref_age_ms,
                Counters& c, Sink& sink) {
        const Policy& p = kPolicy[i];
        auto& s = st_[i];
        if (vad) {
            if (!s.in_run) {
                s.in_run = true;
                s.run_start_pos = pos_;
                s.run_start_us = t_us;
                s.run_samples = 0;
            } else if (s.gap_samples) {
                s.run_samples += s.gap_samples;  // bridged gap counts as part of the run
            }
            s.gap_samples = 0;
            s.run_samples += samples;
            s.off_samples = 0;
            if (!s.open && s.run_samples >= uint32_t(p.persist_ms) * kSamplesPerMs)
                Open(i, t_us, samples, ref, ref_age_ms, c, sink);
            return;
        }
        s.off_samples += samples;
        if (s.in_run) {
            s.gap_samples += samples;
            if (s.gap_samples > uint32_t(p.bridge_ms) * kSamplesPerMs) {
                s.in_run = false;
                s.run_samples = s.gap_samples = 0;
            }
        }
        if (s.open && s.off_samples >= kCloseMs * kSamplesPerMs)
            Close(i, t_us, kVadOff, c, sink);
    }

    template <typename Sink>
    void Open(size_t i, int64_t t_us, uint32_t samples, bool ref, uint32_t ref_age_ms, Counters& c,
              Sink& sink) {
        auto& s = st_[i];
        s.open = true;
        s.open_us = t_us;
        // Earliest sample a real gate would have to send: the run start minus the lead, never
        // before Speaking started (that audio was sent unmodified) nor before the frame base.
        const uint64_t lead = uint64_t(kOnsetLeadMs) * kSamplesPerMs;
        uint64_t earliest = s.run_start_pos > lead ? s.run_start_pos - lead : 0;
        if (earliest < speak_start_pos_)
            earliest = speak_start_pos_;
        if (earliest < frame_base_)
            earliest = frame_base_;
        const uint64_t fo = FrameOf(pos_ + samples - 1);  // frame holding the opening chunk end
        uint64_t e = FrameOf(earliest);
        const uint32_t span = uint32_t(fo - e + 1);
        uint32_t lost = 0;
        if (fo - e > kMaxDelayFrames) {  // older than the line: cannot be sent any more
            lost += uint32_t(fo - kMaxDelayFrames - e);
            e = fo - kMaxDelayFrames;
        }
        const uint64_t start = s.delayed ? s.next : frames_done_;  // first frame not yet consumed
        uint64_t first = start;
        if (!s.delayed) {
            // Rewind over the contiguous silenced frames just before the live position.
            while (first > e && s.fstate[(first - 1) % kHistFrames] == kSilenced)
                --first;
        }
        // Consumed frames in [e, first): fine if delivered, lost otherwise (dropped, or silenced
        // behind a delivered frame: sending it now would change the order).
        for (uint64_t x = e; x < first; ++x)
            if (s.fstate[x % kHistFrames] != kDelivered)
                ++lost;
        if (first < start) {
            for (uint64_t x = first; x < start; ++x)
                s.fstate[x % kHistFrames] = kPending;  // queued again, to be sent late, in order
            s.next = first;
            s.delayed = true;
            s.lag_since_us = t_us;
        }
        const bool covered = lost == 0;
        auto& pc = c.p[i];
        Add(pc.opens, 1);
        if (!covered) {
            Add(pc.uncovered, 1);
            Add(pc.lost_frames, lost);
        }
        Max(pc.max_lag, lag(i));
        Event ev;
        ev.t_us = t_us;
        ev.kind = kOpen;
        ev.policy = uint8_t(i);
        ev.a = s.run_samples / kSamplesPerMs;
        ev.b = span;
        ev.c = uint16_t(lag(i));
        ev.l = uint16_t(lost);
        ev.d = ref_age_ms;
        ev.flags = uint8_t((ref ? kFlagRef : 0) | (covered ? kFlagCovered : 0));
        sink(ev);
    }

    template <typename Sink>
    void Close(size_t i, int64_t t_us, Reason r, Counters& c, Sink& sink) {
        auto& s = st_[i];
        s.open = false;
        const uint32_t ms = Ms(t_us - s.open_us);
        auto& pc = c.p[i];
        Add(pc.open_ms, ms);
        Add(r == kVadOff ? pc.closes_vad : pc.closes_state, 1);
        Event e;
        e.t_us = t_us;
        e.kind = kClose;
        e.policy = uint8_t(i);
        e.a = ms;
        e.b = lag(i);
        e.reason = r;
        sink(e);
    }

    std::array<State, kPolicies> st_{};
    std::array<uint8_t, kHistFrames> fvad_{};
    bool speaking_ = false, frame_vad_ = false, raw_in_run_ = false;
    uint64_t pos_ = 0, frame_base_ = 0, base_frame_ = 0, frames_done_ = 0, speak_start_pos_ = 0;
    int64_t speak_start_us_ = 0, raw_start_us_ = 0;
    uint32_t sub_ms_ = 0, raw_samples_ = 0, raw_chunks_ = 0, raw_ref_chunks_ = 0, raw_ref_age_ = 0;
};

inline std::atomic<bool> g_speaking{false};
// Milliseconds (esp_timer / 1000, modulo 2^32) of the end of the last loud reference block;
// kRefNone until one is observed. A single 4-byte word: native load/store, no 64-bit atomic.
inline std::atomic<uint32_t> g_ref_last_ms{kRefNone};

inline uint32_t ToMs32(int64_t us) { return uint32_t(uint64_t(us / 1000)); }

// Age of the reference stamp, modular (valid while the stamp is younger than 2^31 ms, about 24.8
// days): a stamp "in the future" (clock domains of capture vs fetch) counts as age 0; ages are
// capped at kRefAgeCapMs; no stamp yet reads as the cap.
inline uint32_t RefAge(uint32_t now_ms, uint32_t last_ms) {
    if (last_ms == kRefNone)
        return kRefAgeCapMs;
    const uint32_t age = now_ms - last_ms;  // modular
    if (age >= 0x80000000u)
        return 0;
    return age > kRefAgeCapMs ? kRefAgeCapMs : age;
}

// Engine: the device wrapper (one producer: audio_afe). Lives in PSRAM (see diag_2k2_report.cc).
class Engine {
public:
    using Ring = SpscRing<Event, 64>;

    void OnChunk(int64_t t_us, uint32_t samples, bool vad) {
        if (last_chunk_us_ != 0 && t_us - last_chunk_us_ > int64_t(kDiscontinuityMs) * 1000)
            core_.Discontinuity(t_us, Core::Ms(t_us - last_chunk_us_), counters_, sink_);
        last_chunk_us_ = t_us;
        core_.Chunk(t_us, samples, vad, g_speaking.load(std::memory_order_relaxed), RefAgeMs(t_us),
                    counters_, sink_);
    }
    void OnAfeReset(int64_t t_us) { core_.Discontinuity(t_us, 0, counters_, sink_); }
    void OnOutputReset() { core_.OutputReset(); }
    // Cost of one hook, measured by the caller (esp_timer), for the CPU estimate.
    void RecordCost(uint32_t us) {
        Add(counters_.hook_n, 1);
        Add(counters_.hook_sum_us, us);
        Max(counters_.hook_max_us, us);
    }

    Ring& events() { return ring_; }
    const Counters& counters() const { return counters_; }

    static uint32_t RefAgeMs(int64_t now_us) {
        return RefAge(ToMs32(now_us), g_ref_last_ms.load(std::memory_order_acquire));
    }

private:
    struct Sink {
        Ring* ring;
        void operator()(const Event& e) { ring->Push(e); }
    };
    Core core_;
    Counters counters_;
    Ring ring_;
    Sink sink_{&ring_};
    int64_t last_chunk_us_ = 0;  // audio_afe only, not shared
};

inline std::atomic<Engine*> g_engine{nullptr};
static_assert(sizeof(std::atomic<Engine*>) == sizeof(void*), "pointer-sized: a native load/store");
#if !defined(ESP_PLATFORM)
static_assert(std::atomic<Engine*>::is_always_lock_free, "host: always lock-free");
#endif

// Main task (state listener). The flag publishes nothing else: relaxed is enough.
inline void SetSpeaking(bool speaking) { g_speaking.store(speaking, std::memory_order_relaxed); }

// audio_input task: one 10 ms reference block as fed to the AFE, ending at end_us.
inline void OnReferenceBlock(const int16_t* ref, size_t n, int64_t end_us) {
    int peak = 0;
    for (size_t i = 0; i < n; ++i) {
        const int v = std::abs(int(ref[i]));
        if (v > peak)
            peak = v;
    }
    if (peak >= kRefPeak) {
        uint32_t ms = ToMs32(end_us);
        if (ms == kRefNone)
            ms = 1;  // keep the "not observed" value unambiguous
        g_ref_last_ms.store(ms, std::memory_order_release);
    }
}

inline const char* KindName(uint8_t k) {
    switch (k) {
        case kSpeakStart:
            return "spk_on";
        case kSpeakEnd:
            return "spk_off";
        case kRun:
            return "run";
        case kOpen:
            return "open";
        case kClose:
            return "close";
        case kLagClear:
            return "lag0";
        case kDisc:
            return "disc";
        default:
            return "?";
    }
}

}  // namespace shadowgate
