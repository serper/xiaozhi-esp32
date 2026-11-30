// Host stand-in for the FreeRTOS types used by esp-ml307's EspUdp/EspTcp (transport lifecycle
// tests). Time is scaled: one target tick (10 ms, CONFIG_FREERTOS_HZ=100) lasts 1 ms here, so
// the 10 s join of the original code takes 1 s of test time. Socket timeouts use the same scale.
#pragma once

#include <cstdint>

using BaseType_t = int;
using UBaseType_t = unsigned;
using TickType_t = uint32_t;

#define pdFALSE 0
#define pdTRUE 1
#define pdPASS 1
#define pdFAIL 0
#define portMAX_DELAY 0xFFFFFFFFu
// 10 ms per tick on the target (CONFIG_FREERTOS_HZ=100).
#define pdMS_TO_TICKS(ms) (static_cast<TickType_t>((ms) / 10))
#define BIT0 0x00000001
#define BIT1 0x00000002

namespace host_rtos {
// Real microseconds per target tick in these tests (scale 1/10).
constexpr int kTickRealUs = 1000;
}  // namespace host_rtos
