#pragma once
// P4 (CONFIG_SPUC_AFE_RECOVERY_EPISODE): confirmation of deferred AFE resets by epoch.
//
// The ingress requests a reset when it detects a discontinuity; audio_afe (the task that owns
// the fetch side) performs it in ApplyPendingReset(). A boolean "pending" flag cannot tell the
// requester whether the reset that cleared it happened after its own request, and a wake-up
// (event bit, notification) can be stale, duplicated or lost. Each request therefore gets an
// epoch, and audio_afe publishes the newest epoch that a completed reset covers:
//
//   requester:  epoch = Request();  then  reset_pending_ = true;
//   audio_afe:  if (reset_pending_.exchange(false)) { target = Requested();  reset...;
//                                                     MarkServed(target); }
//
// `target` is read after the exchange, so every request whose epoch is <= target was made
// before the reset started; a request racing with the exchange sets reset_pending_ again and is
// served (again) by the next pass. Served(epoch) is the only confirmation: a wake-up only makes
// the waiter re-check it. Epochs are 32-bit and compared with wrap-around arithmetic, valid while
// fewer than 2^31 requests are outstanding. No OS dependency; lock-free.
#include <atomic>
#include <cstdint>

namespace audio_ingress {

class ResetEpochs {
public:
    // Requester side. Returns the epoch to wait for.
    uint32_t Request() { return requested_.fetch_add(1, std::memory_order_acq_rel) + 1; }
    // audio_afe side, after reset_pending_.exchange(false) returned true.
    uint32_t Requested() const { return requested_.load(std::memory_order_acquire); }
    // audio_afe side, after the reset completed. Never moves backwards.
    void MarkServed(uint32_t target) {
        uint32_t current = served_.load(std::memory_order_relaxed);
        while (Before(current, target) &&
               !served_.compare_exchange_weak(current, target, std::memory_order_release,
                                              std::memory_order_relaxed)) {
        }
    }
    // True once a reset that started after request `epoch` has completed.
    bool Served(uint32_t epoch) const {
        return !Before(served_.load(std::memory_order_acquire), epoch);
    }
    uint32_t ServedEpoch() const { return served_.load(std::memory_order_acquire); }

    // Host tests only: start both counters at an arbitrary value (wrap-around coverage).
    void SeedForTest(uint32_t value) {
        requested_.store(value);
        served_.store(value);
    }

    static bool Before(uint32_t a, uint32_t b) { return int32_t(a - b) < 0; }

private:
    std::atomic<uint32_t> requested_{0}, served_{0};
};

}  // namespace audio_ingress
