#pragma once
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "scheduling_model.h"
namespace scheduling_trace {
void Start();
void Record(Kind k, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, uint32_t sequence = 0,
            uint32_t input_generation = 0, int64_t eof_us = 0);
void Context(uint32_t sequence, uint32_t input_generation, int64_t eof_us);
void Trigger(unsigned reason);
void SetGeneration(uint32_t generation);
void SetState(unsigned state);
uint64_t Cpu();
void SpanEnd(Kind k, int64_t start, uint64_t cpu);
void PacketQueued(const void* key, uint32_t depth, int64_t arrival);
void PacketDecode(const void* key, uint32_t depth);
void ClearPackets();
class Span {
public:
    explicit Span(Kind k) : kind_(k), start_(esp_timer_get_time()), cpu_(Cpu()) { Record(k, 0); }
    ~Span() { End(); }
    void End() {
        if (!ended_) {
            SpanEnd(kind_, start_, cpu_);
            ended_ = true;
        }
    }

private:
    Kind kind_;
    int64_t start_;
    uint64_t cpu_;
    bool ended_ = false;
};
}  // namespace scheduling_trace
#endif
