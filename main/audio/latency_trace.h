#pragma once
#include <algorithm>
#include <cstdint>
namespace audio_trace {
struct Stat {
    uint32_t count = 0, maximum = 0, over10ms = 0, over40ms = 0;
    uint64_t sum = 0;
    void Add(uint32_t us) {
        ++count;
        sum += us;
        maximum = std::max(maximum, us);
        over10ms += us > 10000;
        over40ms += us > 40000;
    }
};
}  // namespace audio_trace
#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
namespace audio_trace {
void Start();
enum Metric {
    InputCadence,
    Read,
    Feed,
    AfeMutex,
    AfeFeed,
    AfeFetch,
    AfeReset,
    AfeControl,
    Encode,
    Decode,
    DecoderMutex,
    OutputCadence,
    Output,
    TxWrite,
    EncodeDepth,
    DecodeDepth,
    PlaybackDepth,
    Drop,
    DmaZeroIdle,
    DmaZeroBusy,
    DmaNonzero,
    InputWork,
    QueueMutex,
    SourceZero,
    SourceNonzero,
    Count
};
inline portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
inline constexpr unsigned kStates = 5;
inline constexpr unsigned StateSlot(unsigned s) {
    return s == 3 ? 0 : s == 5 ? 1 : s == 6 ? 2 : s == 10 ? 3 : 4;
}
inline Stat stats[kStates][Count];
inline unsigned state = 0;
inline uint32_t transitions = 0;
inline bool output_busy = false;
inline unsigned State() {
    portENTER_CRITICAL(&mux);
    auto s = state;
    portEXIT_CRITICAL(&mux);
    return s;
}
inline void State(unsigned s) {
    portENTER_CRITICAL(&mux);
    auto next = std::min(s, 13u);
    transitions += state != next;
    state = next;
    portEXIT_CRITICAL(&mux);
}
inline void Record(Metric m, uint32_t value, unsigned s) {
    portENTER_CRITICAL(&mux);
    stats[StateSlot(s)][m].Add(value);
    portEXIT_CRITICAL(&mux);
}
inline void Record(Metric m, uint32_t value) { Record(m, value, State()); }
inline void Busy(bool busy) {
    portENTER_CRITICAL(&mux);
    output_busy = busy;
    portEXIT_CRITICAL(&mux);
}
inline void Dma(bool zero) {
    portENTER_CRITICAL_ISR(&mux);
    stats[StateSlot(state)][zero ? (output_busy ? DmaZeroBusy : DmaZeroIdle) : DmaNonzero].Add(0);
    portEXIT_CRITICAL_ISR(&mux);
}
class Span {
    Metric metric_;
    unsigned state_;
    int64_t start_;

public:
    explicit Span(Metric m) : metric_(m), state_(State()), start_(esp_timer_get_time()) {}
    ~Span() {
        Record(metric_, std::min<int64_t>(UINT32_MAX, esp_timer_get_time() - start_), state_);
    }
};
}  // namespace audio_trace
#endif
