#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include "input_metadata.h"
namespace audio_ingress {
// All methods are protected by an external short lock; never held during ESP-SR.
class Queue {
public:
    static constexpr size_t kValues = 480, kCapacity = 12;
    static constexpr int64_t kMaxAgeUs = 120000;
    struct Block {
        std::array<int16_t, kValues> pcm;
        AudioInputMetadata metadata;
        uint32_t generation = 0;
    };
    void Reset(int64_t now) {
        diagnostics.flushed += count_;
        head_ = count_ = 0;
        cutoff_ = now;
        ++generation_;
    }
    bool Push(const int16_t* pcm, size_t values, AudioInputMetadata metadata, int64_t now) {
        if (!pcm || values != kValues || !metadata.valid || metadata.end_us <= cutoff_ ||
            metadata.end_us > now) {
            ++diagnostics.rejected;
            return false;
        }
        if (now - metadata.end_us > kMaxAgeUs) {
            ++diagnostics.expired;
            return false;
        }
        if (count_ == kCapacity) {
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
            last_dropped = blocks_[head_].metadata;
            last_dropped_generation = blocks_[head_].generation;
#endif
            head_ = (head_ + 1) % kCapacity;
            --count_;
            ++diagnostics.dropped;
        }
        auto& b = blocks_[(head_ + count_) % kCapacity];
        std::copy_n(pcm, kValues, b.pcm.data());
        b.metadata = metadata;
        b.generation = generation_;
        ++count_;
        ++diagnostics.accepted;
        diagnostics.high_water = std::max(diagnostics.high_water, uint32_t(count_));
        return true;
    }
    bool Pop(Block& out, int64_t now) {
        while (count_) {
            auto& b = blocks_[head_];
            head_ = (head_ + 1) % kCapacity;
            --count_;
            if (now - b.metadata.end_us > kMaxAgeUs) {
                ++diagnostics.expired;
                continue;
            }
            out = b;
            diagnostics.max_age_us =
                std::max(diagnostics.max_age_us, uint32_t(now - b.metadata.end_us));
            return true;
        }
        return false;
    }
    uint32_t Generation() const { return generation_; }
    bool Current(uint32_t generation) const { return generation == generation_; }
    bool Fresh(const Block& block, int64_t now) const {
        return Current(block.generation) && now - block.metadata.end_us <= kMaxAgeUs;
    }
    AudioIngressDiagnostics Snapshot() const {
        auto d = diagnostics;
        d.depth = count_;
        return d;
    }
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE && CONFIG_SPUC_AFE_RECOVERY_PURGE_MS > 0
    // P4: drop queued blocks older than max_age_us from the head (oldest first). They are
    // counted as `purged`, not `expired`: they were still usable, the ingress gives them up to
    // resume a new PCM span from recent audio after a discontinuity.
    uint32_t Purge(int64_t now, int64_t max_age_us) {
        uint32_t n = 0;
        while (count_ && now - blocks_[head_].metadata.end_us > max_age_us) {
            head_ = (head_ + 1) % kCapacity;
            --count_;
            ++n;
        }
        diagnostics.purged += n;
        return n;
    }
#endif
    AudioIngressDiagnostics diagnostics;
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    AudioInputMetadata last_dropped;
    uint32_t last_dropped_generation = 0;
#endif

private:
    std::array<Block, kCapacity> blocks_;
    size_t head_ = 0, count_ = 0;
    uint32_t generation_ = 1;
    int64_t cutoff_ = 0;
};
}  // namespace audio_ingress
