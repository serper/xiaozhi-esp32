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
// Inverse of DbFs10 (mean square at a level in tenths of dBFS), for thresholds.
inline uint32_t MeanSquareAtDb10(int db10) {
    return uint32_t(std::lround(1073741824.0 * std::pow(10.0, double(db10) / 100.0)));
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
// 100 ms capture frame: [t_lo, t_hi, m1_ms, m2_ms, ref_ms, info, m1_sum, m2_sum]
//   t = capture end of the last block; info = blocks(8) | gap(1)<<8 | ref_missing(16)<<16
//   m*_sum = signed sum of the samples (mean = sum / (blocks * 160)), for the DC component.
struct Frame {
    int64_t end_us = 0;
    uint32_t mic1 = 0, mic2 = 0, ref = 0;  // mean squares
    uint32_t blocks = 0, ref_missing = 0;
    bool gap = false;
    int32_t sum1 = 0, sum2 = 0;  // |sum| <= 10 * 160 * 32768 fits
};
using FrameRing = Ring<8, 160>;  // 16 s
inline FrameRing::Record Pack(const Frame& f) {
    return {Lo(f.end_us),
            Hi(f.end_us),
            f.mic1,
            f.mic2,
            f.ref,
            (f.blocks & 0xFF) | (f.gap ? 0x100u : 0u) |
                (std::min<uint32_t>(f.ref_missing, 0xFFFF) << 16),
            uint32_t(f.sum1),
            uint32_t(f.sum2)};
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
    f.sum1 = int32_t(r[6]);
    f.sum2 = int32_t(r[7]);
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
        int32_t m1 = 0, m2 = 0;
        for (size_t i = 0; i < n; ++i) {
            const int32_t a = mics[2 * i], b = mics[2 * i + 1], c = ref[i];
            s1 += uint64_t(a * a);
            s2 += uint64_t(b * b);
            sr += uint64_t(c * c);
            m1 += a;
            m2 += b;
        }
        last_ref_ms_ = MeanSquare(sr, uint32_t(n));
        sum1_ += s1;
        sum2_ += s2;
        sumr_ += sr;
        lin1_ += m1;
        lin2_ += m2;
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
        f.sum1 = lin1_;
        f.sum2 = lin2_;
        out.Push(Pack(f));
        sum1_ = sum2_ = sumr_ = 0;
        lin1_ = lin2_ = 0;
        samples_ = blocks_ = missing_ = 0;
        gap_ = false;
        return true;
    }
    // Mean square of the reference in the last block (arms the delay snapshot).
    uint32_t LastBlockRefMeanSquare() const { return last_ref_ms_; }

private:
    uint64_t sum1_ = 0, sum2_ = 0, sumr_ = 0;
    int32_t lin1_ = 0, lin2_ = 0;
    uint32_t samples_ = 0, blocks_ = 0, missing_ = 0, last_ref_ms_ = 0;
    bool gap_ = false;
};

// Window statistics of both microphones from the 100 ms frames whose end lies in [from, to):
// total mean square, mean (DC, in LSB) and the AC power (mean square minus mean^2), plus the
// quietest 100 ms AC power (noise floor proxy). Reporter only.
struct MicStats {
    uint32_t frames = 0, lost = 0;
    double ms[2] = {0, 0}, mean[2] = {0, 0}, ac[2] = {0, 0}, ac_min[2] = {0, 0};
};
inline MicStats ExtractMicStats(const FrameRing& ring, int64_t from, int64_t to) {
    MicStats s;
    double sum_ms[2] = {0, 0}, sum_lin[2] = {0, 0}, samples = 0;
    double ac_min[2] = {1e30, 1e30};
    const uint32_t head = ring.Head();
    const uint32_t span = uint32_t(std::min<size_t>(FrameRing::kCapacity, head));
    for (uint32_t back = 1; back <= span; ++back) {
        FrameRing::Record r;
        if (ring.Read(head - back, r) != FrameRing::Got::Ok) {
            ++s.lost;
            continue;
        }
        const Frame f = UnpackFrame(r);
        if (f.end_us >= to)
            continue;
        if (f.end_us < from)
            break;
        const double n = double(f.blocks) * 160.0;
        if (n <= 0)
            continue;
        ++s.frames;
        const double ms[2] = {double(f.mic1), double(f.mic2)};
        const double lin[2] = {double(f.sum1), double(f.sum2)};
        for (int c = 0; c < 2; ++c) {
            sum_ms[c] += ms[c] * n;
            sum_lin[c] += lin[c];
            const double mean = lin[c] / n;
            ac_min[c] = std::min(ac_min[c], std::max(0.0, ms[c] - mean * mean));
        }
        samples += n;
    }
    if (samples > 0) {
        for (int c = 0; c < 2; ++c) {
            s.ms[c] = sum_ms[c] / samples;
            s.mean[c] = sum_lin[c] / samples;
            s.ac[c] = std::max(0.0, s.ms[c] - s.mean[c] * s.mean[c]);
            s.ac_min[c] = ac_min[c];
        }
    }
    return s;
}
inline int DbFs10d(double mean_square) {
    return DbFs10(uint32_t(std::min(mean_square + 0.5, 4294967295.0)));
}

// ------------------------------------------------------------------ delay snapshot
// One-shot copy of consecutive mic1/reference samples requested by the reporter. The producer
// only copies while the state is Filling; the consumer only reads in Ready. No waiting.
// Request(arm): filling starts at the first block whose reference mean square reaches `arm`
// (0 = immediately), so the copy lands on playback instead of a pause. Cancel() withdraws a
// request that has not started filling; a request never accumulates (one at a time).
template <size_t L>
class Snapshot {
public:
    static constexpr size_t kLength = L;
    enum State : uint32_t { kIdle = 0, kRequested = 1, kFilling = 2, kReady = 3 };
    bool Request(uint32_t arm_mean_square = 0) {
        uint32_t s = kIdle;
        arm_.store(arm_mean_square, std::memory_order_relaxed);
        return state_.compare_exchange_strong(s, kRequested, std::memory_order_acq_rel);
    }
    bool Cancel() {
        uint32_t s = kRequested;
        return state_.compare_exchange_strong(s, kIdle, std::memory_order_acq_rel);
    }
    // Producer side, per block. Restarts (counted) when the capture is not consecutive.
    void AddBlock(const int16_t* mics, const int16_t* ref, size_t n, bool consecutive,
                  int64_t end_us, uint32_t block_ref_mean_square = 0xFFFFFFFFu) {
        uint32_t s = state_.load(std::memory_order_acquire);
        if (s == kRequested) {
            if (block_ref_mean_square < arm_.load(std::memory_order_relaxed))
                return;  // armed: wait for playback
            uint32_t expect = kRequested;
            if (!state_.compare_exchange_strong(expect, kFilling, std::memory_order_acq_rel))
                return;  // cancelled meanwhile
            pos_ = 0;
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
    std::atomic<uint32_t> state_{kIdle}, restarts_{0}, arm_{0};
    size_t pos_ = 0;
    int64_t end_us_ = 0;
    std::array<int16_t, L> mic_{}, ref_{};
};

// ------------------------------------------------------------------ cross-correlation
// Normalized cross-correlation of mic against ref over lags [min_lag, max_lag] samples.
// Positive lag: mic[n + lag] matches ref[n] (the microphone is late with respect to the
// reference the AEC receives). Window `window` samples, starting at n0 = max(0, -min_lag).
//
// Revision 2 (offline-validated, see docs/esp32s3-voice-bargein-diag.md):
//  * the reference energy is checked first on the raw window; below `ref_min_db10` the lag
//    loop is skipped (kLowSignal | kSkipped), which is the common case outside playback;
//  * optional first-order pre-emphasis y[n] = x[n] - a x[n-1] (a = preemphasis_q15 / 32768)
//    of both signals into a caller-provided work buffer, which flattens the speech spectrum
//    and narrows the correlation main lobe; energies and thresholds stay on the raw signals;
//  * `guard`: samples around the peak excluded from the second-peak search (was 8, which lies
//    inside the main lobe of speech);
//  * kEdge only when there is a correlation peak at all (no spurious edge at zero correlation).
struct DelayEstimate {
    enum Flags : uint32_t {
        kValid = 1,
        kLowSignal = 2,
        kAmbiguous = 4,
        kEdge = 8,
        kBadArgs = 16,
        kSkipped = 32,  // gated on the raw reference energy: no correlation computed
    };
    int lag = 0;       // samples
    float peak = 0;    // |normalized correlation| at the best lag, 0..1
    float second = 0;  // best |correlation| at least `guard` samples away from `lag`
    int second_lag = 0;
    int ref_db10 = kSilenceDb10, mic_db10 = kSilenceDb10;  // raw signals
    uint32_t flags = 0;
};
struct DelayConfig {
    int min_lag = -32, max_lag = 160;
    size_t window = 1024;
    int ref_min_db10 = -450, mic_min_db10 = -650;  // insufficient signal below these
    float min_peak = 0.3f;
    float ambiguity_ratio = 0.8f;  // second/peak above this -> ambiguous
    int guard = 8;                 // samples around the peak excluded from `second`
    int preemphasis_q15 = 0;       // 0 = off; 31130 = 0.95
};
inline size_t DelaySamplesNeeded(const DelayConfig& c) {
    return c.window + size_t(std::max(0, -c.min_lag)) + size_t(std::max(0, c.max_lag));
}
// y[n] = x[n] - a x[n-1] (y[0] = x[0]), saturated. `out` may not alias `in`.
inline void PreEmphasis(const int16_t* in, int16_t* out, size_t n, int a_q15) {
    for (size_t i = 0; i < n; ++i) {
        const int32_t prev = i ? in[i - 1] : 0;
        const int32_t y = int32_t(in[i]) - ((a_q15 * prev + 16384) >> 15);
        out[i] = int16_t(std::clamp<int32_t>(y, -32768, 32767));
    }
}
// `scratch` holds one float per lag; `work` holds 2 * length int16 when pre-emphasis is on
// (caller-provided: the reporter's stack is small).
inline DelayEstimate EstimateDelay(const int16_t* ref, const int16_t* mic, size_t length,
                                   const DelayConfig& c, float* scratch, size_t scratch_len,
                                   int16_t* work = nullptr, size_t work_len = 0) {
    DelayEstimate e;
    if (c.min_lag > c.max_lag || DelaySamplesNeeded(c) > length || c.window == 0 ||
        scratch == nullptr || size_t(c.max_lag - c.min_lag + 1) > scratch_len || c.guard < 0 ||
        c.preemphasis_q15 < 0 || c.preemphasis_q15 > 32767 ||
        (c.preemphasis_q15 && (work == nullptr || work_len < 2 * length))) {
        e.flags = DelayEstimate::kBadArgs;
        return e;
    }
    const size_t n0 = size_t(std::max(0, -c.min_lag));
    const size_t m0 = size_t(int64_t(n0) + c.min_lag);
    auto energy = [&](const int16_t* x, size_t from) {
        uint64_t s = 0;
        for (size_t n = 0; n < c.window; ++n)
            s += uint64_t(int32_t(x[from + n]) * x[from + n]);
        return s;
    };
    e.ref_db10 = DbFs10(MeanSquare(energy(ref, n0), uint32_t(c.window)));
    if (e.ref_db10 < c.ref_min_db10) {
        e.mic_db10 = DbFs10(MeanSquare(energy(mic, n0), uint32_t(c.window)));
        e.flags = DelayEstimate::kLowSignal | DelayEstimate::kSkipped;
        return e;
    }
    const int16_t* r = ref;
    const int16_t* m = mic;
    if (c.preemphasis_q15) {
        PreEmphasis(ref, work, length, c.preemphasis_q15);
        PreEmphasis(mic, work + length, length, c.preemphasis_q15);
        r = work;
        m = work + length;
    }
    const uint64_t eref = energy(r, n0);
    uint64_t emic = energy(m, m0);  // updated incrementally per lag
    double best = -1;
    int best_lag = c.min_lag;
    float* corr = scratch;  // |r| per lag, to find the second peak afterwards
    for (int k = c.min_lag; k <= c.max_lag; ++k) {
        const size_t mk = size_t(int64_t(n0) + k);
        int64_t dot = 0;
        for (size_t n = 0; n < c.window; ++n)
            dot += int64_t(int32_t(r[n0 + n]) * m[mk + n]);
        const double den = std::sqrt(double(eref) * double(emic));
        const double v = den > 0 ? std::fabs(double(dot)) / den : 0.0;
        corr[k - c.min_lag] = float(v);
        if (v > best) {
            best = v;
            best_lag = k;
        }
        if (k < c.max_lag) {  // slide the mic window by one sample
            const int32_t out = m[mk], in = m[mk + c.window];
            emic = emic - uint64_t(out * out) + uint64_t(in * in);
        }
    }
    e.lag = best_lag;
    e.peak = float(std::max(0.0, best));
    e.mic_db10 =
        DbFs10(MeanSquare(energy(mic, size_t(int64_t(n0) + best_lag)), uint32_t(c.window)));
    for (int k = c.min_lag; k <= c.max_lag; ++k) {
        if (std::abs(k - best_lag) <= c.guard)
            continue;
        if (corr[k - c.min_lag] > e.second) {
            e.second = corr[k - c.min_lag];
            e.second_lag = k;
        }
    }
    if (e.mic_db10 < c.mic_min_db10 || e.peak < c.min_peak)
        e.flags |= DelayEstimate::kLowSignal;
    if (e.peak > 0 && e.second >= c.ambiguity_ratio * e.peak)
        e.flags |= DelayEstimate::kAmbiguous;
    if (e.peak > 0 && (best_lag == c.min_lag || best_lag == c.max_lag))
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

// ------------------------------------------------------------------ local VAD
// Per-window aggregate of the raw AFE VAD transitions (replaces one log line per transition).
class VadAccumulator {
public:
    void OnEvent(int64_t t_us, bool on) {
        if (on && !on_) {
            ++rises_;
            since_us_ = t_us;
        } else if (!on && on_ && since_us_ >= 0) {
            on_us_ += std::max<int64_t>(0, t_us - since_us_);
        }
        on_ = on;
    }
    // Rises and on-time since the previous call, accounting an open "on" interval up to now.
    void Take(int64_t now_us, uint32_t& rises, uint32_t& on_ms) {
        int64_t on = on_us_;
        if (on_ && since_us_ >= 0) {
            on += std::max<int64_t>(0, now_us - since_us_);
            since_us_ = now_us;
        }
        rises = rises_;
        on_ms = uint32_t(on / 1000);
        rises_ = 0;
        on_us_ = 0;
    }
    bool on() const { return on_; }

private:
    bool on_ = false;
    uint32_t rises_ = 0;
    int64_t on_us_ = 0, since_us_ = -1;
};

// VAD state per bin over the `bins` x `bin_us` before `t_end_us` (bin 0 = oldest), from the
// kVad events still in the ring: '1' on at any time in the bin, '0' off for the whole bin,
// '?' unknown (no VAD event at or before the bin start is left in the ring).
struct VadTrace {
    size_t count = 0;
    std::array<char, Bins::kMax + 1> v{};  // NUL-terminated
};
inline VadTrace ExtractVad(const EventRing& ring, int64_t t_end_us, size_t bins, int64_t bin_us) {
    VadTrace out;
    out.count = std::min(bins, Bins::kMax);
    const int64_t t_begin = t_end_us - int64_t(out.count) * bin_us;
    for (size_t b = 0; b < out.count; ++b)
        out.v[b] = '?';
    int state = -1;  // unknown
    int64_t cursor = t_begin;
    auto fill = [&](int64_t from, int64_t to, int s) {  // [from, to)
        if (to <= from || s < 0)
            return;
        const size_t b0 = size_t((from - t_begin) / bin_us);
        const size_t b1 = std::min(out.count - 1, size_t((to - 1 - t_begin) / bin_us));
        for (size_t b = b0; b <= b1; ++b)
            if (s == 1 || out.v[b] != '1')
                out.v[b] = s ? '1' : '0';
    };
    const uint32_t head = ring.Head();
    const uint32_t span = uint32_t(std::min<size_t>(EventRing::kCapacity, head));
    for (uint32_t i = head - span; i != head; ++i) {  // oldest first (claim order ~ time order)
        EventRing::Record r;
        if (ring.Read(i, r) != EventRing::Got::Ok)
            continue;
        const Event e = UnpackEvent(r);
        if (e.kind != kVad)
            continue;
        if (e.t_us < t_begin) {
            state = e.aux16 ? 1 : 0;
            continue;
        }
        if (e.t_us >= t_end_us)
            break;
        fill(std::max(cursor, t_begin), e.t_us, state);
        state = e.aux16 ? 1 : 0;
        if (state == 1)
            fill(e.t_us, e.t_us + 1, 1);
        cursor = e.t_us;
    }
    fill(cursor, t_end_us, state);
    out.v[out.count] = '\0';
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
    std::array<float, kMaxLags> correlation{};        // reporter scratch
    std::array<int16_t, 2 * kSnapshotLength> work{};  // reporter: pre-emphasized copies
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
