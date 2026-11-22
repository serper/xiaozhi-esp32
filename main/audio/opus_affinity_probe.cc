#include "opus_affinity_probe.h"
#if CONFIG_SPUC_OPUS_AFFINITY_PROBE
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <atomic>
namespace opus_affinity {
namespace {
DRAM_ATTR constinit Model model;
DRAM_ATTR constinit std::atomic<uint32_t> ready{0};
static_assert(sizeof(ready) ==
              4);        // Verify load/store codegen; RMW lock-free traits differ on Xtensa.
bool published = false;  // Diagnostics timer only; producer never accesses this flag.
Sample Snapshot() {
    return {esp_timer_get_time(), int32_t(xTaskGetCoreID(nullptr)), uint8_t(xPortGetCoreID())};
}
void Handoff() {
    if (model.Ready())
        ready.store(true, std::memory_order_release);
}
}  // namespace
bool Collecting() { return !ready.load(std::memory_order_relaxed); }
void SetContext(bool processor, bool testing) {
    if (!ready.load(std::memory_order_relaxed))
        model.Context(processor, testing);
}
Scope::Scope(Operation op, uint32_t src, uint32_t dst) {
    if (ready.load(std::memory_order_relaxed))
        return;
    if (model.Eligible(op))
        index_ = model.Begin(op, src, dst, Snapshot());
    Handoff();
}
Scope::~Scope() {
    if (index_ == Model::kInvalid)
        return;
    model.End(index_, Snapshot());
    Handoff();  // Nested scopes must all finish before the immutable handoff.
}
bool ReportPending() { return !published && ready.load(std::memory_order_acquire); }
void ReportIfSafe(bool safe) {
    static unsigned quiet = 0;
    if (published || !ready.load(std::memory_order_acquire))
        return;
    quiet = safe ? quiet + 1 : 0;
    if (quiet < 2)
        return;
    static bool header = false;
    static unsigned cursor = 0;
    if (!header) {
        header = true;
        ESP_LOGI("OpusAffinity", "frozen count=%u reason=%u bytes=%u contexts=pre_voice,voice_seen",
                 model.Size(), model.Reason(), unsigned(sizeof(model)));
    }
    // One immutable publication, bounded UART work per existing timer callback.
    for (unsigned n = 0; n < 4 && cursor < model.Size(); ++n) {
        unsigned i = cursor++;
        const auto& e = model.Records()[i];
        ESP_LOGI("OpusAffinity",
                 "i=%u op=%u flags=%u us=%lld wall_us=%lu before=%ld after=%ld "
                 "core_before=%u core_after=%u src=%lu dst=%lu",
                 i, e.operation, e.flags, e.start_us, (unsigned long)e.wall_us, (long)e.before,
                 (long)e.after, e.core_before, e.core_after, (unsigned long)e.source_rate,
                 (unsigned long)e.destination_rate);
    }
    published = cursor == model.Size();
}
}  // namespace opus_affinity
#endif
