#pragma once
// Barge-in diagnostics (CONFIG_SPUC_BARGEIN_DIAG): observational only.
//
// Records aggregated statistics and timestamped events so that a Speaking -> Listening
// transition can be classified offline (normal TTS end, server barge-in, echo-like, user).
// It never stores PCM, encoded audio or text: only energies (mean square), counts, lengths,
// states and timestamps (esp_timer microseconds, the same monotonic clock everywhere).
//
// Producers (each a few relaxed atomic stores, no lock, no allocation, no wait, no log):
//   audio_input  OnBlock()     per 10 ms capture block: mic1/mic2/reference energy, aggregated
//                              into 100 ms frames; optional copy for the delay estimate.
//   opus_codec   OnUplink()    per 60 ms frame actually sent: its energy.
//   any task     RecordEvent() tts/stt/abort/state/volume/VAD/P4 events (multi-producer).
//   transport    OnAudioRx()   time of the last received TTS audio packet.
// Consumer: the 2K.2 reporter task (priority 0) reads the rings, extracts the 3 s before each
// tts stop / stt, runs the cross-correlation and prints. Nothing here runs in an ISR or in the
// AFE feed/fetch path except RecordEvent() (VAD, P4) which is a handful of atomic operations.
//
// Rings use per-slot sequence numbers (seqlock) over relaxed 32-bit atomic words, so a reader
// never blocks a writer and detects overwritten or torn slots (counted as lost, never shown as
// silence). Header-only and free of IDF dependencies for host tests.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace bargein {

// ------------------------------------------------------------------ energy / dB
// Mean square of int16 samples (full scale 32768^2 = 1073741824 fits in uint32).
inline uint32_t MeanSquare(uint64_t sum_squares, uint32_t count) {
    return count ? uint32_t(std::min<uint64_t>(sum_squares / count, 0xFFFFFFFFull)) : 0;
}
// dB relative to full scale, in tenths of dB. 0 (digital silence) -> kSilenceDb10.
constexpr int kSilenceDb10 = -990;
inline int DbFs10(uint32_t mean_square) {
    if (mean_square == 0)
        return kSilenceDb10;
    const double db = 10.0 * std::log10(double(mean_square) / 1073741824.0);
    return std::max(kSilenceDb10, int(std::lround(db * 10.0)));
}

// ------------------------------------------------------------------ seqlock ring
// Records are W x uint32 words. Single producer (Push) or multiple producers (Claim/Publish).
template <size_t W, size_t N>
class Ring {
public:
    using Record = std::array<uint32_t, W>;
    static constexpr size_t kCapacity = N;

    void Push(const Record& r) { Write(head_.load(std::memory_order_relaxed), r, true); }
    // Multi-producer: claim a global index, then fill it.
    void PushShared(const Record& r) {
        Write(head_.fetch_add(1, std::memory_order_acq_rel), r, false);
    }
    uint32_t Head() const { return head_.load(std::memory_order_acquire); }

    enum class Got : uint8_t { Ok, Lost, Pending };
    // Item `index` (global). Lost: overwritten by a newer item. Pending: claimed, not yet
    // published (multi-producer) or being written.
    Got Read(uint32_t index, Record& out) const {
        const Slot& s = slots_[index % N];
        const uint32_t want = 2 * index + 2;
        const uint32_t a = s.seq.load(std::memory_order_acquire);
        if (a != want)
            return int32_t(a - want) > 0 ? Got::Lost : Got::Pending;
        for (size_t w = 0; w < W; ++w)
            out[w] = s.words[w].load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        return s.seq.load(std::memory_order_relaxed) == a ? Got::Ok : Got::Lost;
    }

private:
    struct Slot {
        std::atomic<uint32_t> seq{0};
        std::array<std::atomic<uint32_t>, W> words{};
    };
    void Write(uint32_t index, const Record& r, bool single) {
        Slot& s = slots_[index % N];
        s.seq.store(2 * index + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        for (size_t w = 0; w < W; ++w)
            s.words[w].store(r[w], std::memory_order_relaxed);
        s.seq.store(2 * index + 2, std::memory_order_release);
        if (single)
            head_.store(index + 1, std::memory_order_release);
    }
    std::array<Slot, N> slots_{};
    std::atomic<uint32_t> head_{0};
};

inline uint32_t Lo(int64_t t) { return uint32_t(uint64_t(t)); }
inline uint32_t Hi(int64_t t) { return uint32_t(uint64_t(t) >> 32); }
inline int64_t Join(uint32_t lo, uint32_t hi) { return int64_t((uint64_t(hi) << 32) | lo); }

// ------------------------------------------------------------------ records
// 100 ms capture frame: [t_lo, t_hi, m1_ms, m2_ms, ref_ms, info]
//   t = capture end of the last block; info = blocks(8) | gap(1)<<8 | ref_missing(16)<<16
struct Frame {
    int64_t end_us = 0;
    uint32_t mic1 = 0, mic2 = 0, ref = 0;  // mean squares
    uint32_t blocks = 0, ref_missing = 0;
    bool gap = false;
};
using FrameRing = Ring<6, 160>;  // 16 s
inline FrameRing::Record Pack(const Frame& f) {
    return {Lo(f.end_us),
            Hi(f.end_us),
            f.mic1,
            f.mic2,
            f.ref,
            (f.blocks & 0xFF) | (f.gap ? 0x100u : 0u) |
                (std::min<uint32_t>(f.ref_missing, 0xFFFF) << 16)};
}
inline Frame UnpackFrame(const FrameRing::Record& r) {
    Frame f;
    f.end_us = Join(r[0], r[1]);
    f.mic1 = r[2];
    f.mic2 = r[3];
    f.ref = r[4];
    f.blocks = r[5] & 0xFF;
    f.gap = r[5] & 0x100;
    f.ref_missing = r[5] >> 16;
    return f;
}
// Uplink frame actually sent: [t_lo, t_hi, mean_square, samples]
using UplinkRing = Ring<4, 320>;  // ~19 s of 60 ms frames

enum Kind : uint16_t {
    kTtsStart = 1,
    kTtsStop = 2,       // aux16 = device state; aux32 = PackStopContext()
    kSentence = 3,      // aux16 = text length (bytes), never the text
    kStt = 4,           // aux16 = text length (bytes), aux32 = device state
    kAbort = 5,         // aux16 = reason
    kState = 6,         // aux16 = new state
    kVolume = 7,        // aux16 = output volume (percent), aux32 = 1 at Speaking entry
    kVad = 8,           // aux16 = AFE vad_state
    kP4Open = 9,        // aux32 = reset epoch
    kP4Recovered = 10,  // aux32 = microseconds until the first admitted block
};
struct Event {
    int64_t t_us = 0;
    uint16_t kind = 0, aux16 = 0;
    uint32_t aux32 = 0;
};
using EventRing = Ring<4, 256>;
inline EventRing::Record Pack(const Event& e) {
    return {Lo(e.t_us), Hi(e.t_us), uint32_t(e.kind) | (uint32_t(e.aux16) << 16), e.aux32};
}
inline Event UnpackEvent(const EventRing::Record& r) {
    return {Join(r[0], r[1]), uint16_t(r[2] & 0xFFFF), uint16_t(r[2] >> 16), r[3]};
}
// tts stop context: ms since the last TTS audio packet (16 bits, 0xFFFF = none/overflow),
// decode queue depth (8), playback queue depth (4), lock busy (1), playback idle (1).
inline uint32_t PackStopContext(uint32_t ms_since_audio, uint32_t decode_depth,
                                uint32_t playback_depth, bool busy, bool idle) {
    return std::min<uint32_t>(ms_since_audio, 0xFFFF) |
           (std::min<uint32_t>(decode_depth, 0xFF) << 16) |
           (std::min<uint32_t>(playback_depth, 0xF) << 24) | (busy ? 1u << 28 : 0u) |
           (idle ? 1u << 31 : 0u);
}

// ------------------------------------------------------------------ block aggregation
// Single producer (audio_input). Accumulates 10 blocks of 10 ms into one 100 ms frame.
class FrameAggregator {
public:
    static constexpr uint32_t kBlocksPerFrame = 10;
    // mics: interleaved [m1, m2] x n; ref: n samples. Returns true when a frame was emitted.
    bool AddBlock(const int16_t* mics, const int16_t* ref, size_t n, int64_t end_us,
                  bool consecutive, uint32_t ref_missing, FrameRing& out) {
        uint64_t s1 = 0, s2 = 0, sr = 0;
        for (size_t i = 0; i < n; ++i) {
            const int32_t a = mics[2 * i], b = mics[2 * i + 1], c = ref[i];
            s1 += uint64_t(a * a);
            s2 += uint64_t(b * b);
            sr += uint64_t(c * c);
        }
        sum1_ += s1;
        sum2_ += s2;
        sumr_ += sr;
        samples_ += uint32_t(n);
        gap_ |= !consecutive;
        missing_ += ref_missing;
        if (++blocks_ < kBlocksPerFrame)
            return false;
        Frame f;
        f.end_us = end_us;
        f.mic1 = MeanSquare(sum1_, samples_);
        f.mic2 = MeanSquare(sum2_, samples_);
        f.ref = MeanSquare(sumr_, samples_);
        f.blocks = blocks_;
        f.gap = gap_;
        f.ref_missing = missing_;
        out.Push(Pack(f));
        sum1_ = sum2_ = sumr_ = 0;
        samples_ = blocks_ = missing_ = 0;
        gap_ = false;
        return true;
    }

private:
    uint64_t sum1_ = 0, sum2_ = 0, sumr_ = 0;
    uint32_t samples_ = 0, blocks_ = 0, missing_ = 0;
    bool gap_ = false;
};

// ------------------------------------------------------------------ delay snapshot
// One-shot copy of consecutive mic1/reference samples requested by the reporter. The producer
// only copies while the state is Filling; the consumer only reads in Ready. No waiting.
template <size_t L>
class Snapshot {
public:
    static constexpr size_t kLength = L;
    enum State : uint32_t { kIdle = 0, kRequested = 1, kFilling = 2, kReady = 3 };
    void Request() {
        uint32_t s = kIdle;
        state_.compare_exchange_strong(s, kRequested, std::memory_order_acq_rel);
    }
    // Producer side, per block. Restarts (counted) when the capture is not consecutive.
    void AddBlock(const int16_t* mics, const int16_t* ref, size_t n, bool consecutive,
                  int64_t end_us) {
        uint32_t s = state_.load(std::memory_order_acquire);
        if (s == kRequested) {
            pos_ = 0;
            state_.store(kFilling, std::memory_order_relaxed);
            s = kFilling;
        } else if (s == kFilling && !consecutive) {
            pos_ = 0;
            restarts_.fetch_add(1, std::memory_order_relaxed);
        }
        if (s != kFilling)
            return;
        const size_t take = std::min(n, L - pos_);
        for (size_t i = 0; i < take; ++i) {
            mic_[pos_ + i] = mics[2 * i];
            ref_[pos_ + i] = ref[i];
        }
        pos_ += take;
        if (pos_ == L) {
            end_us_ = end_us;
            state_.store(kReady, std::memory_order_release);
        }
    }
    bool Ready() const { return state_.load(std::memory_order_acquire) == kReady; }
    const int16_t* mic() const { return mic_.data(); }
    const int16_t* ref() const { return ref_.data(); }
    int64_t end_us() const { return end_us_; }
    void Release() { state_.store(kIdle, std::memory_order_release); }
    uint32_t restarts() const { return restarts_.load(std::memory_order_relaxed); }

private:
    std::atomic<uint32_t> state_{kIdle}, restarts_{0};
    size_t pos_ = 0;
    int64_t end_us_ = 0;
    std::array<int16_t, L> mic_{}, ref_{};
};

// ------------------------------------------------------------------ cross-correlation
// Normalized cross-correlation of mic against ref over lags [min_lag, max_lag] samples.
// Positive lag: mic[n + lag] matches ref[n] (the microphone is late with respect to the
// reference the AEC receives). Window `window` samples, starting at n0 = max(0, -min_lag).
struct DelayEstimate {
    enum Flags : uint32_t { kValid = 1, kLowSignal = 2, kAmbiguous = 4, kEdge = 8, kBadArgs = 16 };
    int lag = 0;       // samples
    float peak = 0;    // |normalized correlation| at the best lag, 0..1
    float second = 0;  // best |correlation| at least `guard` samples away from `lag`
    int second_lag = 0;
    int ref_db10 = kSilenceDb10, mic_db10 = kSilenceDb10;
    uint32_t flags = 0;
};
struct DelayConfig {
    int min_lag = -32, max_lag = 160;
    size_t window = 1024;
    int ref_min_db10 = -450, mic_min_db10 = -650;  // insufficient signal below these
    float min_peak = 0.3f;
    float ambiguity_ratio = 0.8f;  // second/peak above this -> ambiguous
    int guard = 8;                 // samples around the peak excluded from `second`
};
inline size_t DelaySamplesNeeded(const DelayConfig& c) {
    return c.window + size_t(std::max(0, -c.min_lag)) + size_t(std::max(0, c.max_lag));
}
// `scratch` holds one float per lag (caller-provided: the reporter's stack is small).
inline DelayEstimate EstimateDelay(const int16_t* ref, const int16_t* mic, size_t length,
                                   const DelayConfig& c, float* scratch, size_t scratch_len) {
    DelayEstimate e;
    if (c.min_lag > c.max_lag || DelaySamplesNeeded(c) > length || c.window == 0 ||
        scratch == nullptr || size_t(c.max_lag - c.min_lag + 1) > scratch_len) {
        e.flags = DelayEstimate::kBadArgs;
        return e;
    }
    const size_t n0 = size_t(std::max(0, -c.min_lag));
    uint64_t eref = 0;
    for (size_t n = 0; n < c.window; ++n)
        eref += uint64_t(int32_t(ref[n0 + n]) * ref[n0 + n]);
    // mic energy over the window at the first lag, updated incrementally per lag
    const size_t m0 = size_t(int64_t(n0) + c.min_lag);
    uint64_t emic = 0;
    for (size_t n = 0; n < c.window; ++n)
        emic += uint64_t(int32_t(mic[m0 + n]) * mic[m0 + n]);
    e.ref_db10 = DbFs10(MeanSquare(eref, uint32_t(c.window)));
    double best = -1;
    int best_lag = c.min_lag;
    float* corr = scratch;  // |r| per lag, to find the second peak afterwards
    uint64_t emic_at_best = emic;
    for (int k = c.min_lag; k <= c.max_lag; ++k) {
        const size_t m = size_t(int64_t(n0) + k);
        int64_t dot = 0;
        for (size_t n = 0; n < c.window; ++n)
            dot += int64_t(int32_t(ref[n0 + n]) * mic[m + n]);
        const double den = std::sqrt(double(eref) * double(emic));
        const double r = den > 0 ? std::fabs(double(dot)) / den : 0.0;
        corr[k - c.min_lag] = float(r);
        if (r > best) {
            best = r;
            best_lag = k;
            emic_at_best = emic;
        }
        if (k < c.max_lag) {  // slide the mic window by one sample
            const int32_t out = mic[m], in = mic[m + c.window];
            emic = emic - uint64_t(out * out) + uint64_t(in * in);
        }
    }
    e.lag = best_lag;
    e.peak = float(std::max(0.0, best));
    e.mic_db10 = DbFs10(MeanSquare(emic_at_best, uint32_t(c.window)));
    for (int k = c.min_lag; k <= c.max_lag; ++k) {
        if (std::abs(k - best_lag) <= c.guard)
            continue;
        if (corr[k - c.min_lag] > e.second) {
            e.second = corr[k - c.min_lag];
            e.second_lag = k;
        }
    }
    if (e.ref_db10 < c.ref_min_db10 || e.mic_db10 < c.mic_min_db10 || e.peak < c.min_peak)
        e.flags |= DelayEstimate::kLowSignal;
    if (e.peak > 0 && e.second >= c.ambiguity_ratio * e.peak)
        e.flags |= DelayEstimate::kAmbiguous;
    if (best_lag == c.min_lag || best_lag == c.max_lag)
        e.flags |= DelayEstimate::kEdge;
    if (!(e.flags & (DelayEstimate::kLowSignal | DelayEstimate::kAmbiguous | DelayEstimate::kEdge)))
        e.flags |= DelayEstimate::kValid;
    return e;
}

// ------------------------------------------------------------------ history extraction
// Mean square per bin over the `bins` x `bin_us` before `t_end_us` (bin 0 = oldest).
// present[i] = number of records whose timestamp falls in the bin (0 -> no data, which is not
// silence); lost = ring items in range that were overwritten or torn.
struct Bins {
    static constexpr size_t kMax = 32;  // small: extracted on the reporter's stack
    size_t count = 0;
    std::array<uint32_t, kMax> mean_square{};
    std::array<uint8_t, kMax> present{};
    uint32_t lost = 0;
};
template <size_t W, size_t N, typename Time, typename Value>
Bins ExtractBins(const Ring<W, N>& ring, int64_t t_end_us, size_t bins, int64_t bin_us,
                 Time time_of, Value value_of) {
    Bins out;
    out.count = std::min(bins, Bins::kMax);
    std::array<uint64_t, Bins::kMax> sum{};
    const int64_t t_begin = t_end_us - int64_t(out.count) * bin_us;
    const uint32_t head = ring.Head();
    const uint32_t span = uint32_t(std::min<size_t>(N, head));
    for (uint32_t back = 1; back <= span; ++back) {
        const uint32_t idx = head - back;
        typename Ring<W, N>::Record r;
        const auto got = ring.Read(idx, r);
        if (got != Ring<W, N>::Got::Ok) {
            ++out.lost;
            continue;
        }
        const int64_t t = time_of(r);
        if (t >= t_end_us)
            continue;
        if (t < t_begin)
            break;  // records are in time order
        const size_t b = size_t((t - t_begin) / bin_us);
        if (b < out.count) {
            sum[b] += value_of(r);
            out.present[b] = uint8_t(std::min(255, out.present[b] + 1));
        }
    }
    for (size_t b = 0; b < out.count; ++b)
        out.mean_square[b] = out.present[b] ? uint32_t(sum[b] / out.present[b]) : 0;
    return out;
}

// ------------------------------------------------------------------ shared state
constexpr size_t kSnapshotLength = 2048;  // >= DelaySamplesNeeded for the configured lags
constexpr size_t kMaxLags = 1025;         // max_lag - min_lag + 1 (Kconfig ranges)
struct Buffers {
    FrameRing frames;
    UplinkRing uplink;
    EventRing events;
    Snapshot<kSnapshotLength> snapshot;
    std::array<float, kMaxLags> correlation{};  // reporter scratch
};
struct Counters {
    std::atomic<int64_t> last_audio_rx_us{0};
    std::atomic<uint32_t> audio_rx{0};
    std::atomic<uint32_t> block_hook_max_us{0}, block_hook_sum_us{0}, block_hook_n{0};
    std::atomic<uint32_t> uplink_hook_max_us{0}, uplink_hook_sum_us{0}, uplink_hook_n{0};
    std::atomic<uint32_t> not_ready{0};  // producer calls before the buffers existed
};
inline void RecordCost(std::atomic<uint32_t>& max, std::atomic<uint32_t>& sum,
                       std::atomic<uint32_t>& n, uint32_t us) {
    sum.fetch_add(us, std::memory_order_relaxed);
    n.fetch_add(1, std::memory_order_relaxed);
    uint32_t cur = max.load(std::memory_order_relaxed);
    while (us > cur && !max.compare_exchange_weak(cur, us, std::memory_order_relaxed)) {
    }
}

inline std::atomic<Buffers*> g_buffers{nullptr};  // allocated once (PSRAM) by the reporter
inline Counters g_counters;

inline void RecordEvent(int64_t t_us, uint16_t kind, uint16_t aux16 = 0, uint32_t aux32 = 0) {
    if (Buffers* b = g_buffers.load(std::memory_order_acquire))
        b->events.PushShared(Pack(Event{t_us, kind, aux16, aux32}));
    else
        g_counters.not_ready.fetch_add(1, std::memory_order_relaxed);
}
inline void OnAudioRx(int64_t t_us) {
    g_counters.last_audio_rx_us.store(t_us, std::memory_order_relaxed);
    g_counters.audio_rx.fetch_add(1, std::memory_order_relaxed);
}
inline void OnUplink(const int16_t* pcm, size_t n, int64_t t_us) {
    Buffers* b = g_buffers.load(std::memory_order_acquire);
    if (!b) {
        g_counters.not_ready.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    uint64_t s = 0;
    for (size_t i = 0; i < n; ++i)
        s += uint64_t(int32_t(pcm[i]) * pcm[i]);
    b->uplink.Push({Lo(t_us), Hi(t_us), MeanSquare(s, uint32_t(n)), uint32_t(n)});
}

}  // namespace bargein
