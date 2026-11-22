// 2K.6d-diag adapter: task-context probes (AFE reset, audio_afe code regions, ingress waits,
// MMR drops, LVGL, device state), per-window aggregates, the exactly-once dump of each frozen
// capture and, only with CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS (stage 2), the 2K.6 kernel hook set. See
// audio/diag_2k6.h and docs/esp32s3-n16r8-dual-mic-phase2k6c-assert.md.
//
// Cost model:
//  - probes: one flag load; while recording, one esp_timer read and a 12-byte store under the
//    recorder spinlock (no allocation, no log);
//  - stage 2 hooks: the same plus a 13-entry handle compare and a filter; no FreeRTOS call;
//  - the capture (CONFIG_SPUC_DIAG_2K6_RING_EVENTS x 12 B) is static internal RAM;
//  - AfeRequest/OnDeviceState run in task context (eTaskGetState there, never in a hook);
//  - the dumper runs at priority 0 with a PSRAM stack, only for a FROZEN capture, only after
//    the device has been Idle for kQuietUs, at most 4 lines per 100 ms, and each capture is
//    printed exactly once (budget CONFIG_SPUC_DIAG_2K6_MAX_DUMPS, then EXHAUSTED for good).
#include "sdkconfig.h"
#if CONFIG_SPUC_DIAG_2K6

#include <esp_attr.h>
#include <esp_cpu.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <iterator>

#include "audio/diag_2k2.h"
#include "audio/diag_2k6.h"
#if CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS
#define SPUC_K6_DECLARATIONS_ONLY
#include "audio/diag_2k6_kernel_hooks.h"
// The kernel's current-task table (tasks.c, global): read directly so that the hooks only
// call IRAM code (xTaskGetCurrentTaskHandle lives in flash with FREERTOS_IN_IRAM off).
extern "C" void* volatile pxCurrentTCBs[];
#endif

namespace diag2k6 {
namespace {

constexpr char kTag[] = "D2K6";
constexpr size_t kPostEvents = 192;
constexpr uint32_t kPostUs = 120'000;    // post-roll: 120 ms or 192 events after served
constexpr int64_t kQuietUs = 2'000'000;  // dump only after 2 s of Idle
constexpr int kLinesPer100Ms = 4;        // <= 40 lines/s on the UART
#if CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS
constexpr int kKernelHooks = 1;
#else
constexpr int kKernelHooks = 0;
#endif
#if CONFIG_SPUC_DIAG_2K6_DROP_TRIGGER
constexpr int kDropTrigger = 1;
#else
constexpr int kDropTrigger = 0;
#endif

// portMUX spinlock; the _SAFE variants are valid in task, ISR and kernel-critical context.
struct MuxLock {
    portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    DIAG2K6_HOT void Enter() { portENTER_CRITICAL_SAFE(&mux); }
    DIAG2K6_HOT void Exit() { portEXIT_CRITICAL_SAFE(&mux); }
};
using CaptureT = Capture<CONFIG_SPUC_DIAG_2K6_RING_EVENTS, kPostEvents, kPostUs>;
using RecorderT = Recorder<CaptureT, MuxLock>;

DRAM_ATTR RecorderT rec{CONFIG_SPUC_DIAG_2K6_MAX_DUMPS};  // internal RAM (see header)
DRAM_ATTR void* volatile tracked[kTracked] = {};
DRAM_ATTR volatile int afe_core = -1;  // core audio_afe was last switched in on (stage 2)
DRAM_ATTR volatile uint8_t core_occupant[2] = {kNoTask, kNoTask};  // last switch-in per core
DRAM_ATTR volatile uint8_t core_occupant_prio[2] = {0, 0};

portMUX_TYPE ctx_lock = portMUX_INITIALIZER_UNLOCKED;  // task context only
SessionContext ctx;
PendingReset pending;
Anchor capture_anchor;  // anchor of the capture being recorded/dumped (ctx_lock)
uint32_t capture_latency = 0;
uint8_t capture_reason = 0;  // TriggerReason
Anchor last_close;           // last served close reset, for a drop that follows it (ctx_lock)
uint32_t last_close_latency = 0;
bool exhausted_logged = false;

// Aggregates (relaxed atomics in internal RAM), reset by Report().
struct Aggregates {
    std::atomic<uint32_t> afe_ready_max{0};  // Ready -> switched in, µs (stage 2)
    std::atomic<uint32_t> afe_ready_since{
        0};  // µs low 32 bits | 1, 0 = not ready (32-bit: IRAM-safe)
    std::atomic<uint32_t> afe_runs[2] = {0, 0};  // switch-ins per core (stage 2)
    std::atomic<uint32_t> lvgl_prio_max{0};      // highest effective priority at switch-in
    std::atomic<uint32_t> inherits{0}, disinherits{0}, take_failed{0};
    std::atomic<uint32_t> hook_calls{0}, hook_max_cycles{0}, stored{0};
    std::atomic<uint32_t> afe_loop_gap_max{0}, afe_loop_gap_at_ms{0};
    std::atomic<uint32_t> flush_wait_sum{0}, flush_wait_max{0}, flush_waits{0};
};
DRAM_ATTR Aggregates agg;
// Per-boot counters by Origin (task context only, under ctx_lock).
uint32_t requests_by_origin[5] = {}, late_by_origin[5] = {};
uint32_t anchor_mismatch = 0, triggers = 0, drop_triggers = 0, drops_in_close = 0;
int64_t afe_loop_last = 0;       // audio_afe only
int64_t flush_wait_start = 0;    // LVGL task only
int64_t ingress_wait_start = 0;  // afe_ingress only

TaskHandle_t dumper = nullptr;

IRAM_ATTR inline uint8_t IdOf(void* tcb) {
    for (uint8_t i = 0; i < kTracked; ++i)
        if (tracked[i] == tcb && tcb != nullptr)
            return i;
    return kOther;
}

IRAM_ATTR inline void Put(uint8_t kind, uint8_t id, uint8_t core, uint8_t aux, uint32_t obj) {
    Event e;
    e.t_us = uint32_t(esp_timer_get_time());
    e.obj = obj;
    e.kind = kind;
    e.id = id;
    e.core = core;
    e.aux = aux;
    rec.Put(e);
    agg.stored.fetch_add(1, std::memory_order_relaxed);
}

#if CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS
IRAM_ATTR inline void HookCost(uint32_t start_cycles) {
    const uint32_t cycles = esp_cpu_get_cycle_count() - start_cycles;
    agg.hook_calls.fetch_add(1, std::memory_order_relaxed);
    uint32_t current = agg.hook_max_cycles.load(std::memory_order_relaxed);
    while (cycles > current &&
           !agg.hook_max_cycles.compare_exchange_weak(current, cycles, std::memory_order_relaxed,
                                                      std::memory_order_relaxed)) {
    }
}
#endif

uint8_t AfeStateOf(TaskHandle_t task) {
    if (task == nullptr)
        return kAfeUnknown;
    switch (eTaskGetState(task)) {
        case eRunning:
            return kAfeRunning;
        case eReady:
            return kAfeReady;
        case eBlocked:
            return kAfeBlocked;
        case eSuspended:
            return kAfeSuspended;
        case eDeleted:
            return kAfeDeleted;
        default:
            return kAfeUnknown;
    }
}

void PrintTasks() {
    static TaskStatus_t* statuses = nullptr;
    constexpr UBaseType_t kMax = 48;
    if (statuses == nullptr)
        statuses = static_cast<TaskStatus_t*>(
            heap_caps_malloc(sizeof(TaskStatus_t) * kMax, MALLOC_CAP_SPIRAM));
    if (statuses == nullptr)
        return;
    const UBaseType_t n = uxTaskGetSystemState(statuses, kMax, nullptr);
    for (UBaseType_t i = 0; i < n; ++i) {
        const auto& t = statuses[i];
        ESP_LOGI(kTag, "task h=%08lx id=%u name=%s base=%u eff=%u core=%d hwm=%lu",
                 (unsigned long)uintptr_t(t.xHandle), unsigned(IdOf(t.xHandle)), t.pcTaskName,
                 unsigned(t.uxBasePriority), unsigned(t.uxCurrentPriority),
                 int(xTaskGetCoreID(t.xHandle)), (unsigned long)t.usStackHighWaterMark);
        if (i % kLinesPer100Ms == kLinesPer100Ms - 1)
            vTaskDelay(pdMS_TO_TICKS(100));
    }
}

bool Quiet() {
    portENTER_CRITICAL(&ctx_lock);
    const bool idle = ctx.State() == state::kIdle;
    const int64_t since = ctx.LastChangeUs();
    portEXIT_CRITICAL(&ctx_lock);
    return idle && esp_timer_get_time() - since >= kQuietUs;
}

void PrintCapture(const Ring<CaptureT::kCapacity>& ring, uint32_t trigger_us, uint32_t dumps) {
    portENTER_CRITICAL(&ctx_lock);
    const Anchor a = capture_anchor;
    const uint32_t latency = capture_latency;
    const uint8_t reason = capture_reason;
    portEXIT_CRITICAL(&ctx_lock);
    ESP_LOGI(kTag,
             "dump begin n=%u overwritten=%lu now_us=%lu dump=%lu/%u trigger_us=%lu post=%u/%lu "
             "kernel=%d reason=%s anchor t=%lu origin=%s afe_state=%u occ=%u occ_prio=%u "
             "mask=%02x latency=%lu",
             unsigned(ring.Size()), (unsigned long)ring.Overwritten(),
             (unsigned long)uint32_t(esp_timer_get_time()), (unsigned long)(dumps + 1),
             unsigned(CONFIG_SPUC_DIAG_2K6_MAX_DUMPS), (unsigned long)trigger_us,
             unsigned(kPostEvents), (unsigned long)kPostUs, kKernelHooks,
             reason == kTriggerDrop ? "drop" : "latency", (unsigned long)a.t_us,
             kOriginNames[a.origin], unsigned(a.afe_state), unsigned(a.occupant),
             unsigned(a.occupant_prio), unsigned(a.mask), (unsigned long)latency);
    PrintTasks();
    for (size_t i = 0; i < ring.Size(); ++i) {
        const Event& e = ring.At(i);
        ESP_LOGI(kTag, "ev %u t=%lu k=%u id=%u c=%u a=%u o=%08lx", unsigned(i),
                 (unsigned long)e.t_us, unsigned(e.kind), unsigned(e.id), unsigned(e.core),
                 unsigned(e.aux), (unsigned long)e.obj);
        if (i % kLinesPer100Ms == kLinesPer100Ms - 1)
            vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGI(kTag, "dump end");
}

void DumperTask(void*) {
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(100));
        const auto snap = rec.Snap();
        if (snap.phase == Phase::kExhausted) {
            if (!exhausted_logged) {
                exhausted_logged = true;
                ESP_LOGI(kTag, "budget exhausted: recording off, no further dumps");
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (snap.phase != Phase::kFrozen || !Quiet())
            continue;
        rec.DumpIfFrozen(PrintCapture);  // FROZEN -> DUMPING -> DONE -> ARMED | EXHAUSTED
    }
}

}  // namespace

void Start() {
    static StaticTask_t tcb;  // internal RAM
    constexpr uint32_t kStack = 3072;
    if (dumper != nullptr)
        return;
    auto* stack = static_cast<StackType_t*>(heap_caps_malloc(kStack, MALLOC_CAP_SPIRAM));
    if (stack == nullptr) {
        ESP_LOGE(kTag, "dumper not started: no PSRAM");
        return;
    }
    dumper = xTaskCreateStatic(DumperTask, "D2K6", kStack, nullptr, 0, stack, &tcb);
    ESP_LOGI(kTag,
             "2K.6d ring=%u events (%u B internal) post=%u ev/%lu us trigger=%u ms origin=close "
             "drop_trigger=%d max_dumps=%u quiet=%lld us kernel_hooks=%d",
             unsigned(CaptureT::kCapacity), unsigned(sizeof(RecorderT)), unsigned(kPostEvents),
             (unsigned long)kPostUs, unsigned(CONFIG_SPUC_DIAG_2K6_TRIGGER_MS), kDropTrigger,
             unsigned(CONFIG_SPUC_DIAG_2K6_MAX_DUMPS), (long long)kQuietUs, kKernelHooks);
}

void Poll() {
    bool all = true;
    for (uint8_t i = 0; i < kTracked; ++i) {
        if (tracked[i] == nullptr)
            tracked[i] = xTaskGetHandle(kTrackedNames[i]);
        all = all && tracked[i] != nullptr;
    }
    const bool arm = rec.Snap().phase == Phase::kOff && tracked[kAfe] != nullptr &&
                     tracked[kLvgl] != nullptr && tracked[kMain] != nullptr;
    if (arm) {
        rec.Arm();
        ESP_LOGI(kTag, "armed (all tracked tasks resolved=%d)", int(all));
        PrintTasks();
    }
}

void Report(char* line, size_t size) {
    auto take = [](std::atomic<uint32_t>& a) { return a.exchange(0, std::memory_order_relaxed); };
    const int core = tracked[kAfe] ? int(xTaskGetCoreID(TaskHandle_t(tracked[kAfe]))) : -2;
    auto prio = [](uint8_t id) {
        return tracked[id] ? unsigned(uxTaskPriorityGet(TaskHandle_t(tracked[id]))) : 99u;
    };
    constexpr uint32_t cycles_per_us = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    const uint32_t hook_max_ns =
        cycles_per_us ? take(agg.hook_max_cycles) * 1000 / cycles_per_us : 0;
    const auto snap = rec.Snap();
    snprintf(line, size,
             "sched afe_core=%d afe_rdy_max=%lu afe_runs=%lu/%lu afe_loop_gap=%lu@%lu "
             "lvgl_prio_max=%lu inh=%lu dis=%lu tfail=%lu prio afe=%u ing=%u lvgl=%u main=%u "
             "hooks=%lu stored=%lu hook_max_ns=%lu ring=%s fill=%u dumps=%u/%u kernel=%d",
             core, (unsigned long)take(agg.afe_ready_max), (unsigned long)take(agg.afe_runs[0]),
             (unsigned long)take(agg.afe_runs[1]), (unsigned long)take(agg.afe_loop_gap_max),
             (unsigned long)agg.afe_loop_gap_at_ms.load(std::memory_order_relaxed),
             (unsigned long)take(agg.lvgl_prio_max), (unsigned long)take(agg.inherits),
             (unsigned long)take(agg.disinherits), (unsigned long)take(agg.take_failed), prio(kAfe),
             prio(kIngress), prio(kLvgl), prio(kMain), (unsigned long)take(agg.hook_calls),
             (unsigned long)take(agg.stored), (unsigned long)hook_max_ns,
             kPhaseNames[unsigned(snap.phase)], unsigned(snap.fill), unsigned(snap.dumps),
             unsigned(CONFIG_SPUC_DIAG_2K6_MAX_DUMPS), kKernelHooks);
}

void ReportExtra(char* line, size_t size) {
    auto take = [](std::atomic<uint32_t>& a) { return a.exchange(0, std::memory_order_relaxed); };
    auto hwm = [](uint8_t id) {
        return tracked[id] ? unsigned(uxTaskGetStackHighWaterMark(TaskHandle_t(tracked[id]))) : 0u;
    };
    uint32_t req[5], late[5], mismatch, trig, dtrig, cdrop;
    portENTER_CRITICAL(&ctx_lock);
    std::copy(std::begin(requests_by_origin), std::end(requests_by_origin), req);
    std::copy(std::begin(late_by_origin), std::end(late_by_origin), late);
    mismatch = anchor_mismatch;
    trig = triggers;
    dtrig = drop_triggers;
    cdrop = drops_in_close;
    portEXIT_CRITICAL(&ctx_lock);
    snprintf(line, size,
             "sched2 req(o/c/op/s/a)=%lu/%lu/%lu/%lu/%lu late=%lu/%lu/%lu/%lu/%lu trig=%lu "
             "dtrig=%lu cdrop=%lu amis=%lu fw=%lu/%lu/%lu hwm afe=%u ing=%u lvgl=%u main=%u heap "
             "int=%u/%u/%u "
             "psram=%u/%u dma=%u",
             (unsigned long)req[0], (unsigned long)req[1], (unsigned long)req[2],
             (unsigned long)req[3], (unsigned long)req[4], (unsigned long)late[0],
             (unsigned long)late[1], (unsigned long)late[2], (unsigned long)late[3],
             (unsigned long)late[4], (unsigned long)trig, (unsigned long)dtrig,
             (unsigned long)cdrop, (unsigned long)mismatch, (unsigned long)take(agg.flush_wait_max),
             (unsigned long)take(agg.flush_wait_sum), (unsigned long)take(agg.flush_waits),
             hwm(kAfe), hwm(kIngress), hwm(kLvgl), hwm(kMain),
             unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)),
             unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
             unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
             unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM)),
             unsigned(heap_caps_get_free_size(MALLOC_CAP_DMA)));
}

void OnDeviceState(int from, int to) {
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&ctx_lock);
    ctx.OnTransition(from, to, now);
    portEXIT_CRITICAL(&ctx_lock);
    if (rec.Recording())
        Put(kState, kNoTask, uint8_t(from), uint8_t(to), 0);
}

void AfeRequest() {
    // Task context (ResetInputSession): flash calls are fine here, never in the hooks.
    const int64_t now = esp_timer_get_time();
    const TaskHandle_t afe = TaskHandle_t(tracked[kAfe]);
    const bool from_afe = afe != nullptr && xTaskGetCurrentTaskHandle() == afe;
    Anchor a;
    a.t_us = uint32_t(now);
    a.afe_state = AfeStateOf(afe);
    const int core = afe_core;
    if (core >= 0 && core < 2) {
        // Last switch-in on audio_afe's core, as seen by the stage 2 hook (no TCB dereference
        // here: the occupant could be deleted concurrently). kNoTask without kernel hooks.
        a.occupant = core_occupant[core];
        a.occupant_prio = core_occupant_prio[core];
    }
    portENTER_CRITICAL(&ctx_lock);
    a.origin = ctx.Classify(from_afe, now);
    pending.Request(a);
    ++requests_by_origin[a.origin];
    portEXIT_CRITICAL(&ctx_lock);
    if (rec.Recording())
        Put(kAfeRequest, a.occupant, a.afe_state, a.origin,
            uint32_t(a.occupant_prio) | (uint32_t(from_afe) << 8));
}

void AfeBusy() {
    if (rec.Recording())
        Put(kAfeBusy, kAfe, uint8_t(esp_cpu_get_core_id()), 0, 0);
}

void AfeServed(int64_t latency_us) {
    const uint32_t latency = diag2k2::Clamp(latency_us);
    const uint32_t now = uint32_t(esp_timer_get_time());
    const uint32_t threshold = uint32_t(CONFIG_SPUC_DIAG_2K6_TRIGGER_MS) * 1000;
    portENTER_CRITICAL(&ctx_lock);
    Anchor a = pending.Served();
    // diag2k2 measures from its own oldest request with ms resolution: the anchors must agree
    // (a reset served between reset_pending_=true and AfeRequest() would leave them apart).
    const uint32_t anchor_age = now - a.t_us;
    const bool consistent = a.valid && anchor_age + 2000 >= latency && anchor_age <= latency + 2000;
    if (a.valid && !consistent) {
        ++anchor_mismatch;
        a.valid = false;
    }
    if (latency >= threshold)
        ++late_by_origin[a.valid ? a.origin : uint8_t(kOriginOther)];
    if (a.valid && a.origin == kOriginClose) {
        last_close = a;
        last_close_latency = latency;
    }
    portEXIT_CRITICAL(&ctx_lock);
    if (rec.Recording())
        Put(kAfeServed, kAfe, uint8_t(esp_cpu_get_core_id()), a.origin, latency);
    if (!ShouldTrigger(a, latency, threshold))
        return;
    const bool fired = rec.Trigger(now);
    if (fired) {
        portENTER_CRITICAL(&ctx_lock);
        capture_anchor = a;
        capture_latency = latency;
        capture_reason = kTriggerLatency;
        ++triggers;
        portEXIT_CRITICAL(&ctx_lock);
        Put(kTrigger, kAfe, kTriggerLatency, a.origin, latency);
    }
}

void MmrDrop(uint32_t blocks, uint32_t depth) {
    // audio_input context, only on the (rare) drop path: no cost on a normal push.
    const int64_t now = esp_timer_get_time();
    if (rec.Recording())
        Put(kMmrDrop, kInput, uint8_t(esp_cpu_get_core_id()),
            uint8_t(std::min<uint32_t>(blocks, 255)), depth);
    portENTER_CRITICAL(&ctx_lock);
    const Anchor& pending_now = pending.Current();
    const bool in_close = DropInClose(pending_now, ctx.CloseSinceUs(), now);
    Anchor a;
    uint32_t latency = 0;
    if (in_close) {
        ++drops_in_close;
        if (pending_now.valid && pending_now.origin == kOriginClose) {
            a = pending_now;  // reset still pending: elapsed so far
            latency = uint32_t(now) - a.t_us;
        } else if (last_close.valid && uint32_t(now) - last_close.t_us <= uint32_t(kDropWindowUs)) {
            a = last_close;  // reset already served for this close
            latency = last_close_latency;
        }
    }
    portEXIT_CRITICAL(&ctx_lock);
    if (!kDropTrigger || !in_close || !a.valid)
        return;
    const bool fired = rec.Trigger(uint32_t(now));  // only from ARMED: one per episode
    if (!fired)
        return;
    portENTER_CRITICAL(&ctx_lock);
    capture_anchor = a;
    capture_latency = latency;
    capture_reason = kTriggerDrop;
    ++triggers;
    ++drop_triggers;
    portEXIT_CRITICAL(&ctx_lock);
    Put(kTrigger, kInput, kTriggerDrop, a.origin, latency);
}

void IngressWait(bool enter, uint32_t reason) {
    // afe_ingress context, only while it waits for a pending reset/control.
    const int64_t now = esp_timer_get_time();
    uint32_t wait_us = 0;
    if (enter)
        ingress_wait_start = now;
    else if (ingress_wait_start != 0)
        wait_us = diag2k2::Clamp(now - ingress_wait_start);
    if (rec.Recording())
        Put(enter ? kIngressWaitEnter : kIngressWaitExit, kIngress, uint8_t(esp_cpu_get_core_id()),
            uint8_t(reason), wait_us);
}

void AfeLoop() {
    const int64_t now = esp_timer_get_time();
    const int64_t last = afe_loop_last;
    afe_loop_last = now;
    if (rec.Recording())
        Put(kAfeLoop, kAfe, uint8_t(esp_cpu_get_core_id()), 0, 0);
    if (last == 0)
        return;
    const uint32_t gap = diag2k2::Clamp(now - last);
    uint32_t current = agg.afe_loop_gap_max.load(std::memory_order_relaxed);
    while (gap > current) {
        if (agg.afe_loop_gap_max.compare_exchange_weak(current, gap, std::memory_order_relaxed,
                                                       std::memory_order_relaxed)) {
            agg.afe_loop_gap_at_ms.store(uint32_t(last / 1000), std::memory_order_relaxed);
            break;
        }
    }
}

void AfeMark(Kind kind) {
    if (rec.Recording())
        Put(kind, kAfe, uint8_t(esp_cpu_get_core_id()), 0, 0);
}

void LvEvent(Kind kind) {
    const int64_t now = esp_timer_get_time();
    if (kind == kLvFlushWaitStart) {
        flush_wait_start = now;
    } else if (kind == kLvFlushWaitFinish) {
        const int64_t start = flush_wait_start;
        flush_wait_start = 0;
        if (start != 0) {
            const uint32_t wait = diag2k2::Clamp(now - start);
            agg.flush_wait_sum.fetch_add(wait, std::memory_order_relaxed);
            agg.flush_waits.fetch_add(1, std::memory_order_relaxed);
            uint32_t current = agg.flush_wait_max.load(std::memory_order_relaxed);
            while (wait > current &&
                   !agg.flush_wait_max.compare_exchange_weak(
                       current, wait, std::memory_order_relaxed, std::memory_order_relaxed)) {
            }
        }
    }
    if (rec.Recording())
        Put(kind, kLvgl, uint8_t(esp_cpu_get_core_id()), 0, 0);
}

}  // namespace diag2k6

#if CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS
// ---- kernel hooks (stage 2; called from inside FreeRTOS critical sections) -----------------
using namespace diag2k6;

extern "C" IRAM_ATTR void spuc_k6_switch_in(void* tcb, unsigned core, unsigned priority) {
    if (!rec.Recording())
        return;
    const uint32_t start = esp_cpu_get_cycle_count();
    const uint8_t id = IdOf(tcb);
    core_occupant[core & 1] = id;
    core_occupant_prio[core & 1] = uint8_t(priority);
    if (id == kAfe) {
        afe_core = int(core);
        agg.afe_runs[core & 1].fetch_add(1, std::memory_order_relaxed);
        const uint32_t since = agg.afe_ready_since.exchange(0, std::memory_order_relaxed);
        if (since != 0) {
            const uint32_t delay = uint32_t(esp_timer_get_time()) - since;
            uint32_t current = agg.afe_ready_max.load(std::memory_order_relaxed);
            while (delay > current &&
                   !agg.afe_ready_max.compare_exchange_weak(
                       current, delay, std::memory_order_relaxed, std::memory_order_relaxed)) {
            }
        }
    } else if (id == kLvgl) {
        uint32_t current = agg.lvgl_prio_max.load(std::memory_order_relaxed);
        while (priority > current &&
               !agg.lvgl_prio_max.compare_exchange_weak(
                   current, priority, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    }
    if (KeepSwitch(id, core, afe_core))
        Put(kSwitchIn, id, uint8_t(core), uint8_t(priority), uint32_t(uintptr_t(tcb)));
    HookCost(start);
}

extern "C" IRAM_ATTR void spuc_k6_ready(void* tcb) {
    if (!rec.Recording())
        return;
    const uint8_t id = IdOf(tcb);
    if (!StateTracked(id))
        return;
    const uint32_t start = esp_cpu_get_cycle_count();
    if (id == kAfe) {
        uint32_t expected = 0;
        agg.afe_ready_since.compare_exchange_strong(expected, uint32_t(esp_timer_get_time()) | 1u,
                                                    std::memory_order_relaxed,
                                                    std::memory_order_relaxed);
    }
    Put(kReady, id, uint8_t(esp_cpu_get_core_id()), 0, 0);
    HookCost(start);
}

extern "C" IRAM_ATTR void spuc_k6_block(unsigned kind, void* object, unsigned aux) {
    if (!rec.Recording())
        return;
    const uint8_t id = IdOf(pxCurrentTCBs[esp_cpu_get_core_id()]);
    if (!StateTracked(id))
        return;
    const uint32_t start = esp_cpu_get_cycle_count();
    if (id == kAfe)
        agg.afe_ready_since.store(0, std::memory_order_relaxed);
    Put(uint8_t(kind), id, uint8_t(esp_cpu_get_core_id()), uint8_t(aux),
        uint32_t(uintptr_t(object)));
    HookCost(start);
}

extern "C" IRAM_ATTR void spuc_k6_inherit(void* holder, unsigned priority, unsigned held) {
    if (!rec.Recording())
        return;
    agg.inherits.fetch_add(1, std::memory_order_relaxed);
    const uint8_t id = IdOf(holder);
    if (KeepInherit(id))
        Put(kInherit, id, uint8_t(held), uint8_t(priority), uint32_t(uintptr_t(holder)));
}

extern "C" IRAM_ATTR void spuc_k6_disinherit(void* holder, unsigned priority) {
    if (!rec.Recording())
        return;
    agg.disinherits.fetch_add(1, std::memory_order_relaxed);
    const uint8_t id = IdOf(holder);
    if (KeepInherit(id))
        Put(kDisinherit, id, uint8_t(esp_cpu_get_core_id()), uint8_t(priority),
            uint32_t(uintptr_t(holder)));
}

extern "C" IRAM_ATTR void spuc_k6_take_failed(void* queue, void* holder) {
    if (!rec.Recording() || holder == nullptr)
        return;
    const uint8_t id = IdOf(pxCurrentTCBs[esp_cpu_get_core_id()]);
    if (!StateTracked(id))
        return;
    agg.take_failed.fetch_add(1, std::memory_order_relaxed);
    // core field = holder task id, aux = core of the failing task
    Put(kTakeFailed, id, IdOf(holder), uint8_t(esp_cpu_get_core_id()), uint32_t(uintptr_t(queue)));
}
#endif  // CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS

#endif  // CONFIG_SPUC_DIAG_2K6
