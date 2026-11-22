#pragma once
#include <array>
#include <cstdint>

// Single writer, Opus only. Reader requires explicit release/acquire handoff.
namespace opus_affinity {
enum class Operation : uint8_t {
    DecoderSetup,
    DecoderOpen,
    RateOpen,
    RateProcess,
    Encode,
    Decode,
    Count
};
struct Sample {
    int64_t us;
    int32_t affinity;
    uint8_t core;
};
struct Pair {
    int64_t start_us = 0;
    int32_t before = 0, after = 0;
    uint32_t wall_us = 0, source_rate = 0, destination_rate = 0;
    uint8_t core_before = 0, core_after = 0, operation = 0, flags = 0;
};
static_assert(sizeof(Pair) == 32);
class Model {
public:
    static constexpr unsigned kOperations = unsigned(Operation::Count), kQuota = 8;
    static constexpr unsigned kCapacity = 2 * kOperations * kQuota;
    static constexpr unsigned kVoiceBudget = 128;
    static constexpr unsigned kInvalid = kCapacity;
    // Context bit0: voice activity has been observed by this worker (sticky).
    // bit1: processor active now; bit2: audio test active now. Not packet provenance.
    void Context(bool processor, bool testing) {
        if (frozen_)
            return;
        voice_seen_ |= processor;
        context_ = uint8_t(voice_seen_ | (processor ? 2 : 0) | (testing ? 4 : 0));
    }
    bool Eligible(Operation op) {
        if (frozen_)
            return false;
        if ((context_ & 1) && ++voice_attempts_ >= kVoiceBudget) {
            Freeze(2);
            return false;
        }
        return unsigned(op) < kOperations && quotas_[context_ & 1][unsigned(op)] < kQuota;
    }
    unsigned Begin(Operation op, uint32_t src, uint32_t dst, Sample s) {
        // Adapter calls Eligible before obtaining a snapshot.
        if (frozen_ || unsigned(op) >= kOperations || size_ == kCapacity)
            return kInvalid;
        auto index = size_++;
        ++quotas_[context_ & 1][unsigned(op)];
        ++active_;
        auto flags = context_;
        if (last_valid_ && last_affinity_ != s.affinity) {
            flags |= 16;
            Freeze(1);
        }
        records_[index] = {s.us, s.affinity, s.affinity, 0,           src,
                           dst,  s.core,     s.core,     uint8_t(op), flags};
        if (size_ == kCapacity)
            Freeze(2);
        return index;
    }
    void End(unsigned index, Sample s) {
        if (index == kInvalid)
            return;
        auto& e = records_[index];
        e.after = s.affinity;
        e.core_after = s.core;
        e.wall_us = uint32_t(s.us - e.start_us);
        if (e.before != e.after) {
            e.flags |= 8;
            Freeze(1);
        }
        last_affinity_ = s.affinity;
        last_valid_ = true;
        --active_;
    }
    bool Ready() const { return frozen_ && active_ == 0; }
    unsigned Size() const { return size_; }
    unsigned Reason() const { return reason_; }
    const auto& Records() const { return records_; }

private:
    void Freeze(unsigned reason) {
        if (!frozen_) {
            frozen_ = true;
            reason_ = reason;
        }
    }
    std::array<Pair, kCapacity> records_{};
    std::array<std::array<uint8_t, kOperations>, 2> quotas_{};
    unsigned size_ = 0, active_ = 0, voice_attempts_ = 0, reason_ = 0;
    int32_t last_affinity_ = 0;
    uint8_t context_ = 0;
    bool voice_seen_ = false, last_valid_ = false, frozen_ = false;
};
}  // namespace opus_affinity
