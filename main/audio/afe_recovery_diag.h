#pragma once
// P4 (CONFIG_SPUC_AFE_RECOVERY_EPISODE): cumulative episode-recovery counters.
//
// Kept out of AudioIngressDiagnostics on purpose: that struct is copied onto the stack of the
// existing reporter (DualMicI2sAudioCodec::LogDiagnostics, "Tmr Svc", 2048 B), whose stack
// margin is not known to be large. These counters are relaxed 32-bit atomics (lock-free on
// Xtensa), written by afe_ingress / audio_afe and read by the 2K.2 reporter task (priority 0,
// PSRAM stack). No lock, no allocation, no log on the audio path.
#include <atomic>
#include <cstdint>

namespace audio_ingress {

struct RecoveryCounters {
    std::atomic<uint32_t> episodes{0};          // discontinuity episodes opened
    std::atomic<uint32_t> purged{0};            // blocks given up to resume from recent audio
    std::atomic<uint32_t> timeouts{0};          // bounded ingress waits that expired
    std::atomic<uint32_t> recoveries{0};        // episodes closed by admitting a block
    std::atomic<uint32_t> recovery_max_us{0};   // detection -> first admitted block, maximum
    std::atomic<uint32_t> recovery_sum_us{0};   // same, sum (wraps after ~71 min cumulative)
    std::atomic<uint32_t> resets_requested{0};  // last reset epoch requested
    std::atomic<uint32_t> resets_served{0};     // last reset epoch confirmed

    void RecordRecovery(uint32_t us) {
        recoveries.fetch_add(1, std::memory_order_relaxed);
        recovery_sum_us.fetch_add(us, std::memory_order_relaxed);
        uint32_t current = recovery_max_us.load(std::memory_order_relaxed);
        while (us > current &&
               !recovery_max_us.compare_exchange_weak(current, us, std::memory_order_relaxed)) {
        }
    }
};

inline RecoveryCounters g_recovery;

}  // namespace audio_ingress
