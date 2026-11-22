#pragma once
#include <algorithm>
#include <cstdint>
namespace audio_ingress {
// Scheduling hints, not a claim that the private vendor output ring is readable.
// External short lock protects feed/fetch/reset; no SDK call runs under it.
class FetchGate {
public:
    void Begin(unsigned feed_frames, unsigned fetch_frames) {
        inflight_ = true;
        credits_ = std::min(4u, credits_ + (feed_frames + fetch_frames - 1) / fetch_frames);
    }
    bool InFlight() const { return inflight_; }
    void End() { inflight_ = false; }
    void Reset() { credits_ = 0; }
    bool Take() {
        if (credits_) {
            --credits_;
            return true;
        }
        return inflight_;
    }

private:
    unsigned credits_ = 0;
    bool inflight_ = false;
};
}  // namespace audio_ingress
