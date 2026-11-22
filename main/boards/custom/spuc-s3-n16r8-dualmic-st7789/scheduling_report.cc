#include "audio/scheduling_trace.h"
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <algorithm>
#include <new>

namespace scheduling_trace {
namespace {
constinit Scheduler scheduler;
FlightRecorder* recorders = nullptr;
portMUX_TYPE scheduler_lock = portMUX_INITIALIZER_UNLOCKED;
portMUX_TYPE event_lock = portMUX_INITIALIZER_UNLOCKED;
std::array<Stat, Count> stats;
uint32_t playback_generation = 0;
unsigned state = 0;
uint32_t hook_max = 0, hook_calls = 0, record_max = 0;
uint64_t hook_sum = 0;
bool hooks_enabled = false;  // Protected by scheduler_lock, including during early boot.
struct Packet {
    const void* key = nullptr;
    int64_t arrived = 0;
    uint32_t id = 0;
};
std::array<Packet, 24> packets;
uint32_t packet_id = 0, packet_lost = 0;
struct BlockContext {
    uint32_t seq = 0, generation = 0;
    int64_t eof = 0;
    uint16_t epoch = 0;
};
std::array<BlockContext, Scheduler::kTasks> contexts;
// Never acquire a kernel/audio mutex while either profiler lock is held.
void Reporter(void*) {
    static TaskStatus_t tasks[64];
    static std::array<Stat, Count> snapshot;
    int64_t next_inventory = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(200));
        auto now = esp_timer_get_time();
        portENTER_CRITICAL(&event_lock);
        for (unsigned r = 0; r < 2; ++r)
            recorders[r].Poll(now);
        portEXIT_CRITICAL(&event_lock);
        // Frozen records are immutable; drain at most four per 200 ms (UART budget).
        for (unsigned r = 0; r < 2; ++r)
            for (unsigned n = 0; n < 2; ++n) {
                Event e;
                portENTER_CRITICAL(&event_lock);
                bool valid = recorders[r].Pop(e);
                portEXIT_CRITICAL(&event_lock);
                if (!valid)
                    break;
                ESP_LOGI("SchedTrace",
                         "r=%u us=%lld k=%u task=%u epoch=%u core=%u state=%u seq=%lu ig=%lu "
                         "pg=%lu a=%lu "
                         "b=%lu c=%lu eof_us=%lld",
                         r, e.us, e.kind, e.task, e.task_epoch, e.core, e.state,
                         (unsigned long)e.seq, (unsigned long)e.input_generation,
                         (unsigned long)e.playback_generation, (unsigned long)e.a,
                         (unsigned long)e.b, (unsigned long)e.c, e.eof_us);
            }
        if (now < next_inventory)
            continue;
        next_inventory = now + 5000000;
        auto begin = esp_timer_get_time();
        auto count = uxTaskGetSystemState(tasks, 64, nullptr);
        auto inventory_us = esp_timer_get_time() - begin;
        // This infrequent global snapshot also discovers private ESP-SR tasks.
        for (unsigned i = 0; i < count; ++i) {
            auto& t = tasks[i];
            auto sampled = esp_timer_get_time();
            portENTER_CRITICAL(&scheduler_lock);
            int slot = scheduler.Register(uintptr_t(t.xHandle));
            uint64_t cpu = scheduler.Cpu(uintptr_t(t.xHandle), sampled);
            auto core0 = scheduler.CoreCpu(uintptr_t(t.xHandle), 0, sampled);
            auto core1 = scheduler.CoreCpu(uintptr_t(t.xHandle), 1, sampled);
            uint32_t ready = slot >= 0 ? scheduler.tasks[slot].ready_max : 0;
            auto epoch = slot >= 0 ? scheduler.tasks[slot].epoch : 0;
            std::array<char, 17> name{};
            if (slot >= 0)
                name = scheduler.tasks[slot].name;
            portEXIT_CRITICAL(&scheduler_lock);
            ESP_LOGI("SchedTask",
                     "us=%lld slot=%d epoch=%u name=%s number=%u base=%u effective=%u affinity=%d "
                     "sampled_state=%u hwm_bytes=%u scheduled_us=%llu wake_ready_max_us=%lu "
                     "core0_us=%llu core1_us=%llu",
                     sampled, slot, unsigned(epoch), name[0] ? name.data() : "pre-profile",
                     unsigned(t.xTaskNumber), unsigned(t.uxBasePriority),
                     unsigned(t.uxCurrentPriority), int(t.xCoreID), unsigned(t.eCurrentState),
                     unsigned(t.usStackHighWaterMark), (unsigned long long)cpu,
                     (unsigned long)ready, (unsigned long long)core0, (unsigned long long)core1);
        }
        portENTER_CRITICAL(&event_lock);
        snapshot = stats;
        stats = {};
        struct RecorderStatus {
            int64_t trigger;
            uint32_t reason, overwritten, omitted, suppressed;
        };
        RecorderStatus status[2];
        for (unsigned i = 0; i < 2; ++i) {
            auto& r = recorders[i];
            status[i] = {r.trigger_us, r.trigger_reason, r.overwritten, r.omitted, r.suppressed};
        }
        auto lost = packet_lost;
        auto record_maximum = record_max;
        portEXIT_CRITICAL(&event_lock);
        portENTER_CRITICAL(&scheduler_lock);
        auto max_hook = hook_max, calls = hook_calls, full = scheduler.registry_full;
        auto total_hook = hook_sum;
        portEXIT_CRITICAL(&scheduler_lock);
        ESP_LOGI("SchedTrace",
                 "window_us=%lld inventory_us=%lld tasks=%u cap=64 hook_max_us=%lu hook_calls=%lu "
                 "registry_full=%lu packet_lost=%lu hook_sum_us=%llu record_max_us=%lu",
                 now, inventory_us, unsigned(count), (unsigned long)max_hook, (unsigned long)calls,
                 (unsigned long)full, (unsigned long)lost, (unsigned long long)total_hook,
                 (unsigned long)record_maximum);
        for (unsigned i = 0; i < 2; ++i) {
            auto& r = status[i];
            ESP_LOGI("SchedTrigger",
                     "r=%u trigger_us=%lld reason=%lu overwritten_pre=%lu omitted_frozen=%lu "
                     "suppressed=%lu",
                     i, r.trigger, (unsigned long)r.reason, (unsigned long)r.overwritten,
                     (unsigned long)r.omitted, (unsigned long)r.suppressed);
        }
        for (unsigned i = 0; i < Count; ++i)
            if (snapshot[i].n) {
                auto& s = snapshot[i];
                ESP_LOGI(
                    "SchedSpan",
                    "k=%u n=%lu wall_sum=%llu scheduled_sum=%llu wall_max=%lu scheduled_max=%lu", i,
                    (unsigned long)s.n, (unsigned long long)s.wall, (unsigned long long)s.cpu,
                    (unsigned long)s.max_wall, (unsigned long)s.max_cpu);
            }
        ESP_LOGI("SchedHeap", "internal=%u dma=%u psram=%u internal_min=%u",
                 unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 unsigned(heap_caps_get_free_size(MALLOC_CAP_DMA)),
                 unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                 unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)));
    }
}
}  // namespace
void Start() {
    auto memory = heap_caps_malloc(2 * sizeof(FlightRecorder), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_ERROR_CHECK(memory ? ESP_OK : ESP_ERR_NO_MEM);
    recorders = static_cast<FlightRecorder*>(memory);
    for (unsigned i = 0; i < 2; ++i)
        new (&recorders[i]) FlightRecorder();
    portENTER_CRITICAL(&scheduler_lock);
    hooks_enabled = true;
    portEXIT_CRITICAL(&scheduler_lock);
    ESP_ERROR_CHECK(xTaskCreate(Reporter, "sched_report", 4096, nullptr, 1, nullptr) == pdPASS
                        ? ESP_OK
                        : ESP_ERR_NO_MEM);
}
uint64_t Cpu() {
    auto handle = uintptr_t(xTaskGetCurrentTaskHandle());
    portENTER_CRITICAL(&scheduler_lock);
    scheduler.Register(handle);
    auto result = scheduler.Cpu(handle, esp_timer_get_time());
    portEXIT_CRITICAL(&scheduler_lock);
    return result;
}
void Record(Kind k, uint32_t a, uint32_t b, uint32_t c, uint32_t seq, uint32_t ig, int64_t eof) {
    auto started = esp_timer_get_time();
    auto handle = uintptr_t(xTaskGetCurrentTaskHandle());
    auto core = xPortGetCoreID();
    auto now = esp_timer_get_time();
    portENTER_CRITICAL(&scheduler_lock);
    int task = scheduler.Register(handle);
    auto epoch = task >= 0 ? scheduler.tasks[task].epoch : 0;
    portEXIT_CRITICAL(&scheduler_lock);
    portENTER_CRITICAL(&event_lock);
    if (task >= 0 && !ig && contexts[task].epoch == epoch) {
        const auto& ctx = contexts[task];
        seq = ctx.seq;
        ig = ctx.generation;
        eof = ctx.eof;
    }
    Event event{now,
                eof,
                seq,
                ig,
                playback_generation,
                a,
                b,
                c,
                uint16_t(k),
                uint16_t(task < 0 ? 65535 : task),
                uint16_t(epoch),
                uint8_t(core),
                uint8_t(state)};
    if (recorders)
        for (unsigned i = 0; i < 2; ++i)
            recorders[i].Record(event);
    record_max = std::max(record_max, uint32_t(esp_timer_get_time() - started));
    portEXIT_CRITICAL(&event_lock);
}
void Context(uint32_t seq, uint32_t ig, int64_t eof) {
    auto handle = uintptr_t(xTaskGetCurrentTaskHandle());
    portENTER_CRITICAL(&scheduler_lock);
    int task = scheduler.Register(handle);
    auto epoch = task >= 0 ? scheduler.tasks[task].epoch : 0;
    portEXIT_CRITICAL(&scheduler_lock);
    if (task >= 0) {
        portENTER_CRITICAL(&event_lock);
        contexts[task] = {seq, ig, eof, uint16_t(epoch)};
        portEXIT_CRITICAL(&event_lock);
    }
}
void SpanEnd(Kind k, int64_t start, uint64_t cpu) {
    auto wall = uint32_t(esp_timer_get_time() - start);
    auto used = uint32_t(Cpu() - cpu);
    portENTER_CRITICAL(&event_lock);
    stats[k].Add(wall, used);
    portEXIT_CRITICAL(&event_lock);
    Record(k, wall, used, 1);
    if (k == Decode && wall > 60000)
        Trigger(2);
}
void Trigger(unsigned reason) {
    portENTER_CRITICAL(&event_lock);
    if (recorders)
        recorders[reason == 1 ? 0 : 1].Trigger(esp_timer_get_time(), reason);
    portEXIT_CRITICAL(&event_lock);
}
void SetGeneration(uint32_t generation) {
    portENTER_CRITICAL(&event_lock);
    playback_generation = generation;
    portEXIT_CRITICAL(&event_lock);
    Record(Generation, generation);
}
void SetState(unsigned s) {
    portENTER_CRITICAL(&event_lock);
    state = s;
    portEXIT_CRITICAL(&event_lock);
}
void ClearPackets() {
    portENTER_CRITICAL(&event_lock);
    packets = {};
    portEXIT_CRITICAL(&event_lock);
}
void PacketQueued(const void* key, uint32_t depth, int64_t arrival) {
    portENTER_CRITICAL(&event_lock);
    uint32_t id = ++packet_id;
    bool found = false;
    for (auto& p : packets)
        if (!p.key) {
            p = {key, arrival, id};
            found = true;
            break;
        }
    if (!found)
        ++packet_lost;
    portEXIT_CRITICAL(&event_lock);
    Record(Receive, id, depth);
}
void PacketDecode(const void* key, uint32_t depth) {
    uint32_t id = 0, age = 0;
    portENTER_CRITICAL(&event_lock);
    for (auto& p : packets)
        if (p.key == key) {
            id = p.id;
            age = uint32_t(esp_timer_get_time() - p.arrived);
            p = {};
            break;
        }
    if (!id)
        ++packet_lost;
    stats[DecodeStart].Add(age, 0);
    portEXIT_CRITICAL(&event_lock);
    Record(DecodeStart, id, age, depth);
    if (id && age > 60000)
        Trigger(3);
}
}  // namespace scheduling_trace

extern "C" void IRAM_ATTR spuc_sched_switch(void* task, unsigned core, int in) {
    using namespace scheduling_trace;
    portENTER_CRITICAL_ISR(&scheduler_lock);
    if (hooks_enabled) {
        auto start = esp_timer_get_time();
        scheduler.Switch(uintptr_t(task), core, in != 0, start);
        ++hook_calls;
        auto elapsed = uint32_t(esp_timer_get_time() - start);
        hook_max = std::max(hook_max, elapsed);
        hook_sum += elapsed;
    }
    portEXIT_CRITICAL_ISR(&scheduler_lock);
}
extern "C" void IRAM_ATTR spuc_sched_ready(void* task) {
    using namespace scheduling_trace;
    portENTER_CRITICAL_ISR(&scheduler_lock);
    if (hooks_enabled) {
        auto begin = esp_timer_get_time();
        scheduler.Ready(uintptr_t(task), begin);
        auto elapsed = uint32_t(esp_timer_get_time() - begin);
        hook_max = std::max(hook_max, elapsed);
        hook_sum += elapsed;
        ++hook_calls;
    }
    portEXIT_CRITICAL_ISR(&scheduler_lock);
}
extern "C" void IRAM_ATTR spuc_sched_deleted(void* task) {
    using namespace scheduling_trace;
    portENTER_CRITICAL_ISR(&scheduler_lock);
    if (hooks_enabled)
        scheduler.Remove(uintptr_t(task));
    portEXIT_CRITICAL_ISR(&scheduler_lock);
}
extern "C" void IRAM_ATTR spuc_sched_created(void* task, const char* name) {
    using namespace scheduling_trace;
    portENTER_CRITICAL_ISR(&scheduler_lock);
    if (hooks_enabled) {
        scheduler.Remove(uintptr_t(task));
        scheduler.Register(uintptr_t(task), name);
    }
    portEXIT_CRITICAL_ISR(&scheduler_lock);
}
#endif
