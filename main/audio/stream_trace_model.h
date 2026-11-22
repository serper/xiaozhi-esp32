#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
namespace stream_trace {
enum Kind {
    Receive,
    Decode,
    PcmEnqueue,
    PcmPop,
    Write,
    Generation,
    State,
    RxDrop,
    RxGap,
    RxStall,
    Output,
    DmaZeroIdle,
    DmaZeroBusy,
    DmaNonzero,
    FirstPcm,
    WriteInterval,
    Capture,
    OutputEnable,
    InputGeneration,
    Count
};
struct Event {
    int64_t us = 0;
    uint32_t generation = 0, value = 0, aux = 0;
    uint16_t kind = 0, state = 0;
};
struct Stat {
    uint32_t n = 0, maximum = 0, minimum = UINT32_MAX;
    uint64_t sum = 0;
};
class Model {
public:
    static constexpr unsigned kCapacity = 128;
    void SetState(unsigned s, int64_t now) {
        state_ = s;
        Record(State, now, s, 0);
    }
    void SetGeneration(uint32_t g, int64_t now) {
        generation_ = g;
        first_rx_ = 0;
        output_started_ = false;
        last_write_ = 0;
        samples_.fill(0);
        Record(Generation, now, g, 0);
    }
    void Busy(bool b) { busy_ = b; }
    void Dma(bool zero, int64_t now) {
        Record(zero ? (busy_ ? DmaZeroBusy : DmaZeroIdle) : DmaNonzero, now, 0, 0);
    }
    void Record(Kind k, int64_t now, uint32_t value, uint32_t aux) {
        if (k == Write) {
            if (last_write_)
                Record(WriteInterval, now,
                       uint32_t(std::min<int64_t>(UINT32_MAX, now - last_write_)), 0);
            last_write_ = now;
        }
        auto& s = stats[k];
        ++s.n;
        s.sum += value;
        s.maximum = std::max(s.maximum, value);
        s.minimum = std::min(s.minimum, value);
        if (k == Receive && !first_rx_)
            first_rx_ = now;
        if (k == Output && first_rx_ && !output_started_) {
            output_started_ = true;
            Record(FirstPcm, now, uint32_t(std::min<int64_t>(UINT32_MAX, now - first_rx_)), 0);
        }
        if (k == DmaZeroIdle || k == DmaZeroBusy || k == DmaNonzero)
            return;
        bool exceptional = k == Generation || k == State || k == RxDrop || k == RxGap ||
                           k == RxStall || k == FirstPcm || k == Capture || k == OutputEnable ||
                           k == InputGeneration;
        if (!exceptional) {
            if (samples_[k] >= 16)
                return;
            ++samples_[k];
        }
        if (k == Write && value <= 20000 && samples_[k] > 1)
            return;
        if (count_ == kCapacity) {
            head_ = (head_ + 1) % kCapacity;
            --count_;
            ++overwritten;
        }
        events_[(head_ + count_) % kCapacity] = {now, generation_, value,
                                                 aux, uint16_t(k), uint16_t(state_)};
        ++count_;
    }
    bool Pop(Event& event) {
        if (!count_)
            return false;
        event = events_[head_];
        head_ = (head_ + 1) % kCapacity;
        --count_;
        return true;
    }
    std::array<Stat, Count> stats{};
    uint32_t overwritten = 0;

private:
    std::array<Event, kCapacity> events_{};
    std::array<unsigned, Count> samples_{};
    unsigned head_ = 0, count_ = 0, state_ = 0;
    uint32_t generation_ = 0;
    int64_t first_rx_ = 0, last_write_ = 0;
    bool busy_ = false, output_started_ = false;
};
}  // namespace stream_trace
