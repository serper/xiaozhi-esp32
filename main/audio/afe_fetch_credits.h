#pragma once
// Readable-result accounting for the ESP-SR AFE output ring (no SDK, no OS dependency).
//
// ESP-SR 2.4.7 (esp_afe_sr_2mic, disassembled) is synchronous: feed() runs AEC/SE in the
// caller and writes the processed block into the ring before it returns (or returns 0 and
// drops the block if the ring is full); fetch_with_delay() reads one fetch chunk from that
// same ring and runs VAD/WakeNet in the caller. There is no internal task and no pipeline
// delay. A fetch without a readable chunk prints "Ringbuffer of AFE is empty" and returns
// ret_value == ESP_FAIL with data_size already set, so data_size never proves success.
//
// A credit therefore means "one fetch chunk is readable now". Credits are added only after
// feed() accepted a block (feed_frames / fetch_frames of them), consumed by every frame
// returned, and fetch is only called while credits exist; otherwise the consumer sleeps on
// an event. With exact accounting a fetch with credits cannot time out, so any fetch
// without a valid frame means the accounting is out of step: the credits that were
// outstanding when that fetch began are invalidated (the ring was empty for the whole wait,
// so none of them was real). Credits added by a feed that completed during the call stay:
// that feed wrote its data after the ring was found empty. No retries, no probes.
//
// All methods must be called under one external short lock; none of them blocks.
#include <algorithm>
#include <cstdint>

namespace audio_ingress {

class FetchCredits {
public:
    static constexpr unsigned kMaxCredits = 64;  // 64 results = 2 s of audio

    enum class Outcome : uint8_t {
        Data,     // ret_value != ESP_FAIL: a frame was returned
        Timeout,  // non-NULL result with ret_value == ESP_FAIL (no readable chunk)
        Error,    // NULL result: invalid AFE or fetch disabled
    };
    enum class Verdict : uint8_t {
        None,         // normal result
        Invalidated,  // exceptional: accounting out of step, outstanding credits dropped
    };
    struct Counters {
        uint32_t feeds = 0;        // feed() calls accepted (credited)
        uint32_t rejects = 0;      // feed() calls rejected (no credit)
        uint32_t attempts = 0;     // fetch calls
        uint32_t results = 0;      // frames returned
        uint32_t timeouts = 0;     // fetches without data
        uint32_t errors = 0;       // NULL results
        uint32_t stale = 0;        // frames returned but discarded (reset/generation)
        uint32_t invalidated = 0;  // credits dropped by timeouts/errors
    };

    explicit FetchCredits(unsigned results_per_feed = 2)
        : per_feed_(std::max(1u, results_per_feed)) {}

    unsigned per_feed() const { return per_feed_; }
    unsigned outstanding() const { return credits_; }
    bool expecting() const { return credits_ > 0; }
    const Counters& counters() const { return counters_; }

    // After feed() returned > 0: its chunks are already readable.
    void OnFeedAccepted() {
        ++counters_.feeds;
        credits_ = std::min(kMaxCredits, credits_ + per_feed_);
    }
    // After feed() returned <= 0: nothing was written, nothing becomes readable.
    void OnFeedRejected() { ++counters_.rejects; }

    // Before a fetch: the number of readable chunks, or 0 when the caller must not fetch.
    // A non-zero return counts as an attempt and must be passed back to OnOutcome().
    unsigned BeginFetchIfExpected() {
        if (credits_ == 0) {
            return 0;
        }
        ++counters_.attempts;
        return credits_;
    }

    Verdict OnOutcome(Outcome outcome, unsigned outstanding_at_call) {
        if (outcome == Outcome::Data) {
            ++counters_.results;
            if (credits_ > 0) {
                --credits_;
            }
            return Verdict::None;
        }
        if (outcome == Outcome::Timeout) {
            ++counters_.timeouts;
        } else {
            ++counters_.errors;
        }
        const unsigned dropped = std::min(outstanding_at_call, credits_);
        credits_ -= dropped;
        counters_.invalidated += dropped;
        return Verdict::Invalidated;
    }

    // A frame was returned but not processed because a reset/generation change invalidated it.
    void OnStale() { ++counters_.stale; }

    // After afe reset_buffer(): nothing written before it can be fetched any more.
    void Reset() { credits_ = 0; }

private:
    unsigned per_feed_;
    unsigned credits_ = 0;
    Counters counters_;
};

// Allows at most one event per period. Used for the engine's own exceptional warnings.
class RateLimit {
public:
    explicit RateLimit(int64_t period_us = 5'000'000) : period_us_(period_us) {}
    bool Allow(int64_t now_us) {
        if (armed_ && now_us - last_us_ < period_us_) {
            return false;
        }
        armed_ = true;
        last_us_ = now_us;
        return true;
    }

private:
    int64_t period_us_;
    int64_t last_us_ = 0;
    bool armed_ = false;
};

}  // namespace audio_ingress
