#include "audio/latency_trace.h"
#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/task.h>
#include <cstring>

namespace audio_trace {
namespace {
const char* names[] = {"input_cadence",
                       "read",
                       "feed",
                       "afe_mutex",
                       "afe_feed",
                       "afe_fetch_wait",
                       "afe_reset",
                       "afe_control",
                       "opus_encode",
                       "opus_decode",
                       "decoder_mutex",
                       "output_cadence",
                       "output",
                       "tx_write",
                       "encode_q",
                       "decode_q",
                       "playback_q",
                       "drop",
                       "dma_zero_no_write",
                       "dma_zero_busy_candidate",
                       "dma_nonzero",
                       "input_work",
                       "queue_mutex",
                       "source_zero",
                       "source_nonzero"};
Stat window[kStates][Count];
TaskStatus_t tasks[64];
struct Previous {
    TaskHandle_t handle;
    UBaseType_t number;
    uint32_t ticks;
} previous[64];
unsigned previous_count = 0;
int64_t last_snapshot = 0;
void Report(void*) {
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        auto now = esp_timer_get_time();
        portENTER_CRITICAL(&mux);
        auto changes = transitions;
        transitions = 0;
        portEXIT_CRITICAL(&mux);
        for (unsigned s = 0; s < kStates; ++s)
            for (unsigned m = 0; m < Count; ++m) {
                portENTER_CRITICAL(&mux);
                window[s][m] = stats[s][m];
                stats[s][m] = {};
                portEXIT_CRITICAL(&mux);
            }
        ESP_LOGI("AudioLatency", "window_end_us=%lld transitions=%lu state=%u", now,
                 (unsigned long)changes, State());
        for (unsigned s = 0; s < kStates; ++s)
            for (unsigned m = 0; m < Count; ++m) {
                auto v = window[s][m];
                if (v.count)
                    ESP_LOGI("AudioLatency", "s=%u m=%s n=%lu sum=%llu max=%lu gt10=%lu gt40=%lu",
                             s, names[m], (unsigned long)v.count, (unsigned long long)v.sum,
                             (unsigned long)v.maximum, (unsigned long)v.over10ms,
                             (unsigned long)v.over40ms);
            }
        auto snapshot_start = esp_timer_get_time();
        auto count = uxTaskGetSystemState(tasks, 64, nullptr);
        auto sampled = esp_timer_get_time();
        ESP_LOGI("AudioLatency", "snapshot_us=%lld tasks=%u capacity=64 elapsed_us=%lld",
                 sampled - snapshot_start, unsigned(count),
                 last_snapshot ? sampled - last_snapshot : 0);
        for (unsigned i = 0; i < count; ++i) {
            auto& t = tasks[i];
            uint32_t delta = 0;
            bool matched = false;
            for (unsigned j = 0; j < previous_count; ++j)
                if (previous[j].handle == t.xHandle && previous[j].number == t.xTaskNumber) {
                    delta = uint32_t(t.ulRunTimeCounter) - previous[j].ticks;
                    matched = true;
                    break;
                }
            ESP_LOGI(
                "AudioLatency",
                "task=%s id=%u core=%d priority=%u stack_free=%u runtime_delta_us=%lu valid=%d",
                t.pcTaskName, unsigned(t.xTaskNumber), int(t.xCoreID),
                unsigned(t.uxCurrentPriority), unsigned(t.usStackHighWaterMark),
                (unsigned long)delta, matched);
        }
        for (unsigned i = 0; i < count; ++i)
            previous[i] = {tasks[i].xHandle, tasks[i].xTaskNumber,
                           uint32_t(tasks[i].ulRunTimeCounter)};
        previous_count = count;
        last_snapshot = sampled;
        for (auto caps : {MALLOC_CAP_INTERNAL, MALLOC_CAP_DMA, MALLOC_CAP_SPIRAM})
            ESP_LOGI("AudioLatency", "heap caps=%u free=%u min=%u largest=%u", unsigned(caps),
                     unsigned(heap_caps_get_free_size(caps)),
                     unsigned(heap_caps_get_minimum_free_size(caps)),
                     unsigned(heap_caps_get_largest_free_block(caps)));
    }
}
}  // namespace
void Start() {
    // A dedicated low priority task keeps all UART and scheduler snapshots off audio tasks.
    ESP_ERROR_CHECK(xTaskCreate(Report, "audio_latency", 4096, nullptr, 1, nullptr) == pdPASS
                        ? ESP_OK
                        : ESP_ERR_NO_MEM);
}
}  // namespace audio_trace
#endif
