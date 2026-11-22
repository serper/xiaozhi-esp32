#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace spuc {

constexpr size_t kBlockFrames = 160;
constexpr size_t kDmaDescriptors = 4;
constexpr int kSampleRate = 16000;
constexpr int64_t kBlockUs = 10000;

inline int16_t Saturate(int32_t value) {
    return static_cast<int16_t>(std::clamp(value, int32_t{INT16_MIN}, int32_t{INT16_MAX}));
}

inline int16_t Pcm32To16(int32_t value) {
    // INMP441's signed, left-aligned word: keep the upper 16 bits (no extra gain).
    return Saturate(value >> 16);
}

inline int16_t ApplyVolume(int16_t value, int volume) {
    return Saturate(static_cast<int32_t>(value) * std::clamp(volume, 0, 100) / 100);
}

// Own the PCM and EOF metadata together. ESP-IDF's read queue can discard DMA
// pointers independently of a parallel timestamp FIFO, so do not pair those.
// External critical section protects the ISR producer and input-task consumer.
class CaptureRing {
public:
    static constexpr size_t kCapacity = kDmaDescriptors;

    bool Push(const int32_t* pcm, int64_t end_us, uint32_t sequence) {
        bool dropped = count_ == kCapacity;
        if (dropped) {
            read_ = (read_ + 1) % kCapacity;
            --count_;
        }
        auto& block = blocks_[(read_ + count_) % kCapacity];
        std::memcpy(block.pcm.data(), pcm, sizeof(block.pcm));
        block.end_us = end_us;
        block.sequence = sequence;
        ++count_;
        return dropped;
    }

    bool Pop(int32_t* pcm, int64_t& end_us, uint32_t& sequence) {
        if (count_ == 0) {
            return false;
        }
        const auto& block = blocks_[read_];
        std::memcpy(pcm, block.pcm.data(), sizeof(block.pcm));
        end_us = block.end_us;
        sequence = block.sequence;
        read_ = (read_ + 1) % kCapacity;
        --count_;
        return true;
    }

    size_t size() const { return count_; }
    void Clear() { read_ = count_ = 0; }

private:
    struct Block {
        std::array<int32_t, kBlockFrames * 2> pcm;
        int64_t end_us;
        uint32_t sequence;
    };
    std::array<Block, kCapacity> blocks_{};
    size_t read_ = 0;
    size_t count_ = 0;
};

// Actual transmitted PCM, indexed by DMA completion time. External lock protects
// Push/Read/Clear between the I2S ISR and capture task. No heap allocation.
class ReferenceHistory {
public:
    static constexpr size_t kBlocks = 16;  // 160 ms, including alignment margin.

    bool Push(const int16_t* stereo, int64_t end_us) {
        bool overwritten = count_ == kBlocks;
        Block& block = blocks_[next_];
        for (size_t i = 0; i < kBlockFrames; ++i) {
            block.pcm[i] = stereo[2 * i];
        }
        block.end_us = end_us;
        next_ = (next_ + 1) % kBlocks;
        count_ = std::min(count_ + 1, kBlocks);
        return overwritten;
    }

    // Zero-fill missing reference; return number of frames without history.
    size_t Read(int64_t capture_start_us, int16_t* reference) const {
        std::fill_n(reference, kBlockFrames, int16_t{0});
        std::array<bool, kBlockFrames> covered{};
        for (size_t i = 0; i < count_; ++i) {
            const Block& block = blocks_[(next_ + kBlocks - count_ + i) % kBlocks];
            int64_t delta = (block.end_us - kBlockUs - capture_start_us) * kSampleRate;
            // Nearest sample; ISR jitter remains a physical validation concern.
            int64_t offset = (delta + (delta >= 0 ? 500000 : -500000)) / 1000000;
            if (offset <= -static_cast<int64_t>(kBlockFrames) ||
                offset >= static_cast<int64_t>(kBlockFrames)) {
                continue;
            }
            size_t src = offset < 0 ? static_cast<size_t>(-offset) : 0;
            size_t dst = offset > 0 ? static_cast<size_t>(offset) : 0;
            size_t length = std::min(kBlockFrames - src, kBlockFrames - dst);
            std::copy_n(block.pcm.data() + src, length, reference + dst);
            std::fill_n(covered.data() + dst, length, true);
        }
        return std::count(covered.begin(), covered.end(), false);
    }

    void Clear() { next_ = count_ = 0; }

private:
    struct Block {
        std::array<int16_t, kBlockFrames> pcm{};
        int64_t end_us = 0;
    };
    std::array<Block, kBlocks> blocks_{};
    size_t next_ = 0;
    size_t count_ = 0;
};

}  // namespace spuc
