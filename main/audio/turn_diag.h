// Turn diagnostic (CONFIG_SPUC_TURN_DIAG, diagnostic only, off by default).
//
// Records, without changing anything that is captured, processed, encoded, sent or played, what
// the device can observe around the end of a Speaking turn, so that spontaneous server cuts can
// be compared with uninterrupted Speaking and with incidents that produce an unexpected STT:
//
//   * acoustic energy per 100 ms bin (no samples are kept): m1, m2 and the playback reference as
//     fed to the AFE (audio_input), and the AFE output plus the ms of local VAD (audio_afe);
//   * the uplink: packets and bytes handed to the protocol per bin, send failures, largest gap;
//   * the downlink: TTS audio packets and bytes received per bin, largest gap, last arrival;
//   * control messages from the server (type and, for tts, the state; text LENGTHS only, never
//     the text), the server goodbye, the local state transitions, local aborts, network errors
//     and disconnections, and the last channel close (with or without a goodbye sent).
//
// The reporter (2K.2 task, priority 0) drains the event rings into "td-ev" lines and, around
// every tts stop, STT, goodbye, end of Speaking or network event (and, as a control, every 10 s
// of Speaking without one), prints the bins from -3 s to +1 s ("td-snap" + one line per series).
// What the server decided and why (its VAD, ASR, LLM, TTS or barge-in policy) is NOT observable
// here: the lines only show what reached or left the device and when.
//
// Concurrency. Each bin ring has exactly one producer task and publishes every update of the
// current bin with a seqlock over 4-byte atomic words (a per-slot sequence, odd while writing and
// strictly increasing, plus the bin number inside the protected record; release/acquire fences);
// the reader retries a torn slot and never blocks the producer.
// Producers: audio_input (input bins), audio_afe (AFE bins), the audio receive task of the
// active transport (rx bins; consecutive MQTT UDP receive tasks are sequential in practice: the
// socket destructor waits for the old task and stale generations are rejected before the
// callback; see the documentation for the residual window), the main task (uplink bins and the
// local event ring) and the control-message task of the active transport (control event ring).
// Event rings are single-producer / single-consumer and drop (and count) when full. The local
// ring is owned by the task registered with SetLocalOwner() (the main task, from
// Application::Initialize); local events from any other task are not queued: only the last such
// state is stored ("fst"). Words written by several
// tasks (state, close mark, broker-down time) are plain 4-byte stores whose last value wins.
// Only aligned loads and stores and fences are used on any atomic: no read-modify-write, CAS,
// exchange or fetch_*, and no 64-bit atomics. With CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND the
// target reports these types as only "sometimes lock-free" (ATOMIC_*_LOCK_FREE == 1): the
// static_asserts below check ">= 1", size and alignment; the guarantee rests on the
// load/store-only contract (tests) and on the ELF inspection (no __atomic_* call, no s32c1i and
// no critical section added). On the host, is_always_lock_free is checked as well.
// No locks, no allocation and no logging in any producer; only the reporter formats and prints.
#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace turndiag {

constexpr uint32_t kBinUs = 100000;     // 100 ms bins
constexpr uint32_t kBins = 160;         // 16 s of history per series
constexpr uint32_t kPreBins = 30;       // snapshot from -3 s ...
constexpr uint32_t kPostBins = 10;      // ... to +1 s around the anchor
constexpr uint32_t kPublishShift = 10;  // published energy word = exact sum of squares >> 10
constexpr uint32_t kSamplesPerMs = 16;  // 16 kHz AFE input/output
constexpr uint32_t kNone = 0xFFFFFFFFu;
constexpr uint32_t kMergeUs = 1000000;          // anchors closer than 1 s are merged
constexpr uint32_t kControlEveryUs = 10000000;  // control anchor: 10 s of Speaking without one
constexpr uint32_t kControlLeadUs = 3000000;    // ... with Speaking for the whole pre-window
constexpr size_t kMaxEventsPerReport = 32;
constexpr size_t kMaxDumpsPerReport = 2;
constexpr size_t kMaxAnchors = 4;
// A new rx producer task while the previous one received less than this long ago: the bins
// around the change are suspect (two receive tasks may have overlapped).
constexpr uint32_t kRxHandoverMs = 1000;
static_assert(kPreBins + kPostBins + 4 < kBins, "history must cover a snapshot");
static_assert(4ull * 32767u * 32767u <= 0xFFFFFFFFull, "four clamped squares fit in 32 bits");
// Larger bins (an AFE burst after a stall) saturate at full scale only (Sat32).
static_assert(((11ull * 160 * 32767u * 32767u) >> kPublishShift) <= 0xFFFFFFFFull,
              "a bin of 11 full-scale 10 ms blocks fits in a word");

// Device states as numbered in device_state.h (only used for tracking Speaking).
constexpr uint8_t kStateIdle = 3, kStateListening = 5, kStateSpeaking = 6;

// Event kinds. Control (from the server, control-message task): t = arrival time,
// b = device state read at arrival, x = ms since the last TTS audio packet (kNone: none yet).
// Local (main task): t = time of the action.
enum Kind : uint8_t {
    kTtsStart = 1,
    kTtsStop,
    kSentence,  // tts sentence_start, a = text length in bytes
    kTtsOther,  // tts with another state
    kStt,       // a = text length in bytes
    kLlm,
    kMcp,
    kJsonOther,  // a = code: 1 notify, 2 system, 3 alert, 4 custom, 0 other
    kGoodbye,    // (MQTT) server goodbye; a match shows as close kind=2 + transition
    kState,      // local: a = old | new << 8, b = listening mode, x = close mark age (ms)
    kAbort,      // local: a = abort reason
    kNetError,   // local: MAIN_EVENT_ERROR handled (protocol error or timeout)
    kNetDown,    // local: network disconnected while a session may be open
};

// Last channel close, packed as (ms & ~3) | kind.
enum CloseKind : uint32_t {
    kCloseNone = 0,
    kCloseLocal = 1,   // MQTT CloseAudioChannel(send_goodbye = true): local initiative
    kCloseNoBye = 2,   // MQTT CloseAudioChannel(false): after a server goodbye
    kCloseWsDown = 3,  // WebSocket disconnected
};

struct Event {
    int64_t t_us = 0;
    uint32_t x = kNone;
    uint16_t a = 0;
    uint8_t kind = 0, b = 0;
};

// ">= 1" means "sometimes lock-free" (see the header comment): only loads/stores are used.
static_assert(ATOMIC_INT_LOCK_FREE >= 1 && ATOMIC_POINTER_LOCK_FREE >= 1,
              "shared atomics must not be library-only");
static_assert(sizeof(std::atomic<uint32_t>) == 4 && alignof(std::atomic<uint32_t>) == 4,
              "4-byte aligned word: a native load/store");
#if !defined(ESP_PLATFORM)
static_assert(std::atomic<uint32_t>::is_always_lock_free, "host: always lock-free");
#endif

inline void Add(std::atomic<uint32_t>& a, uint32_t v) {
    a.store(a.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
}
inline void Max(std::atomic<uint32_t>& a, uint32_t v) {
    if (v > a.load(std::memory_order_relaxed))
        a.store(v, std::memory_order_relaxed);
}
inline uint32_t Sat32(uint64_t v) { return v > 0xFFFFFFFFull ? 0xFFFFFFFFu : uint32_t(v); }
inline uint32_t BinOf(int64_t t_us) { return t_us > 0 ? uint32_t(uint64_t(t_us) / kBinUs) : 0; }
inline uint32_t ToMs32(int64_t us) { return uint32_t(uint64_t(us / 1000)); }
// Modular age of a 32-bit ms stamp; kNone for no stamp; a stamp "in the future" reads 0.
inline uint32_t AgeMs(uint32_t now_ms, uint32_t stamp_ms) {
    if (stamp_ms == 0)
        return kNone;
    const uint32_t age = now_ms - stamp_ms;
    return age >= 0x80000000u ? 0 : age;
}
inline uint32_t Stamp(int64_t t_us) {
    const uint32_t ms = ToMs32(t_us);
    return ms == 0 ? 1 : ms;  // 0 means "never"
}

// Square of a sample clamped to +-32767 (so that four of them fit in 32 bits).
inline uint32_t Sq(int16_t s) {
    const int32_t v = s < -32767 ? -32767 : s;
    return uint32_t(v * v);
}
// Exact sum of squares over n samples taken every `stride` (-32768 counted as -32767): four
// squares per 32-bit partial sum, one 64-bit add per four samples.
inline uint64_t SumSq(const int16_t* p, size_t n, size_t stride) {
    uint64_t total = 0;
    size_t i = 0;
    for (; i + 4 <= n; i += 4)
        total += Sq(p[i * stride]) + Sq(p[(i + 1) * stride]) + Sq(p[(i + 2) * stride]) +
                 Sq(p[(i + 3) * stride]);
    for (; i < n; ++i)
        total += Sq(p[i * stride]);
    return total;
}
// Mean square (full scale 2^30) from a published energy word and its sample count.
inline double MeanSquare(uint32_t word, uint32_t n) {
    return n ? double(word) * double(1u << kPublishShift) / double(n) : 0.0;
}
// dBFS of a mean square (a full-scale square wave reads 0 dB); -99 for silence.
inline int DbFs(double ms) {
    if (ms <= 0.0)
        return -99;
    const double db = 10.0 * std::log10(ms / 1073741824.0);
    return db < -99.0 ? -99 : int(std::lround(db));
}

// Seqlock ring of per-bin records: one producer, one reader, no blocking on either side.
template <size_t W, size_t N = kBins>
class BinRing {
public:
    using Words = std::array<uint32_t, W>;
    enum Result : uint8_t { kOk = 0, kEmpty, kExpired, kTorn };

    // One writer per ring. The slot sequence is odd while writing, even when done and strictly
    // increasing (never derived from the bin: a bin is updated many times, and a repeated value
    // would let a reader accept words from two different updates). Its previous value is the
    // writer's own last store: a plain load and store, no read-modify-write. Forcing the parity
    // also repairs a slot whose sequence was disturbed by a second writer (see State::OnRx).
    void Publish(uint32_t bin, const Words& v) {
        Slot& s = slot_[bin % N];
        const uint32_t writing = (s.seq.load(std::memory_order_relaxed) + 1u) | 1u;
        s.seq.store(writing, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        s.bin.store(bin, std::memory_order_relaxed);
        for (size_t i = 0; i < W; ++i)
            s.w[i].store(v[i], std::memory_order_relaxed);
        s.seq.store(writing + 1u, std::memory_order_release);
    }

    // kEmpty: nothing was published for that bin (the slot holds an older bin or nothing);
    // kExpired: overwritten by a newer bin; kTorn: still being written after three attempts.
    Result Read(uint32_t bin, Words& v) const {
        const Slot& s = slot_[bin % N];
        for (int attempt = 0; attempt < 3; ++attempt) {
            const uint32_t s1 = s.seq.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0)
                continue;
            if (s1 == 0)
                return kEmpty;
            const uint32_t b = s.bin.load(std::memory_order_relaxed);
            for (size_t i = 0; i < W; ++i)
                v[i] = s.w[i].load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint32_t s2 = s.seq.load(std::memory_order_relaxed);
            if (s1 != s2)
                continue;
            if (b == bin)
                return kOk;
            return int32_t(b - bin) < 0 ? kEmpty : kExpired;
        }
        return kTorn;
    }

private:
    struct Slot {
        std::atomic<uint32_t> seq{0};  // 0: never written
        std::atomic<uint32_t> bin{0};
        std::array<std::atomic<uint32_t>, W> w{};
    };
    std::array<Slot, N> slot_{};
};

// Single-producer / single-consumer event ring; drops (and counts) when full, never blocks.
template <typename T, size_t N>
class SpscRing {
public:
    bool Push(const T& v) {
        const uint32_t h = head_.load(std::memory_order_relaxed);
        if (h - tail_.load(std::memory_order_acquire) >= N) {
            Add(dropped_, 1);
            return false;
        }
        buf_[h % N] = v;
        head_.store(h + 1, std::memory_order_release);
        return true;
    }
    bool Peek(T& v) const {
        const uint32_t t = tail_.load(std::memory_order_relaxed);
        if (t == head_.load(std::memory_order_acquire))
            return false;
        v = buf_[t % N];
        return true;
    }
    void Drop() {
        tail_.store(tail_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
    uint32_t pending() const {
        return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_relaxed);
    }
    uint32_t dropped() const { return dropped_.load(std::memory_order_relaxed); }

private:
    std::array<T, N> buf_{};
    std::atomic<uint32_t> head_{0}, tail_{0}, dropped_{0};
};

// Cost of a hook, single writer.
struct Cost {
    std::atomic<uint32_t> n{0}, sum_us{0}, max_us{0};
    void Record(uint32_t us) {
        Add(n, 1);
        Add(sum_us, us);
        Max(max_us, us);
    }
};

// Words per series. Energies: sum >> kPublishShift (see SumSq); n: samples in the bin.
enum InputWord { kInM1 = 0, kInM2, kInRef, kInSamples, kInWords };
enum AfeWord { kAfeOut = 0, kAfeSamples, kAfeVadSamples, kAfeChunks, kAfeResets, kAfeWords };
// rx/up: count, bytes, largest gap ending in the bin (ms, from the previous item), and
// (first offset | last offset << 16) in ms inside the bin; up uses the last word for failures.
enum NetWord { kNetCount = 0, kNetBytes, kNetMaxGap, kNetExtra, kNetWords };

inline std::atomic<uint32_t> g_state{0};           // last device state (any task)
inline std::atomic<uint32_t> g_last_rx_ms{0};      // Stamp() of the last TTS audio packet
inline std::atomic<uint32_t> g_close_mark{0};      // (Stamp & ~3) | CloseKind of the last close
inline std::atomic<uint32_t> g_broker_down_ms{0};  // Stamp() of the last MQTT broker disconnect
inline std::atomic<uint32_t> g_foreign{0};         // 0x100 | new state of a non-main transition
inline std::atomic<const void*> g_local_owner{nullptr};

// All the buffers. Lives in PSRAM (diag_2k2_report.cc); producers ignore it until published.
struct State {
    // ---- audio_input ----
    BinRing<kInWords> input;
    Cost input_cost;
    void OnInputBlock(const int16_t* mics, const int16_t* ref, size_t frames, int64_t end_us) {
        const uint32_t bin = BinOf(end_us);
        if (bin != in_.bin)
            in_ = InAcc{bin};
        in_.m1 += SumSq(mics, frames, 2);
        in_.m2 += SumSq(mics + 1, frames, 2);
        in_.ref += SumSq(ref, frames, 1);
        in_.n += uint32_t(frames);
        input.Publish(bin, {Sat32(in_.m1 >> kPublishShift), Sat32(in_.m2 >> kPublishShift),
                            Sat32(in_.ref >> kPublishShift), in_.n});
    }

    // ---- audio_afe ----
    BinRing<kAfeWords> afe;
    Cost afe_cost;
    void OnAfeOutput(int64_t t_us, const int16_t* out, size_t samples, bool vad) {
        AfeAcc& a = AfeBin(t_us);
        a.out += SumSq(out, samples, 1);
        a.n += uint32_t(samples);
        if (vad)
            a.vad += uint32_t(samples);
        ++a.chunks;
        PublishAfe();
    }
    void OnAfeReset(int64_t t_us) {
        ++AfeBin(t_us).resets;
        PublishAfe();
    }

    // ---- transport audio receive task(s) ----
    // Normally one task. Two MQTT UDP receive tasks could overlap for an instant if a channel is
    // reopened while the old task still delivers a packet that passed its generation check
    // (documentation, section 6). Every word touched here is therefore atomic (no data race even
    // then); a change of producer task while the previous one received less than
    // kRxHandoverMs ago marks the bins around it as suspect: they are printed as "c" and every
    // rx-derived metric over them is reported as -1, never as valid.
    BinRing<kNetWords> rx;
    std::atomic<uint32_t> rx_total{0}, rx_bytes{0}, rx_switches{0}, rx_overlaps{0};
    std::array<std::atomic<uint32_t>, kBins> rx_suspect{};  // bin + 1 when suspect
    void OnRx(const void* task, int64_t t_us, size_t bytes, uint32_t prev_rx_ms) {
        const uint32_t bin = BinOf(t_us), now_ms = Stamp(t_us);
        const void* prev = rx_task_.load(std::memory_order_relaxed);
        if (prev != task) {
            rx_task_.store(task, std::memory_order_relaxed);
            if (prev != nullptr) {
                Add(rx_switches, 1);
                if (AgeMs(now_ms, prev_rx_ms) < kRxHandoverMs) {
                    Add(rx_overlaps, 1);
                    MarkRxSuspect(bin);
                }
            }
        }
        RxAcc& a = rx_;
        const uint32_t off_ms = uint32_t(t_us - int64_t(bin) * kBinUs) / 1000;
        if (a.bin.load(std::memory_order_relaxed) != bin) {
            a.bin.store(bin, std::memory_order_relaxed);
            a.count.store(0, std::memory_order_relaxed);
            a.bytes.store(0, std::memory_order_relaxed);
            a.max_gap.store(0, std::memory_order_relaxed);
            a.first_off.store(off_ms, std::memory_order_relaxed);
        }
        const uint32_t last = a.last_ms.load(std::memory_order_relaxed);
        if (last != 0) {
            const uint32_t gap = AgeMs(now_ms, last);
            if (gap != kNone && gap > a.max_gap.load(std::memory_order_relaxed))
                a.max_gap.store(gap, std::memory_order_relaxed);
        }
        a.last_ms.store(now_ms, std::memory_order_relaxed);
        a.last_off.store(off_ms, std::memory_order_relaxed);
        Add(a.count, 1);
        Add(a.bytes, uint32_t(bytes));
        rx.Publish(bin, {Ld(a.count), Ld(a.bytes), Ld(a.max_gap),
                         Ld(a.first_off) | (Ld(a.last_off) << 16)});
        Add(rx_total, 1);
        Add(rx_bytes, uint32_t(bytes));
        // Another task took over while this update was in progress (preempted overlap): the
        // record written here may be mixed with the other task's.
        if (rx_task_.load(std::memory_order_relaxed) != task)
            MarkRxSuspect(bin);
    }
    void MarkRxSuspect(uint32_t bin) {
        for (uint32_t b = bin - 1; b != bin + 2; ++b)
            rx_suspect[b % kBins].store(b + 1, std::memory_order_relaxed);
    }
    bool RxSuspect(uint32_t bin) const {
        return rx_suspect[bin % kBins].load(std::memory_order_relaxed) == bin + 1;
    }

    // ---- main task: uplink ----
    BinRing<kNetWords> up;
    std::atomic<uint32_t> up_total{0}, up_fail{0};
    void OnSend(int64_t t_us, size_t bytes, bool ok) {
        Net(up_, t_us, bytes);
        if (!ok)
            ++up_.fails;
        up.Publish(up_.bin, {up_.count, up_.bytes, up_.max_gap, up_.fails});
        Add(up_total, 1);
        if (!ok)
            Add(up_fail, 1);
    }

    // ---- event rings ----
    SpscRing<Event, 64> ctrl;   // control-message task
    SpscRing<Event, 64> local;  // main task

private:
    struct InAcc {
        uint32_t bin = kNone;
        uint64_t m1 = 0, m2 = 0, ref = 0;
        uint32_t n = 0;
    };
    struct AfeAcc {
        uint32_t bin = kNone;
        uint64_t out = 0;
        uint32_t n = 0, vad = 0, chunks = 0, resets = 0;
    };
    struct RxAcc {  // atomic words: see OnRx
        std::atomic<uint32_t> bin{kNone}, count{0}, bytes{0}, max_gap{0}, first_off{0}, last_off{0},
            last_ms{0};
    };
    static uint32_t Ld(const std::atomic<uint32_t>& x) { return x.load(std::memory_order_relaxed); }
    struct NetAcc {
        uint32_t bin = kNone;
        uint32_t count = 0, bytes = 0, max_gap = 0, first_off = 0, last_off = 0, fails = 0;
        int64_t last_us = 0;  // previous item, kept across bins
    };
    AfeAcc& AfeBin(int64_t t_us) {
        const uint32_t bin = BinOf(t_us);
        if (bin != afe_.bin)
            afe_ = AfeAcc{bin};
        return afe_;
    }
    void PublishAfe() {
        afe.Publish(afe_.bin,
                    {Sat32(afe_.out >> kPublishShift), afe_.n, afe_.vad, afe_.chunks, afe_.resets});
    }
    static void Net(NetAcc& a, int64_t t_us, size_t bytes) {
        const uint32_t bin = BinOf(t_us);
        const uint32_t off_ms = uint32_t(t_us - int64_t(bin) * kBinUs) / 1000;
        if (bin != a.bin) {
            const int64_t last = a.last_us;
            a = NetAcc{bin};
            a.last_us = last;
            a.first_off = off_ms;
        }
        if (a.last_us != 0 && t_us > a.last_us) {
            const uint32_t gap = Sat32(uint64_t(t_us - a.last_us) / 1000);
            if (gap > a.max_gap)
                a.max_gap = gap;
        }
        a.last_us = t_us;
        a.last_off = off_ms;
        ++a.count;
        a.bytes += uint32_t(bytes);
    }
    InAcc in_;    // audio_input only
    AfeAcc afe_;  // audio_afe only
    RxAcc rx_;    // receive task(s): atomic words
    std::atomic<const void*> rx_task_{nullptr};
    NetAcc up_;  // main task only
};

inline std::atomic<State*> g_td{nullptr};
static_assert(sizeof(std::atomic<State*>) == sizeof(void*), "pointer-sized: a native load/store");
#if !defined(ESP_PLATFORM)
static_assert(std::atomic<State*>::is_always_lock_free, "host: always lock-free");
#endif

inline State* Get() { return g_td.load(std::memory_order_acquire); }

// ---- producer entry points (no logging, no locks, no allocation) ----

// Transport audio receive task: one TTS packet accepted by the protocol.
inline void OnRx(const void* task, int64_t t_us, size_t bytes) {
    const uint32_t prev = g_last_rx_ms.load(std::memory_order_relaxed);
    g_last_rx_ms.store(Stamp(t_us), std::memory_order_relaxed);
    if (auto* s = Get())
        s->OnRx(task, t_us, bytes, prev);
}

// Control-message task: one server message (classified by the caller, lengths only).
inline void OnCtrl(int64_t t_us, uint8_t kind, uint16_t a, uint8_t device_state) {
    auto* s = Get();
    if (s == nullptr)
        return;
    Event e;
    e.t_us = t_us;
    e.kind = kind;
    e.a = a;
    e.b = device_state;
    e.x = AgeMs(ToMs32(t_us), g_last_rx_ms.load(std::memory_order_relaxed));
    s->ctrl.Push(e);
}

// The local ring has exactly one producer: the task registered here (the main task, from
// Application::Initialize, which runs in the same task as Application::Run). Registered before
// the state listener exists and before any task that may change the state (activation, Wi-Fi
// portal) is created. Until it is registered, no local event is queued.
inline void SetLocalOwner(const void* task) {
    g_local_owner.store(task, std::memory_order_relaxed);
}
inline bool LocalOwner(const void* task) {
    const void* owner = g_local_owner.load(std::memory_order_relaxed);
    return owner != nullptr && owner == task;
}

inline void PushLocal(const void* task, const Event& e) {
    if (!LocalOwner(task))
        return;
    if (auto* s = Get())
        s->local.Push(e);
}

// State-change listener (any task; only the main task's transitions are queued).
inline void OnState(const void* task, int64_t t_us, uint8_t old_state, uint8_t new_state,
                    uint8_t listening_mode) {
    g_state.store(new_state, std::memory_order_relaxed);
    if (!LocalOwner(task)) {
        g_foreign.store(0x100u | new_state, std::memory_order_relaxed);
        return;
    }
    Event e;
    e.t_us = t_us;
    e.kind = kState;
    e.a = uint16_t(old_state | (new_state << 8));
    e.b = listening_mode;
    const uint32_t mark = g_close_mark.load(std::memory_order_relaxed);
    if (mark != 0) {
        e.x = AgeMs(ToMs32(t_us) & ~3u, mark & ~3u);
        e.b = uint8_t(listening_mode | ((mark & 3u) << 4));
    }
    if (auto* s = Get())
        s->local.Push(e);
}

inline void OnLocal(const void* task, int64_t t_us, uint8_t kind, uint16_t a = 0) {
    Event e;
    e.t_us = t_us;
    e.kind = kind;
    e.a = a;
    PushLocal(task, e);
}

// Any task: a channel close (MQTT or WebSocket) or an MQTT broker disconnect.
inline void MarkClose(int64_t t_us, uint32_t kind) {
    g_close_mark.store((Stamp(t_us) & ~3u) | (kind & 3u), std::memory_order_relaxed);
}
inline void MarkBrokerDown(int64_t t_us) {
    g_broker_down_ms.store(Stamp(t_us), std::memory_order_relaxed);
}

inline const char* KindName(uint8_t k) {
    switch (k) {
        case kTtsStart:
            return "tts_start";
        case kTtsStop:
            return "tts_stop";
        case kSentence:
            return "sentence";
        case kTtsOther:
            return "tts_other";
        case kStt:
            return "stt";
        case kLlm:
            return "llm";
        case kMcp:
            return "mcp";
        case kJsonOther:
            return "json";
        case kGoodbye:
            return "goodbye";
        case kState:
            return "state";
        case kAbort:
            return "abort";
        case kNetError:
            return "net_error";
        case kNetDown:
            return "net_down";
        default:
            return "?";
    }
}

// Anchor reasons (bitmask: merged anchors keep every reason).
enum Why : uint8_t {
    kWhyStop = 1,
    kWhyStt = 2,
    kWhyBye = 4,
    kWhySpkEnd = 8,
    kWhyNet = 16,
    kWhyControl = 32
};

// Reporter: runs in the 2K.2 task only. `out` receives one complete line at a time.
class Reporter {
public:
    struct Counters {
        uint32_t events = 0, made = 0, dumped = 0, merged = 0, late = 0, full = 0, torn = 0;
    };

    template <typename Out>
    void Run(State& s, int64_t now_us, Out&& out) {
        size_t printed = 0;
        bool drained = true;
        Event e;
        while (true) {
            Event c, l;
            const bool hc = s.ctrl.Peek(c), hl = s.local.Peek(l);
            if (!hc && !hl)
                break;
            if (printed == kMaxEventsPerReport) {
                drained = false;
                break;
            }
            if (hc && (!hl || c.t_us <= l.t_us)) {
                e = c;
                s.ctrl.Drop();
            } else {
                e = l;
                s.local.Drop();
            }
            PrintEvent(e, out);
            Track(e);
            ++printed;
            ++c_.events;
        }
        // Control anchor: Speaking for the whole pre-window and 10 s without another anchor.
        // Never before the last event already tracked, so the context (state, last sentence)
        // is the one at the anchor; it is then dumped by a later report if needed.
        int64_t ctl_t = now_us - int64_t(kPostBins + 2) * kBinUs;
        if (ctl_t < last_event_us_)
            ctl_t = last_event_us_;
        if (drained && speaking_ && ctl_t - speak_since_us_ >= int64_t(kControlLeadUs) &&
            ctl_t - last_anchor_us_ >= int64_t(kControlEveryUs))
            AddAnchor(ctl_t, kWhyControl, kNone, kStateSpeaking);
        size_t dumps = 0;
        while (n_anchors_ != 0) {
            const Anchor& a = anchors_[0];
            const uint32_t nb = BinOf(now_us), ab = BinOf(a.t_us);
            if (nb - (ab - kPreBins) >= kBins - 2) {
                ++c_.late;  // its pre-window is no longer in the history
            } else if (nb <= ab + kPostBins || dumps == kMaxDumpsPerReport) {
                break;  // not complete yet, or enough for this report
            } else {
                Dump(s, a, now_us, out);
                ++dumps;
                ++c_.dumped;
            }
            for (size_t i = 1; i < n_anchors_; ++i)
                anchors_[i - 1] = anchors_[i];
            --n_anchors_;
        }
        Marks(out);
        Fmt("td t=%lu st=%lu spk=%d ev=%lu pend=%lu/%lu drop=%lu/%lu fst=%lu "
            "anch=%lu/%lu/%lu/%lu/%lu torn=%lu in=%lu/%lu/%lu afe=%lu/%lu/%lu rx=%lu/%lu "
            "up=%lu/%lu rxsw=%lu/%lu",
            UL(ToMs32(now_us)), UL(g_state.load(std::memory_order_relaxed)), speaking_ ? 1 : 0,
            UL(c_.events), UL(s.ctrl.pending()), UL(s.local.pending()), UL(s.ctrl.dropped()),
            UL(s.local.dropped()), UL(g_foreign.load(std::memory_order_relaxed)), UL(c_.made),
            UL(c_.dumped), UL(c_.merged), UL(c_.late), UL(c_.full), UL(c_.torn), Ld(s.input_cost.n),
            Ld(s.input_cost.sum_us), Ld(s.input_cost.max_us), Ld(s.afe_cost.n),
            Ld(s.afe_cost.sum_us), Ld(s.afe_cost.max_us), Ld(s.rx_total), Ld(s.rx_bytes),
            Ld(s.up_total), Ld(s.up_fail), Ld(s.rx_switches), Ld(s.rx_overlaps));
        Emit(out);
    }

    const Counters& counters() const { return c_; }
    size_t anchors() const { return n_anchors_; }

private:
    struct Anchor {
        int64_t t_us = 0;
        uint32_t rx_age = kNone;
        uint8_t why = 0, state = 0;
        // tracked context at the anchor
        int64_t speak_since_us = 0;
        bool speaking = false;
        int64_t sent_us = 0;
        uint16_t sent_len = 0;
    };

    static unsigned long UL(uint64_t v) { return (unsigned long)v; }
    static unsigned long Ld(const std::atomic<uint32_t>& a) {
        return (unsigned long)a.load(std::memory_order_relaxed);
    }

    __attribute__((format(printf, 2, 3))) void Fmt(const char* fmt, ...) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(line_, sizeof(line_), fmt, ap);
        va_end(ap);
    }
    template <typename Out>
    void Emit(Out& out) {
        out(static_cast<const char*>(line_));
    }

    template <typename Out>
    void PrintEvent(const Event& e, Out& out) {
        const long long t = (long long)e.t_us;
        const long x = e.x == kNone ? -1L : long(e.x);
        switch (e.kind) {
            case kState:
                Fmt("td-ev t=%lld k=state old=%u new=%u mode=%u close=%u cage=%ld", t,
                    unsigned(e.a & 0xFF), unsigned(e.a >> 8), unsigned(e.b & 0x0F),
                    unsigned(e.b >> 4), x);
                Emit(out);
                break;
            case kAbort:
                Fmt("td-ev t=%lld k=abort reason=%u", t, unsigned(e.a));
                Emit(out);
                break;
            case kNetError:
            case kNetDown:
                Fmt("td-ev t=%lld k=%s", t, KindName(e.kind));
                Emit(out);
                break;
            default:
                Fmt("td-ev t=%lld k=%s a=%u st=%u rxage=%ld", t, KindName(e.kind), unsigned(e.a),
                    unsigned(e.b), x);
                Emit(out);
                break;
        }
    }

    void Track(const Event& e) {
        if (e.t_us > last_event_us_)
            last_event_us_ = e.t_us;
        switch (e.kind) {
            case kTtsStop:
                AddAnchor(e.t_us, kWhyStop, e.x, e.b);
                break;
            case kStt:
                AddAnchor(e.t_us, kWhyStt, e.x, e.b);
                break;
            case kGoodbye:
                AddAnchor(e.t_us, kWhyBye, e.x, e.b);
                break;
            case kSentence:
                sent_us_ = e.t_us;
                sent_len_ = e.a;
                break;
            case kNetError:
            case kNetDown:
                AddAnchor(e.t_us, kWhyNet, kNone, state_);
                break;
            case kState: {
                const uint8_t old_state = uint8_t(e.a & 0xFF), new_state = uint8_t(e.a >> 8);
                state_ = new_state;
                if (new_state == kStateSpeaking && !speaking_) {
                    speaking_ = true;
                    speak_since_us_ = e.t_us;
                } else if (new_state != kStateSpeaking && speaking_) {
                    speaking_ = false;
                    if (old_state == kStateSpeaking)
                        AddAnchor(e.t_us, kWhySpkEnd, kNone, new_state);
                }
                break;
            }
            default:
                break;
        }
    }

    void AddAnchor(int64_t t_us, uint8_t why, uint32_t rx_age, uint8_t state) {
        if (last_anchor_us_ != 0 && t_us - last_anchor_us_ < int64_t(kMergeUs) &&
            t_us >= last_anchor_us_) {
            ++c_.merged;
            if (n_anchors_ != 0 && anchors_[n_anchors_ - 1].t_us == last_anchor_us_)
                anchors_[n_anchors_ - 1].why |= why;
            return;
        }
        last_anchor_us_ = t_us;
        if (n_anchors_ == kMaxAnchors) {
            ++c_.full;
            return;
        }
        Anchor& a = anchors_[n_anchors_++];
        a = Anchor{};
        a.t_us = t_us;
        a.why = why;
        a.rx_age = rx_age;
        a.state = state;
        a.speaking = speaking_ || (why & kWhySpkEnd) != 0;
        a.speak_since_us = speak_since_us_;
        a.sent_us = sent_us_;
        a.sent_len = sent_len_;
        ++c_.made;
    }

    template <typename Out>
    void Dump(State& s, const Anchor& a, int64_t now_us, Out& out) {
        const uint32_t ab = BinOf(a.t_us), b0 = ab - kPreBins;
        constexpr uint32_t kCount = kPreBins + kPostBins + 1;
        // Context from the bins (100 ms resolution).
        uint32_t rx1s = 0, gap2s = 0, resets = 0, fails = 0, rx_since = 0, suspect = 0;
        bool sus_1s = false, sus_2s = false, sus_since = false;
        int64_t last_rx_us = 0;
        const uint32_t sb = BinOf(a.sent_us), nb = BinOf(now_us);
        const bool since_ok = a.sent_us != 0 && sb <= ab && nb - sb < kBins - 2;
        if (since_ok) {
            // Packets after the bin of the sentence and before the bin of the anchor.
            BinRing<kNetWords>::Words r{};
            for (uint32_t b = sb + 1; b < ab; ++b) {
                sus_since |= s.RxSuspect(b);
                if (Count(s.rx.Read(b, r)) == BinRing<kNetWords>::kOk)
                    rx_since += r[kNetCount];
            }
        }
        BinRing<kNetWords>::Words w{};
        BinRing<kAfeWords>::Words f{};
        for (uint32_t i = 0; i < kCount; ++i) {
            const uint32_t b = b0 + i;
            if (s.RxSuspect(b)) {
                ++suspect;
                sus_1s |= b < ab && b + 10 >= ab;
                sus_2s |= b <= ab && b + 20 >= ab;
            }
            if (Count(s.rx.Read(b, w)) == BinRing<kNetWords>::kOk) {
                if (b < ab) {
                    if (b + 10 >= ab)
                        rx1s += w[kNetCount];
                    if (b + 20 >= ab && w[kNetMaxGap] > gap2s)
                        gap2s = w[kNetMaxGap];
                    if (w[kNetCount] != 0)
                        last_rx_us = int64_t(b) * kBinUs + int64_t(w[kNetExtra] >> 16) * 1000;
                }
            }
            if (Count(s.up.Read(b, w)) == BinRing<kNetWords>::kOk)
                fails += w[kNetExtra];
            if (Count(s.afe.Read(b, f)) == BinRing<kAfeWords>::kOk)
                resets += f[kAfeResets];
        }
        uint32_t rx_age = a.rx_age;
        if (rx_age == kNone && last_rx_us != 0 && a.t_us > last_rx_us)
            rx_age = Sat32(uint64_t(a.t_us - last_rx_us) / 1000);
        if (rx_age != kNone && rx_age > gap2s)
            gap2s = rx_age;
        // Suspect rx bins (two receive tasks may have overlapped): never reported as valid.
        const long rx1s_v = sus_1s ? -1L : long(rx1s), gap2s_v = sus_2s ? -1L : long(gap2s);
        const long rxage_v = sus_2s || rx_age == kNone ? -1L : long(rx_age);
        const long since_v = since_ok && !sus_since ? long(rx_since) : -1L;
        const long spk = a.speaking ? long((a.t_us - a.speak_since_us) / 1000) : -1L;
        const long sent_age = a.sent_us ? long((a.t_us - a.sent_us) / 1000) : -1L;
        Fmt("td-snap t=%lld why=%u st=%u spk=%ld rxage=%ld rx1s=%ld gap2s=%ld sent=%ld/%u/%ld "
            "rxc=%lu rst=%lu fail=%lu delay=%lu b0=%lu n=%lu at=%lu",
            (long long)a.t_us, unsigned(a.why), unsigned(a.state), spk, rxage_v, rx1s_v, gap2s_v,
            sent_age, unsigned(a.sent_len), since_v, UL(suspect), UL(resets), UL(fails),
            UL(uint64_t(now_us - a.t_us) / 1000), UL(b0), UL(kCount), UL(kPreBins));
        Emit(out);
        Series(s, a, b0, kCount, 0, out);
        Series(s, a, b0, kCount, 1, out);
        Series(s, a, b0, kCount, 2, out);
        Series(s, a, b0, kCount, 3, out);
        Series(s, a, b0, kCount, 4, out);
        Series(s, a, b0, kCount, 5, out);
        Series(s, a, b0, kCount, 6, out);
    }

    // One line per series: m1, m2, rf, out (dBFS), vad (ms of VAD), rx, up (packets). "x": no
    // data for that bin (no audio in it), "e": overwritten, "?": torn, "c": rx bin suspect.
    template <typename Out>
    void Series(State& s, const Anchor& a, uint32_t b0, uint32_t count, int series, Out& out) {
        static constexpr const char* kName[] = {"m1", "m2", "rf", "out", "vad", "rx", "up"};
        int len =
            snprintf(line_, sizeof(line_), "td-%s t=%lld v=", kName[series], (long long)a.t_us);
        for (uint32_t i = 0; i < count && len > 0 && size_t(len) + 13 < sizeof(line_); ++i) {
            const uint32_t b = b0 + i;
            char v[12] = "x";
            if (series <= 2) {
                BinRing<kInWords>::Words w{};
                const auto r = Count(s.input.Read(b, w));
                if (r == BinRing<kInWords>::kOk && w[kInSamples] != 0)
                    snprintf(v, sizeof(v), "%d", DbFs(MeanSquare(w[series], w[kInSamples])));
                else
                    Mark(r, v);
            } else if (series <= 4) {
                BinRing<kAfeWords>::Words w{};
                const auto r = Count(s.afe.Read(b, w));
                if (r == BinRing<kAfeWords>::kOk && w[kAfeSamples] != 0)
                    snprintf(v, sizeof(v), "%d",
                             series == 3 ? DbFs(MeanSquare(w[kAfeOut], w[kAfeSamples]))
                                         : int(w[kAfeVadSamples] / kSamplesPerMs));
                else
                    Mark(r, v);
            } else {
                BinRing<kNetWords>::Words w{};
                const auto r = Count((series == 5 ? s.rx : s.up).Read(b, w));
                if (series == 5 && s.RxSuspect(b))
                    snprintf(v, sizeof(v), "c");  // possibly written by two receive tasks
                else if (r == BinRing<kNetWords>::kOk)
                    snprintf(v, sizeof(v), "%lu", UL(w[kNetCount]));
                else if (r == BinRing<kNetWords>::kEmpty)
                    snprintf(v, sizeof(v), "0");  // event-driven: nothing in that bin
                else
                    Mark(r, v);
            }
            len += snprintf(line_ + len, sizeof(line_) - size_t(len), i ? ",%s" : "%s", v);
        }
        out(static_cast<const char*>(line_));
    }

    template <typename R>
    R Count(R r) {
        if (r == R(3))  // kTorn
            ++c_.torn;
        return r;
    }
    template <typename R>
    static void Mark(R r, char* v) {
        v[0] = r == R(2) ? 'e' : r == R(3) ? '?' : 'x';
        v[1] = 0;
    }

    template <typename Out>
    void Marks(Out& out) {
        const uint32_t m = g_close_mark.load(std::memory_order_relaxed);
        if (m != last_mark_) {
            last_mark_ = m;
            Fmt("td-mark k=close kind=%lu t=%lu", UL(m & 3u), UL(m & ~3u));
            Emit(out);
        }
        const uint32_t d = g_broker_down_ms.load(std::memory_order_relaxed);
        if (d != last_broker_) {
            last_broker_ = d;
            Fmt("td-mark k=broker_down t=%lu", UL(d));
            Emit(out);
        }
    }

    std::array<Anchor, kMaxAnchors> anchors_{};
    size_t n_anchors_ = 0;
    int64_t last_anchor_us_ = 0, last_event_us_ = 0, speak_since_us_ = 0, sent_us_ = 0;
    uint16_t sent_len_ = 0;
    uint8_t state_ = 0;
    bool speaking_ = false;
    uint32_t last_mark_ = 0, last_broker_ = 0;
    Counters c_;
    char line_[400] = {};
};

}  // namespace turndiag
