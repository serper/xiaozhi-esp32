// 2K.2-diag reporter: prints and resets the diag2k2 windows every five seconds.
//
// Runs as its own task at priority 0 (the idle priority), so it only uses idle time and
// never delays a task of priority >= 1. Stack and the task-status table live in PSRAM and
// are allocated once at start; nothing is allocated afterwards. A late report (system
// saturated) simply covers a longer window: "win" is the measured window length.
#include "sdkconfig.h"
#if CONFIG_SPUC_DIAG_2K2

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "audio/diag_2k2.h"
#if CONFIG_SPUC_DIAG_2K6
#include "audio/diag_2k6.h"
#endif
#if CONFIG_SPUC_DIAG_OPUS_PLACEMENT
#include "audio/diag_opus_placement.h"
#endif
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
#include "audio/afe_recovery_diag.h"
#endif

namespace diag2k2 {
namespace {

constexpr char kTag[] = "D2K2";
constexpr UBaseType_t kMaxTasks = 64;
constexpr uint32_t kStackBytes = 4096;
constexpr uint32_t kPeriodMs = 5000;

StaticTask_t reporter_tcb;  // internal RAM (required for the TCB)
StackType_t* reporter_stack = nullptr;
TaskStatus_t* statuses = nullptr;
struct Previous {
    TaskHandle_t handle;
    uint32_t runtime;
};
Previous previous[kMaxTasks];
UBaseType_t previous_count = 0;
uint32_t previous_total = 0;
bool started = false;
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
UBaseType_t status_count = 0;
#endif

char line[400];
size_t pos = 0;

// Tasks whose CPU share is reported (per mille of one core over the window).
struct Watch {
    const char* name;
    const char* key;
};
constexpr Watch kWatch[] = {
    {"main", "main"},       {"audio_input", "in"},   {"afe_ingress", "ing"}, {"audio_afe", "afe"},
    {"opus_codec", "opus"}, {"audio_output", "out"}, {"udp_receive", "udp"}, {"taskLVGL", "lvgl"},
    {"Tmr Svc", "tmr"},     {"esp_timer", "tim"},    {"wifi", "wifi"},       {"tiT", "tit"},
    {"mqtt_task", "mqtt"},  {"IDLE0", "idle0"},      {"IDLE1", "idle1"},     {"D2K2", "diag"},
};
constexpr size_t kWatchCount = sizeof(kWatch) / sizeof(kWatch[0]);

void Begin(const char* label) {
    pos = 0;
    line[0] = '\0';
    int n = snprintf(line, sizeof(line), "%s", label);
    pos = n > 0 ? std::min(size_t(n), sizeof(line) - 1) : 0;
}

void Put(const char* format, ...) {
    if (pos >= sizeof(line) - 1)
        return;
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line + pos, sizeof(line) - pos, format, args);
    va_end(args);
    if (n > 0)
        pos = std::min(pos + size_t(n), sizeof(line) - 1);
}

void Flush() { ESP_LOGI(kTag, "%s", line); }

using UL = unsigned long;

// key=max@start_ms/aux,slow/count   (CPU-tracked: key=max@start_ms/rt,slow/switched/count)
void PutPeak(const char* key, Peak& peak, bool cpu) {
    auto s = peak.Take();
    if (s.count == 0) {
        Put(" %s=-", key);
    } else if (cpu) {
        Put(" %s=%lu@%lu/%lu,%lu/%lu/%lu", key, UL(s.value), UL(s.at_ms), UL(s.aux), UL(s.slow),
            UL(s.switched), UL(s.count));
    } else {
        Put(" %s=%lu@%lu/%lu,%lu/%lu", key, UL(s.value), UL(s.at_ms), UL(s.aux), UL(s.slow),
            UL(s.count));
    }
}

// key=weight/hits@first-last
void PutEvents(const char* key, Events& events) {
    auto s = events.Take();
    if (s.hits == 0)
        Put(" %s=0", key);
    else
        Put(" %s=%lu/%lu@%lu-%lu", key, UL(s.count), UL(s.hits), UL(s.first_ms), UL(s.last_ms));
}

void PutTagPeak(const char* key, Peak& peak) {
    auto s = peak.Take();
    if (s.count == 0) {
        Put(" %s=-", key);
        return;
    }
    char tag[5] = {};
    for (int i = 0; i < 4; ++i) {
        char c = char((s.aux >> (8 * i)) & 0xff);
        tag[i] = (c >= 32 && c < 127) ? c : '.';
    }
    Put(" %s=%lu@%lu/%s,%lu/%lu", key, UL(s.value), UL(s.at_ms), tag, UL(s.slow), UL(s.count));
}

void PutCpu() {
    uint32_t total = 0;
    UBaseType_t n = uxTaskGetSystemState(statuses, kMaxTasks, &total);
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
    status_count = n;  // the same snapshot also carries each task's stack high-water mark
#endif
    const uint32_t elapsed = total - previous_total;
    uint32_t watched[kWatchCount] = {};
    uint32_t all = 0;
    for (UBaseType_t i = 0; i < n; ++i) {
        uint32_t before = 0;  // a task created during the window started at 0
        for (UBaseType_t j = 0; j < previous_count; ++j) {
            if (previous[j].handle == statuses[i].xHandle) {
                before = previous[j].runtime;
                break;
            }
        }
        const uint32_t delta = uint32_t(statuses[i].ulRunTimeCounter) - before;
        all += delta;
        for (size_t w = 0; w < kWatchCount; ++w) {
            if (strcmp(statuses[i].pcTaskName, kWatch[w].name) == 0) {
                watched[w] += delta;
                break;
            }
        }
    }
    previous_count = std::min(n, kMaxTasks);
    for (UBaseType_t i = 0; i < previous_count; ++i)
        previous[i] = {statuses[i].xHandle, uint32_t(statuses[i].ulRunTimeCounter)};
    const bool first = previous_total == 0;
    previous_total = total;
    if (first || elapsed == 0 || n == 0) {
        Put(" (baseline tasks=%lu)", UL(n));
        return;
    }
    uint32_t sum_watched = 0;
    for (size_t w = 0; w < kWatchCount; ++w) {
        sum_watched += watched[w];
        Put(" %s=%lu", kWatch[w].key, UL(uint64_t(watched[w]) * 1000 / elapsed));
    }
    Put(" other=%lu tasks=%lu", UL(uint64_t(all - sum_watched) * 1000 / elapsed), UL(n));
}

#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
// P4: cumulative episode-recovery counters (audio/afe_recovery_diag.h) and the stack
// high-water marks (bytes never used) of the tasks on the recovery and reporting paths, taken
// from the task snapshot PutCpu() already made (no extra stack scan).
void PutRecovery() {
    const auto& r = audio_ingress::g_recovery;
    const uint32_t rec = r.recoveries.load(std::memory_order_relaxed);
    Put(" ep=%lu rst=%lu/%lu purged=%lu tmo=%lu rec=%lu rec_max_us=%lu rec_avg_us=%lu",
        UL(r.episodes.load(std::memory_order_relaxed)),
        UL(r.resets_served.load(std::memory_order_relaxed)),
        UL(r.resets_requested.load(std::memory_order_relaxed)),
        UL(r.purged.load(std::memory_order_relaxed)),
        UL(r.timeouts.load(std::memory_order_relaxed)), UL(rec),
        UL(r.recovery_max_us.load(std::memory_order_relaxed)),
        UL(rec ? r.recovery_sum_us.load(std::memory_order_relaxed) / rec : 0));
    constexpr Watch kStacks[] = {{"Tmr Svc", "tmr"},   {"afe_ingress", "ing"},
                                 {"audio_afe", "afe"}, {"audio_input", "in"},
                                 {"main", "main"},     {"D2K2", "diag"}};
    Put(" hwm");
    for (const auto& w : kStacks) {
        long hwm = -1;
        for (UBaseType_t i = 0; i < status_count; ++i) {
            if (strcmp(statuses[i].pcTaskName, w.name) == 0) {
                hwm = long(statuses[i].usStackHighWaterMark);
                break;
            }
        }
        Put(" %s=%ld", w.key, hwm);
    }
}
#endif

void Report(int64_t window_start_us) {
    const int64_t now = NowUs();
    Begin("ing");
    Put(" t=%lu win=%lu", UL(Ms(now)), UL(Ms(now - window_start_us)));
    PutPeak("wait", g.ingress_wait, false);
    PutPeak("feed", g.ingress_feed, true);
    PutPeak("lock", g.ingress_lock, false);
    PutPeak("age", g.ingress_age, false);
    PutPeak("gap", g.ingress_gap, false);
    PutEvents("drop", g.mmr_drop);
    PutPeak("depth", g.mmr_depth, false);
    PutPeak("rlat", g.reset_latency, false);
    PutPeak("clat", g.controls_latency, false);
    PutEvents("rbusy", g.reset_busy);
    PutEvents("cbusy", g.controls_busy);
    PutPeak("inact", g.afe_inactive, false);
    Flush();

    Begin("afe");
    PutPeak("fetch", g.fetch, true);
    PutPeak("ctl", g.controls, true);
    PutPeak("rst", g.reset, true);
    PutPeak("voice", g.voice, true);
    PutPeak("rep", g.report, true);
    Flush();

    Begin("main");
    PutPeak("close", g.close_total, false);
    PutPeak("csched", g.close_schedule, false);
    PutPeak("cchat", g.close_chat, false);
    PutPeak("udpc", g.udp_close, false);
    PutPeak("state", g.state_event, false);
    PutPeak("tick", g.clock_tick, false);
    PutPeak("batch", g.schedule_batch, false);
    PutTagPeak("lvgl", g.lvgl_wait);
    PutEvents("lvto", g.lvgl_timeout);
#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING
    PutEvents("vdef", g.visual_deferred);
    PutEvents("tskip", g.tick_skipped);
    PutPeak("vrec", g.visual_recovery, false);
#endif
#if CONFIG_SPUC_MAIN_LVGL_UI_CONTENT
    PutEvents("vcoal", g.visual_coalesced);
    PutEvents("vstale", g.visual_stale);
    PutPeak("lvrefr", g.lvgl_refresh, false);
#endif
    Flush();

    Begin("opus");
    PutPeak("dec", g.decode, true);
    PutPeak("enc", g.encode, true);
    PutPeak("encw", g.encode_wait, false);
    PutPeak("encg", g.encode_gap, false);
    PutPeak("encd", g.encode_depth, false);
    PutEvents("encdrop", g.encode_drop);
    PutPeak("decd", g.decode_depth, false);
    PutEvents("dfull", g.decode_full);
    PutEvents("dstale", g.decode_stale);
    PutEvents("dnspk", g.decode_not_speaking);
    Flush();
#if CONFIG_SPUC_DIAG_OPUS_PLACEMENT
    diagopus::Report(line, sizeof(line));
    Flush();
#endif

    Begin("net");
    PutPeak("udpg", g.udp_gap, false);
    PutPeak("burst", g.udp_burst, false);
    PutPeak("udpp", g.udp_process, true);
    PutEvents("lost", g.udp_jump);
    PutEvents("old", g.udp_old);
    PutPeak("wri", g.write_interval, false);
    PutPeak("wrd", g.write_duration, false);
    Flush();

    Begin("cpu");
    PutCpu();
    Flush();
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
    Begin("p4");
    PutRecovery();
    Flush();
#endif
#if CONFIG_SPUC_DIAG_2K6
    diag2k6::Poll();
    diag2k6::Report(line, sizeof(line));
    Flush();
    diag2k6::ReportExtra(line, sizeof(line));
    Flush();
#endif
}

// Cost of one scoped measurement on this target, best of several batches (preemption only
// inflates a batch). Printed once at start.
void Calibrate() {
    Peak scratch;
    uint32_t best_plain = UINT32_MAX, best_cpu = UINT32_MAX, best_event = UINT32_MAX;
    Events scratch_events;
    constexpr int kBatch = 200;
    for (int round = 0; round < 5; ++round) {
        int64_t start = NowUs();
        for (int i = 0; i < kBatch; ++i) {
            Op op(scratch, false);
        }
        best_plain = std::min(best_plain, Clamp(NowUs() - start));
        start = NowUs();
        for (int i = 0; i < kBatch; ++i) {
            Op op(scratch, true);
        }
        best_cpu = std::min(best_cpu, Clamp(NowUs() - start));
        start = NowUs();
        for (int i = 0; i < kBatch; ++i)
            scratch_events.Hit(NowUs());
        best_event = std::min(best_event, Clamp(NowUs() - start));
        vTaskDelay(1);
    }
    ESP_LOGI(kTag,
             "calibration ns/op: op=%lu op_cpu=%lu event=%lu (best of 5x%d); report every %lu ms "
             "at priority 0",
             UL(uint64_t(best_plain) * 1000 / kBatch), UL(uint64_t(best_cpu) * 1000 / kBatch),
             UL(uint64_t(best_event) * 1000 / kBatch), kBatch, UL(kPeriodMs));
}

void ReporterTask(void*) {
    Calibrate();
#if CONFIG_SPUC_DIAG_2K6
    diag2k6::Start();
#endif
    int64_t window_start = NowUs();
    // Discard what accumulated before the first full window (boot, calibration).
    Report(window_start);
    window_start = NowUs();
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(kPeriodMs));
        const int64_t now = NowUs();
        Report(window_start);
        window_start = now;
    }
}

}  // namespace

void StartReporter() {
    if (started)
        return;
    reporter_stack = static_cast<StackType_t*>(heap_caps_malloc(kStackBytes, MALLOC_CAP_SPIRAM));
    statuses = static_cast<TaskStatus_t*>(
        heap_caps_malloc(sizeof(TaskStatus_t) * kMaxTasks, MALLOC_CAP_SPIRAM));
    if (reporter_stack == nullptr || statuses == nullptr) {
        ESP_LOGE(kTag, "diag reporter not started: no PSRAM");
        return;
    }
    started = xTaskCreateStatic(ReporterTask, "D2K2", kStackBytes, nullptr, 0, reporter_stack,
                                &reporter_tcb) != nullptr;
    if (!started)
        ESP_LOGE(kTag, "diag reporter not started");
}

}  // namespace diag2k2

#endif  // CONFIG_SPUC_DIAG_2K2
