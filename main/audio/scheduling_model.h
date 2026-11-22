#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

// Pure model. The adapter supplies serialization; no SDK, allocation or formatting here.
namespace scheduling_trace {
enum Kind : uint16_t {
    QueueLock,
    DecoderLock,
    InputLock,
    Encode,
    Decode,
    Feed,
    Fetch,
    Reset,
    Control,
    ControlWait,
    Receive,
    DecodeStart,
    PcmPush,
    PcmPop,
    Output,
    TxWrite,
    MmrPush,
    MmrPop,
    MmrHeld,
    ResetRequest,
    MmrCounters,
    Generation,
    PlaybackWait,
    InputRead,
    MmrLost,
    MmrQueue,
    PcmSource,
    Count
};
struct Event {
    int64_t us = 0, eof_us = 0;
    uint32_t seq = 0, input_generation = 0, playback_generation = 0;
    uint32_t a = 0, b = 0, c = 0;
    uint16_t kind = 0, task = 0, task_epoch = 0;
    uint8_t core = 0, state = 0;
};
struct Stat {
    uint32_t n = 0, max_wall = 0, max_cpu = 0;
    uint64_t wall = 0, cpu = 0;
    void Add(uint32_t w, uint32_t c) {
        ++n;
        wall += w;
        cpu += c;
        if (w > max_wall)
            max_wall = w;
        if (c > max_cpu)
            max_cpu = c;
    }
};
class FlightRecorder {
public:
    static constexpr size_t kCapacity = 384, kPost = 96;
    void Record(Event e) {
        if (frozen_) {
            ++omitted;
            return;
        }
        if (size_ == kCapacity) {
            head_ = (head_ + 1) % kCapacity;
            --size_;
            ++overwritten;
        }
        events_[(head_ + size_++) % kCapacity] = e;
        if (triggered_ && ++post_ >= kPost)
            frozen_ = true;
    }
    void Trigger(int64_t now, unsigned reason) {
        if (triggered_) {
            ++suppressed;
            return;
        }
        triggered_ = true;
        trigger_us = now;
        trigger_reason = reason;
    }
    void Poll(int64_t now) {
        if (triggered_ && now - trigger_us >= 500000)
            frozen_ = true;
    }
    bool Pop(Event& e) {
        if (!frozen_ || !size_)
            return false;
        e = events_[head_];
        head_ = (head_ + 1) % kCapacity;
        --size_;
        return true;
    }
    bool Frozen() const { return frozen_; }
    size_t Size() const { return size_; }
    uint32_t overwritten = 0, suppressed = 0, omitted = 0, trigger_reason = 0;
    int64_t trigger_us = 0;

private:
    std::array<Event, kCapacity> events_{};
    size_t head_ = 0, size_ = 0, post_ = 0;
    bool triggered_ = false, frozen_ = false;
};
// Per-task scheduled-time accounting. Includes ISR time charged to the running task,
// just like kernel runtime stats; not instruction-level CPU profiling.
class Scheduler {
public:
    static constexpr size_t kTasks = 32, kCores = 2;
    struct Task {
        uintptr_t handle = 0;
        uint64_t cpu = 0;
        std::array<uint64_t, kCores> core_cpu{};
        int64_t ready = -1;
        uint32_t ready_max = 0;
        uint32_t runs = 0;
        uint16_t epoch = 0;
        std::array<char, 17> name{};
    };
    __attribute__((always_inline)) int Find(uintptr_t handle) const {
        for (size_t i = 0; i < kTasks; ++i)
            if (tasks[i].handle == handle && handle)
                return int(i);
        return -1;
    }
    __attribute__((always_inline)) int Register(uintptr_t handle, const char* name = nullptr) {
        int i = Find(handle);
        if (i >= 0)
            return i;
        for (size_t n = 0; n < kTasks; ++n)
            if (!tasks[n].handle) {
                tasks[n].handle = handle;
                ++tasks[n].epoch;
                if (name)
                    for (size_t k = 0; k < 16 && name[k]; ++k)
                        tasks[n].name[k] = name[k];
                return int(n);
            }
        ++registry_full;
        return -1;
    }
    __attribute__((always_inline)) void Remove(uintptr_t handle) {
        int i = Find(handle);
        if (i < 0)
            return;
        auto epoch = tasks[i].epoch;
        tasks[i] = {};
        tasks[i].epoch = epoch;
        for (size_t c = 0; c < kCores; ++c)
            if (running_[c] == handle)
                running_[c] = 0;
    }
    __attribute__((always_inline)) void Ready(uintptr_t handle, int64_t now) {
        for (auto running : running_)
            if (running == handle)
                return;
        int i = Find(handle);
        if (i >= 0 && tasks[i].ready < 0)
            tasks[i].ready = now;
    }
    __attribute__((always_inline)) void Switch(uintptr_t handle, unsigned core, bool in,
                                               int64_t now) {
        if (core >= kCores)
            return;
        if (!in) {
            int i = Find(running_[core]);
            if (i >= 0 && now >= since_[core]) {
                tasks[i].cpu += now - since_[core];
                tasks[i].core_cpu[core] += now - since_[core];
            }
            running_[core] = 0;
        } else {
            running_[core] = handle;
            since_[core] = now;
            int i = Find(handle);
            if (i >= 0) {
                auto& t = tasks[i];
                ++t.runs;
                if (t.ready >= 0 && now >= t.ready) {
                    auto delay = uint32_t(now - t.ready);
                    if (delay > t.ready_max)
                        t.ready_max = delay;
                }
                t.ready = -1;
            }
        }
    }
    uint64_t Cpu(uintptr_t handle, int64_t now) const {
        int i = Find(handle);
        if (i < 0)
            return 0;
        auto value = tasks[i].cpu;
        for (size_t c = 0; c < kCores; ++c)
            if (running_[c] == handle && now >= since_[c])
                value += now - since_[c];
        return value;
    }
    uint64_t CoreCpu(uintptr_t handle, unsigned core, int64_t now) const {
        int i = Find(handle);
        if (i < 0 || core >= kCores)
            return 0;
        auto value = tasks[i].core_cpu[core];
        if (running_[core] == handle && now >= since_[core])
            value += now - since_[core];
        return value;
    }
    std::array<Task, kTasks> tasks{};
    uint32_t registry_full = 0;

private:
    std::array<uintptr_t, kCores> running_{};
    std::array<int64_t, kCores> since_{};
};
}  // namespace scheduling_trace
