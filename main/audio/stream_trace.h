#pragma once
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if CONFIG_SPUC_TX_TRACE
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include "stream_trace_model.h"
namespace stream_trace {
inline Model model;
inline portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
inline void Record(Kind k, uint32_t value = 0, uint32_t aux = 0) {
    auto now = esp_timer_get_time();
    portENTER_CRITICAL(&lock);
    model.Record(k, now, value, aux);
    portEXIT_CRITICAL(&lock);
}
inline void StateChanged(unsigned s) {
    portENTER_CRITICAL(&lock);
    model.SetState(s, esp_timer_get_time());
    portEXIT_CRITICAL(&lock);
}
inline void GenerationChanged(uint32_t g) {
    portENTER_CRITICAL(&lock);
    model.SetGeneration(g, esp_timer_get_time());
    portEXIT_CRITICAL(&lock);
}
inline void Busy(bool b) {
    portENTER_CRITICAL(&lock);
    model.Busy(b);
    portEXIT_CRITICAL(&lock);
}
inline void Dma(bool zero) {
    portENTER_CRITICAL_ISR(&lock);
    model.Dma(zero, esp_timer_get_time());
    portEXIT_CRITICAL_ISR(&lock);
}
inline void Isr(Kind k, uint32_t value) {
    portENTER_CRITICAL_ISR(&lock);
    model.Record(k, esp_timer_get_time(), value, 0);
    portEXIT_CRITICAL_ISR(&lock);
}
void Report();
}  // namespace stream_trace
#endif
