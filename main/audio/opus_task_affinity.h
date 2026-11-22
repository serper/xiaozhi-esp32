#pragma once
// 2K.6f (CONFIG_SPUC_OPUS_PIN_CORE1): create opus_codec with an explicit affinity to core 1.
//
// 2K.6e measured that opus_codec, created without affinity, is pinned by the kernel to whichever
// core it runs on at its first FPU use (esp_ae_rate_cvt_open, _frxt_coproc_exc_hook). Pinned to
// core 0 it competes with afe_ingress (priority 3) and playback breaks up. This helper only
// replaces tskNO_AFFINITY by core 1: name, stack size (and therefore its allocation path),
// priority, entry point and argument are those of the original xTaskCreate() call.
//
// Failure handling is that of the original call (whose result was ignored): no retry, no
// abort, no task; the handle stays null. The caller only adds an error log.
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdint>

namespace opus_task {

inline constexpr char kName[] = "opus_codec";
inline constexpr uint32_t kStackBytes = 2048 * 12;  // same as the unpinned creation
inline constexpr UBaseType_t kPriority = 2;         // same as the unpinned creation
inline constexpr BaseType_t kCore = 1;

inline bool CreatePinned(TaskFunction_t entry, void* arg, TaskHandle_t* handle) {
    const BaseType_t result =
        xTaskCreatePinnedToCore(entry, kName, kStackBytes, arg, kPriority, handle, kCore);
    if (result != pdPASS) {
        *handle = nullptr;
        return false;
    }
    return true;
}

}  // namespace opus_task
