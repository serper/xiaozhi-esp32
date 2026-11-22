#pragma once
// 2K.6e-opus-obs (CONFIG_SPUC_DIAG_OPUS_PLACEMENT): where does opus_codec run, and when does the
// kernel pin it (first coprocessor use, _frxt_coproc_exc_hook)? Observation only.
//
// Single writer: the opus_codec task, at the boundaries of its own operations (decode, encode,
// output resampler open). It publishes its own affinity (xTaskGetCoreID(nullptr): a plain read
// of TCB.xCoreID) and the core it ran on (xPortGetCoreID()); the D2K2 reporter only reads these
// atomics, so no task handle is ever dereferenced from another task (no created-yet / deleted
// handle hazard). Integer only: nothing here may emit an FPU instruction (checked on the ELF).
//
// Recorded:
//  - affinity: last value seen by opus_codec (kNoData until its first operation, kUnpinned while
//    tskNO_AFFINITY, else 0/1) and the number of changes;
//  - per window: operations per core of execution (sampled at the end of each operation);
//  - per window and per affinity at the end of the operation (unpinned / 0 / 1): operations,
//    operations >= 20 ms and the longest one (wall clock of the whole decode or encode
//    boundary, same span as the D2K2 dec/enc peaks; not CPU time);
//  - the FIRST affinity change, with the operation in which it happened (begin/end of the same
//    operation) or "between" (it changed outside any measured operation), the time and the
//    affinity/core before and after;
//  - the first output resampler open (esp_ae_rate_cvt_open, the only FPU site found statically in
//    opus_codec): affinity and core immediately before and after it, whatever they are.
#include <atomic>
#include <cstdint>

namespace diagopus {

enum Op : uint8_t { kDecode = 0, kEncode = 1, kRateOpen = 2, kOps = 3 };
inline constexpr const char* kOpNames[] = {"decode", "encode", "rate_open", "between"};
inline constexpr uint8_t kBetween = kOps;  // change seen between two operations

inline constexpr int32_t kNoData = -2;
inline constexpr int32_t kUnpinned = -1;
// Same "slow" threshold as the D2K2 dec/enc peaks.
inline constexpr uint32_t kSlowUs = 20000;
// tskNO_AFFINITY is 0x7FFFFFFF in IDF; anything outside {0, 1} is reported as unpinned.
constexpr int32_t Normalize(int32_t affinity) {
    return (affinity == 0 || affinity == 1) ? affinity : kUnpinned;
}

struct Sample {
    int64_t us = 0;
    int32_t affinity = kNoData;  // normalized
    uint8_t core = 0;
};

// One-shot event, written once by the producer, published with release.
struct Transition {
    int64_t us = 0;
    int32_t before = kNoData, after = kNoData;
    uint8_t core_before = 0, core_after = 0, op = 0;
};

class Placement {
public:
    // --- producer (opus_codec only) ---
    Sample Begin(Op op, Sample s) {
        (void)op;
        Observe(kBetween, last_seen_, s);  // changed since the previous operation?
        return s;
    }
    void End(Op op, const Sample& begin, Sample s) {
        Observe(op, begin, s);
        if (op == kRateOpen && !rate_open_published_.load(std::memory_order_relaxed)) {
            rate_open_ = {s.us, begin.affinity, s.affinity, begin.core, s.core, uint8_t(op)};
            rate_open_us_ = begin.us;
            rate_open_published_.store(true, std::memory_order_release);
        }
        if (op == kDecode || op == kEncode) {
            per_core_[op][s.core & 1].fetch_add(1, std::memory_order_relaxed);
            // Per affinity (at the end of the operation): kept so that a slow operation with
            // affinity 1 (or unpinned) stays visible as evidence against the core-0 hypothesis.
            const unsigned a = Bucket(s.affinity);
            const int64_t wall = s.us - begin.us;
            const uint32_t us = wall <= 0                     ? 0
                                : wall >= int64_t(UINT32_MAX) ? UINT32_MAX
                                                              : uint32_t(wall);
            by_aff_[op][a].count.fetch_add(1, std::memory_order_relaxed);
            if (us >= kSlowUs)
                by_aff_[op][a].slow.fetch_add(1, std::memory_order_relaxed);
            uint32_t current = by_aff_[op][a].max_us.load(std::memory_order_relaxed);
            while (us > current && !by_aff_[op][a].max_us.compare_exchange_weak(
                                       current, us, std::memory_order_relaxed)) {
            }
        }
        last_seen_ = s;
    }

    // --- reader (D2K2 reporter) ---
    int32_t Affinity() const { return affinity_.load(std::memory_order_relaxed); }
    uint32_t Changes() const { return changes_.load(std::memory_order_relaxed); }
    // Per-window operations per core of execution; reset on read.
    uint32_t TakeOps(Op op, unsigned core) {
        return per_core_[op][core & 1].exchange(0, std::memory_order_relaxed);
    }
    // Per-window figures per affinity bucket (0 = unpinned, 1 = core 0, 2 = core 1); reset on
    // read. Wall-clock time of the whole operation as seen by opus_codec, not CPU time.
    struct AffinityWindow {
        uint32_t count = 0, slow = 0, max_us = 0;
    };
    AffinityWindow TakeByAffinity(Op op, unsigned bucket) {
        auto& w = by_aff_[op & 1][bucket % 3];
        AffinityWindow out;
        out.max_us = w.max_us.exchange(0, std::memory_order_relaxed);
        out.slow = w.slow.exchange(0, std::memory_order_relaxed);
        out.count = w.count.exchange(0, std::memory_order_relaxed);
        return out;
    }
    static constexpr unsigned Bucket(int32_t affinity) {
        return affinity == 0 ? 1 : affinity == 1 ? 2 : 0;
    }
    bool FirstChange(Transition* out) const {
        if (!first_published_.load(std::memory_order_acquire))
            return false;
        *out = first_;
        return true;
    }
    bool RateOpen(Transition* out, int64_t* begin_us) const {
        if (!rate_open_published_.load(std::memory_order_acquire))
            return false;
        *out = rate_open_;
        *begin_us = rate_open_us_;
        return true;
    }

private:
    // A change is counted once, against the last published value, and attributed to the
    // boundary where it is first seen (begin/end of an operation, or between operations).
    void Observe(uint8_t where, const Sample& from, const Sample& to) {
        const int32_t previous = affinity_.load(std::memory_order_relaxed);
        affinity_.store(to.affinity, std::memory_order_relaxed);
        if (previous == kNoData || previous == to.affinity)
            return;
        changes_.fetch_add(1, std::memory_order_relaxed);
        if (!first_published_.load(std::memory_order_relaxed)) {
            first_ = {to.us, previous, to.affinity, from.core, to.core, where};
            first_published_.store(true, std::memory_order_release);
        }
    }

    Sample last_seen_;  // producer only
    Transition first_, rate_open_;
    int64_t rate_open_us_ = 0;
    std::atomic<bool> first_published_{false}, rate_open_published_{false};
    std::atomic<int32_t> affinity_{kNoData};
    std::atomic<uint32_t> changes_{0};
    std::atomic<uint32_t> per_core_[2][2] = {{0, 0}, {0, 0}};
    struct AffinityCounters {
        std::atomic<uint32_t> count{0}, slow{0}, max_us{0};
    };
    AffinityCounters by_aff_[2][3];
};

#ifdef ESP_PLATFORM
// --- adapter (audio/diag_opus_placement.cc) ---
int64_t NowUs();                         // esp_timer time base (same as D2K2)
Sample Now();                            // opus_codec context
Sample Begin(Op op);                     // opus_codec context
void End(Op op, const Sample& begin);    // opus_codec context
void DecoderLockWait(int64_t start_us);  // opus_codec, after taking decoder_mutex_
void Report(char* line, size_t size);    // D2K2 reporter only
#endif

}  // namespace diagopus
