#include "audio/stream_trace.h"
#if CONFIG_SPUC_TX_TRACE
#include <esp_log.h>
namespace stream_trace {
void Report() {
    // Static snapshot keeps the existing timer daemon's stack bounded.
    static std::array<Stat, Count> snapshot;
    portENTER_CRITICAL(&lock);
    snapshot = model.stats;
    model.stats = {};
    auto lost = model.overwritten;
    portEXIT_CRITICAL(&lock);
    ESP_LOGI("StreamTrace", "window_end_us=%lld event_overwrites=%lu", esp_timer_get_time(),
             (unsigned long)lost);
    for (unsigned i = 0; i < Count; ++i) {
        const auto& s = snapshot[i];
        if (s.n)
            ESP_LOGI("StreamTrace", "k=%u n=%lu sum=%llu min=%lu max=%lu", i, (unsigned long)s.n,
                     (unsigned long long)s.sum, (unsigned long)s.minimum, (unsigned long)s.maximum);
    }
    // At most sixteen fixed-size events per report; no printing from audio/ISR.
    for (int i = 0; i < 16; ++i) {
        Event event;
        portENTER_CRITICAL(&lock);
        bool valid = model.Pop(event);
        portEXIT_CRITICAL(&lock);
        if (!valid)
            break;
        ESP_LOGI("StreamTrace", "event_us=%lld gen=%lu state=%u k=%u v=%lu aux=%lu", event.us,
                 (unsigned long)event.generation, event.state, event.kind,
                 (unsigned long)event.value, (unsigned long)event.aux);
    }
}
}  // namespace stream_trace
#endif
