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
#if CONFIG_SPUC_BARGEIN_DIAG
#include <esp_timer.h>

#include <cmath>
#include <new>

#include "audio/bargein_diag.h"
#include "device_state.h"
#endif
#if CONFIG_SPUC_SHADOW_GATE
#include <new>

#include "audio/shadow_gate.h"
#endif
#if CONFIG_SPUC_TURN_DIAG
#include <esp_timer.h>

#include <new>

#include "audio/turn_diag.h"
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

#if CONFIG_SPUC_BARGEIN_DIAG
// Barge-in diagnostics (audio/bargein_diag.h). Everything below runs in this priority-0 task:
// ring reads, history extraction, the cross-correlation and all logging.
namespace bi {
constexpr size_t kSnapBins = 30;  // 3 s before a tts stop / stt, 100 ms bins
constexpr int64_t kBinUs = 100000;
constexpr size_t kMaxEventsPerReport = 48;  // printed; the rest stays in the ring
constexpr size_t kMaxEventsScanned = bargein::EventRing::kCapacity;  // incl. aggregated VAD
// Snapshot policy: requested only while Speaking, armed on a reference block of at least
// -40 dBFS; the estimate is skipped (not queued) when the report itself is late.
constexpr int kArmDb10 = -400;
constexpr uint32_t kLateSkipMs = kPeriodMs / 2;
uint32_t frames_seen = 0, uplink_seen = 0, events_seen = 0, event_cursor = 0;
uint32_t events_lost = 0, events_pending = 0, snap_lost = 0, xcorr_runs = 0;
uint32_t xc_gated = 0, xc_late = 0, xc_requests = 0, xc_cancels = 0;
uint32_t arm_mean_square = 0;
int last_state = -1;  // from kState events, in ring order
bargein::VadAccumulator vad;
// r3: playback onsets
constexpr size_t kMaxOnsetDumpsPerReport = 2;
bargein::OnsetClassifier onset_classifier;
bargein::PendingOnsets pending_onsets;
uint32_t onsets_seen = 0, onsets_dumped = 0, onsets_late = 0;
bargein::DelayConfig delay_config() {
    bargein::DelayConfig c;
    c.min_lag = CONFIG_SPUC_BARGEIN_DIAG_MIN_LAG;
    c.max_lag = CONFIG_SPUC_BARGEIN_DIAG_MAX_LAG;
    c.guard = CONFIG_SPUC_BARGEIN_DIAG_GUARD;
#if CONFIG_SPUC_BARGEIN_DIAG_PREEMPHASIS
    c.preemphasis_q15 = 31130;  // 0.95
#endif
    return c;
}
uint32_t TakeMax(std::atomic<uint32_t>& a) { return a.exchange(0, std::memory_order_relaxed); }

// Mean square of the ring records whose time falls in [from, to).
template <typename RingT, typename Time, typename Value>
long WindowDb10(const RingT& ring, int64_t from, int64_t to, Time t, Value v) {
    auto bins = bargein::ExtractBins(ring, to, 1, to - from, t, v);
    return bins.present[0] ? long(bargein::DbFs10(bins.mean_square[0])) : -9999;
}

void PutBins(const char* ch, int64_t t_event, const bargein::Bins& b) {
    Begin("bi-snap");
    Put(" t=%lld ch=%s lost=%lu v=", (long long)t_event, ch, UL(b.lost));
    for (size_t i = 0; i < b.count; ++i) {
        if (b.present[i])
            Put("%s%d", i ? "," : "", (bargein::DbFs10(b.mean_square[i]) - 5) / 10);
        else
            Put("%sna", i ? "," : "");
    }
    Flush();
}

// One channel at a time (extract, print, discard) to keep the reporter's stack small. Not
// inlined: its frame is only on the stack along the (rare) snapshot path.
__attribute__((noinline)) void Snapshot(bargein::Buffers& b, int64_t t) {
    auto ft = [](const bargein::FrameRing::Record& r) { return bargein::Join(r[0], r[1]); };
    auto ut = [](const bargein::UplinkRing::Record& r) { return bargein::Join(r[0], r[1]); };
    static constexpr struct {
        const char* name;
        size_t word;
    } kFrameChannels[] = {{"m1", 2}, {"m2", 3}, {"rf", 4}};
    for (const auto& ch : kFrameChannels) {
        const size_t w = ch.word;
        const auto bins =
            bargein::ExtractBins(b.frames, t, kSnapBins, kBinUs, ft,
                                 [w](const bargein::FrameRing::Record& r) { return r[w]; });
        snap_lost += bins.lost;
        PutBins(ch.name, t, bins);
    }
    {
        const auto bins =
            bargein::ExtractBins(b.uplink, t, kSnapBins, kBinUs, ut,
                                 [](const bargein::UplinkRing::Record& r) { return r[2]; });
        snap_lost += bins.lost;
        PutBins("up", t, bins);
    }
    // per-bin flags: '.' ok, 'g' capture discontinuity, 'm' reference zero-filled, '-' no frame
    const auto gp = bargein::ExtractBins(
        b.frames, t, kSnapBins, kBinUs, ft, [](const bargein::FrameRing::Record& r) {
            return (r[5] & 0x100u ? 2u : 0u) | (r[5] >> 16 ? 1u : 0u);
        });
    Begin("bi-snap");
    Put(" t=%lld ch=fl v=", (long long)t);
    for (size_t i = 0; i < gp.count; ++i)
        Put("%c", !gp.present[i]          ? '-'
                  : gp.mean_square[i] & 2 ? 'g'
                  : gp.mean_square[i]     ? 'm'
                                          : '.');
    Flush();
    // local VAD per bin ('1' on, '0' off, '?' no VAD event left in the ring before the bin)
    const auto vt = bargein::ExtractVad(b.events, t, kSnapBins, kBinUs);
    Begin("bi-snap");
    Put(" t=%lld ch=vad v=%s", (long long)t, vt.v.data());
    Flush();
}

__attribute__((noinline)) void Events(bargein::Buffers& b) {
    const uint32_t head = b.events.Head();
    size_t printed = 0, scanned = 0;
    while (event_cursor != head && printed < kMaxEventsPerReport && scanned < kMaxEventsScanned) {
        if (head - event_cursor > bargein::EventRing::kCapacity) {
            events_lost += head - event_cursor - uint32_t(bargein::EventRing::kCapacity);
            event_cursor = head - uint32_t(bargein::EventRing::kCapacity);
            continue;
        }
        bargein::EventRing::Record r;
        const auto got = b.events.Read(event_cursor, r);
        if (got == bargein::EventRing::Got::Pending) {
            ++events_pending;  // claimed but not yet published: retry at the next report
            break;
        }
        ++event_cursor;
        ++scanned;
        if (got == bargein::EventRing::Got::Lost) {
            ++events_lost;
            continue;
        }
        const auto e = bargein::UnpackEvent(r);
        if (e.kind == bargein::kVad) {  // aggregated per window; detail only in bi-snap
            vad.OnEvent(e.t_us, e.aux16 != 0);
            continue;
        }
        if (e.kind == bargein::kState) {
            last_state = e.aux16;
            onset_classifier.OnState(e.t_us, e.aux16);
        }
        if (e.kind == bargein::kPlayOnset) {
            ++onsets_seen;
            pending_onsets.Add(onset_classifier.Classify(e));  // bounded; drops are counted
        }
        Begin("bi-ev");
        Put(" t=%lld k=%u a=%u b=%lu", (long long)e.t_us, unsigned(e.kind), unsigned(e.aux16),
            UL(e.aux32));
        Flush();
        ++printed;
        if (e.kind == bargein::kTtsStop || e.kind == bargein::kStt)
            Snapshot(b, e.t_us);
    }
}

void PutMic(const char* key, const bargein::MicStats& s, int c) {
    // rms/dc/ac/acmin: total, mean in tenths of LSB, without DC, quietest 100 ms without DC
    Put(" %s=%d/%ld/%d/%d", key, bargein::DbFs10d(s.ms[c]), long(std::lround(s.mean[c] * 10)),
        bargein::DbFs10d(s.ac[c]), bargein::DbFs10d(s.ac_min[c]));
}

// r3: one channel of an onset window, in dBFS per 100 ms bin ('na' = no record).
void PutOnsetBins(const char* ch, int64_t t, const bargein::Bins& bins) {
    Begin("bi-on");
    Put(" t=%lld ch=%s lost=%lu v=", (long long)t, ch, UL(bins.lost));
    for (size_t i = 0; i < bins.count; ++i) {
        if (bins.present[i])
            Put("%s%d", i ? "," : "", (bargein::DbFs10(bins.mean_square[i]) - 5) / 10);
        else
            Put("%sna", i ? "," : "");
    }
    Flush();
}

// r3: the 0.5 s before and 1.5 s after a playback onset, from the rings (acquisition time for
// m1/m2/rf, fetch time for the AFE output, send time for the uplink). One channel at a time.
__attribute__((noinline)) void DumpOnset(bargein::Buffers& b, const bargein::OnsetInfo& o,
                                         int64_t now) {
    using namespace bargein;
    const int64_t t = o.e.t_us, end = OnsetWindowEnd(t);
    const bool late = now - (t - kOnsetPreUs) > kOnsetRetentionUs;
    onsets_late += late;
    ++onsets_dumped;
    Begin("bi-on");
    Put(" t=%lld cls=%s sil=%ld afe=%u first_afe=%u never=%u sess=%lu turn=%lu turn_dt=%ld st=%d "
        "chg=%lx age=%lu late=%d",
        (long long)t, OnsetClassName(o.cls), o.e.aux32 == kOnsetNeverActive ? -1L : long(o.e.aux32),
        unsigned(o.e.aux16 & 0xFF), unsigned((o.e.aux16 >> 8) & 1), unsigned((o.e.aux16 >> 9) & 1),
        UL(o.session), UL(o.turn), long(o.turn_dt_ms), o.state,
        UL(StatesEntered(b.events, t - kOnsetPreUs, end)), UL((now - t) / 1000), late ? 1 : 0);
    Flush();
    auto ft = [](const FrameRing::Record& r) { return Join(r[0], r[1]); };
    PutOnsetBins("m1ac", t,
                 ExtractBins(b.frames, end, kOnsetBins, kOnsetBinUs, ft,
                             [](const FrameRing::Record& r) { return FrameAc(r, 0); }));
    PutOnsetBins("m2ac", t,
                 ExtractBins(b.frames, end, kOnsetBins, kOnsetBinUs, ft,
                             [](const FrameRing::Record& r) { return FrameAc(r, 1); }));
    PutOnsetBins("rf", t,
                 ExtractBins(b.frames, end, kOnsetBins, kOnsetBinUs, ft,
                             [](const FrameRing::Record& r) { return r[4]; }));
    PutOnsetBins("out", t,
                 ExtractBins(
                     b.fetches, end, kOnsetBins, kOnsetBinUs,
                     [](const FetchRing::Record& r) { return Join(r[0], r[1]); },
                     [](const FetchRing::Record& r) { return r[2]; }));
    PutOnsetBins("up", t,
                 ExtractBins(
                     b.uplink, end, kOnsetBins, kOnsetBinUs,
                     [](const UplinkRing::Record& r) { return Join(r[0], r[1]); },
                     [](const UplinkRing::Record& r) { return r[2]; }));
    {
        const auto vol = ExtractVolume(b.fetches, end, kOnsetBins, kOnsetBinUs);
        Begin("bi-on");
        Put(" t=%lld ch=vol v=", (long long)t);
        for (size_t i = 0; i < vol.count; ++i) {
            if (vol.db[i] == kNoVolume)
                Put("%sna", i ? "," : "");
            else
                Put("%s%d", i ? "," : "", int(vol.db[i]));
        }
        Flush();
    }
    {
        const auto tr = ExtractTrigger(b.fetches, end, kOnsetBins, kOnsetBinUs);
        Begin("bi-on");
        Put(" t=%lld ch=trig chg=%lu v=%s", (long long)t, UL(tr.changes), tr.v.data());
        Flush();
    }
    {
        const auto vt = ExtractVad(b.events, end, kOnsetBins, kOnsetBinUs);
        Begin("bi-on");
        Put(" t=%lld ch=vad v=%s", (long long)t, vt.v.data());
        Flush();
    }
}

// Dumps at most kMaxOnsetDumpsPerReport mature onsets; the rest wait (bounded queue).
__attribute__((noinline)) void DueOnsets(bargein::Buffers& b, int64_t now) {
    bargein::OnsetInfo o;
    for (size_t i = 0; i < kMaxOnsetDumpsPerReport && pending_onsets.PopDue(now, o); ++i)
        DumpOnset(b, o, now);
}

void Report(int64_t window_start_us) {
    auto* b = bargein::g_buffers.load(std::memory_order_acquire);
    if (b == nullptr)
        return;
    const int64_t start = esp_timer_get_time();
    const uint32_t win_ms = uint32_t((start - window_start_us) / 1000);
    const uint32_t late_ms = win_ms > kPeriodMs ? win_ms - kPeriodMs : 0;
    auto& g = bargein::g_counters;
    const uint32_t fh = b->frames.Head(), uh = b->uplink.Head(), eh = b->events.Head();
    Events(*b);  // first: feeds the VAD aggregate and the state used by the snapshot policy
    DueOnsets(*b, start);
    auto ft = [](const bargein::FrameRing::Record& r) { return bargein::Join(r[0], r[1]); };
    auto ut = [](const bargein::UplinkRing::Record& r) { return bargein::Join(r[0], r[1]); };
    const long m1 = WindowDb10(b->frames, window_start_us, start, ft,
                               [](const bargein::FrameRing::Record& r) { return r[2]; });
    const long rf = WindowDb10(b->frames, window_start_us, start, ft,
                               [](const bargein::FrameRing::Record& r) { return r[4]; });
    const long ul = WindowDb10(b->uplink, window_start_us, start, ut,
                               [](const bargein::UplinkRing::Record& r) { return r[2]; });
    const uint32_t bn = g.block_hook_n.exchange(0, std::memory_order_relaxed);
    const uint32_t bs = g.block_hook_sum_us.exchange(0, std::memory_order_relaxed);
    const uint32_t un = g.uplink_hook_n.exchange(0, std::memory_order_relaxed);
    const uint32_t us = g.uplink_hook_sum_us.exchange(0, std::memory_order_relaxed);
    uint32_t vad_rises = 0, vad_on_ms = 0;
    vad.Take(start, vad_rises, vad_on_ms);
    Begin("bi");
    Put(" fr=%lu up=%lu ev=%lu lost=%lu/%lu pend=%lu nr=%lu rx=%lu win=%lu late=%lu",
        UL(fh - frames_seen), UL(uh - uplink_seen), UL(eh - events_seen), UL(events_lost),
        UL(snap_lost), UL(events_pending), UL(g.not_ready.load(std::memory_order_relaxed)),
        UL(g.audio_rx.load(std::memory_order_relaxed)), UL(win_ms), UL(late_ms));
    Put(" db10 m1=%ld rf=%ld up=%ld", m1, rf, ul);
    Put(" vad=%lu/%lu/%d st=%d", UL(vad_rises), UL(vad_on_ms), vad.on() ? 1 : 0, last_state);
    Put(" hook_us blk=%lu/%lu upl=%lu/%lu", UL(TakeMax(g.block_hook_max_us)), UL(bn ? bs / bn : 0),
        UL(TakeMax(g.uplink_hook_max_us)), UL(un ? us / un : 0));
    {
        const uint32_t fn = g.fetch_hook_n.exchange(0, std::memory_order_relaxed);
        const uint32_t fs = g.fetch_hook_sum_us.exchange(0, std::memory_order_relaxed);
        Put(" fch=%lu/%lu", UL(TakeMax(g.fetch_hook_max_us)), UL(fn ? fs / fn : 0));
    }
    // r3 onsets: seen/dumped/late, waiting, dropped per class (afe/session/turn/resume)
    Put(" on=%lu/%lu/%lu q=%u drop=%lu/%lu/%lu/%lu", UL(onsets_seen), UL(onsets_dumped),
        UL(onsets_late), unsigned(pending_onsets.size()), UL(pending_onsets.dropped(0)),
        UL(pending_onsets.dropped(1)), UL(pending_onsets.dropped(2)),
        UL(pending_onsets.dropped(3)));
    Flush();
    frames_seen = fh;
    uplink_seen = uh;
    events_seen = eh;

    const auto mic = bargein::ExtractMicStats(b->frames, window_start_us, start);
    Begin("bi-mic");
    Put(" frames=%lu", UL(mic.frames));
    PutMic("m1", mic, 0);
    PutMic("m2", mic, 1);
    Flush();

    // One delay estimate per report at most, on the snapshot requested earlier. Skipped (not
    // queued) when this report is late; the request is renewed only while Speaking.
    Begin("bi-xc");
    if (b->snapshot.Ready()) {
        if (late_ms > kLateSkipMs) {
            b->snapshot.Release();
            ++xc_late;
            Put(" xc=late");
        } else {
            const int core0 = int(xPortGetCoreID());
            const int64_t x0 = esp_timer_get_time();
            const auto d = bargein::EstimateDelay(
                b->snapshot.ref(), b->snapshot.mic(), bargein::kSnapshotLength, delay_config(),
                b->correlation.data(), b->correlation.size(), b->work.data(), b->work.size());
            const uint32_t took = uint32_t(esp_timer_get_time() - x0);
            const int64_t snap_end = b->snapshot.end_us();
            b->snapshot.Release();
            if (d.flags & bargein::DelayEstimate::kSkipped)
                ++xc_gated;
            else
                ++xcorr_runs;
            Put(" xc t=%lld lag=%d pk=%d 2nd=%d@%d rf=%d mic=%d fl=%lu us=%lu core=%d%d",
                (long long)snap_end, d.lag, int(d.peak * 1000), int(d.second * 1000), d.second_lag,
                d.ref_db10, d.mic_db10, UL(d.flags), UL(took), core0, int(xPortGetCoreID()));
        }
    } else {
        Put(" xc=-");
    }
    if (last_state == kDeviceStateSpeaking) {
        xc_requests += b->snapshot.Request(arm_mean_square) ? 1 : 0;
    } else if (b->snapshot.Cancel()) {
        ++xc_cancels;
    }
    Put(" n=%lu gated=%lu late=%lu req=%lu cancel=%lu rs=%lu", UL(xcorr_runs), UL(xc_gated),
        UL(xc_late), UL(xc_requests), UL(xc_cancels), UL(b->snapshot.restarts()));
    Flush();
    Begin("bi-cost");
    Put(" report_us=%lu", UL(esp_timer_get_time() - start));
    Flush();
}

void Start() {
    if (bargein::g_buffers.load() != nullptr)
        return;
    void* mem = heap_caps_calloc(1, sizeof(bargein::Buffers), MALLOC_CAP_SPIRAM);
    if (mem == nullptr) {
        ESP_LOGE(kTag, "bargein diag disabled: no PSRAM for %u B",
                 unsigned(sizeof(bargein::Buffers)));
        return;
    }
    arm_mean_square = bargein::MeanSquareAtDb10(kArmDb10);
    bargein::g_buffers.store(new (mem) bargein::Buffers(), std::memory_order_release);
    const auto c = delay_config();
    ESP_LOGI(kTag,
             "bargein diag r3: %u B in PSRAM, lags %d..%d, window %u, guard %d, preemphasis "
             "q15=%d, arm %d dB10, late skip %lu ms, onset >= %lu ms silence, window -%lu/+%lu ms",
             unsigned(sizeof(bargein::Buffers)), c.min_lag, c.max_lag, unsigned(c.window), c.guard,
             c.preemphasis_q15, kArmDb10, UL(kLateSkipMs), UL(bargein::kOnsetMinSilenceUs / 1000),
             UL(bargein::kOnsetPreUs / 1000), UL(bargein::kOnsetPostUs / 1000));
}
}  // namespace bi
#endif
#if CONFIG_SPUC_SHADOW_GATE
// Shadow uplink gate (observation only): cumulative counters and the decision events of the last
// window. The engine lives in PSRAM; producers ignore it until it is published.
namespace sg {
constexpr size_t kMaxEventsPerReport = 24;

void Start() {
    if (shadowgate::g_engine.load() != nullptr)
        return;
    void* mem = heap_caps_calloc(1, sizeof(shadowgate::Engine), MALLOC_CAP_SPIRAM);
    if (mem == nullptr) {
        ESP_LOGE(kTag, "shadow gate disabled: no PSRAM for %u B",
                 unsigned(sizeof(shadowgate::Engine)));
        return;
    }
    shadowgate::g_engine.store(new (mem) shadowgate::Engine(), std::memory_order_release);
    ESP_LOGI(kTag,
             "shadow gate: %u B in PSRAM, persist %u/%u/%u ms, bridge %u/%u/%u ms, close %lu ms, "
             "max delay %lu frames x %lu ms, lead %lu ms, ref >= %d peak hold %lu ms",
             unsigned(sizeof(shadowgate::Engine)), shadowgate::kPolicy[0].persist_ms,
             shadowgate::kPolicy[1].persist_ms, shadowgate::kPolicy[2].persist_ms,
             shadowgate::kPolicy[0].bridge_ms, shadowgate::kPolicy[1].bridge_ms,
             shadowgate::kPolicy[2].bridge_ms, UL(shadowgate::kCloseMs),
             UL(shadowgate::kMaxDelayFrames), UL(shadowgate::kFrameMs),
             UL(shadowgate::kOnsetLeadMs), shadowgate::kRefPeak, UL(shadowgate::kRefHoldMs));
}

__attribute__((noinline)) void Report() {
    auto* e = shadowgate::g_engine.load(std::memory_order_acquire);
    if (e == nullptr)
        return;
    const auto& c = e->counters();
    auto ld = [](const std::atomic<uint32_t>& a) { return UL(a.load(std::memory_order_relaxed)); };
    Begin("sg");
    Put(" spk=%d spk_ms=%lu ref_ms=%lu vad_ms=%lu runs=%lu disc=%lu starts=%lu chunks=%lu "
        "frames=%lu drop=%lu cost=%lu/%lu/%lu",
        shadowgate::g_speaking.load(std::memory_order_relaxed) ? 1 : 0, ld(c.speaking_ms),
        ld(c.ref_ms), ld(c.vad_ms), ld(c.runs), ld(c.disc), ld(c.speak_starts), ld(c.chunks),
        ld(c.frames), UL(e->events().dropped()), ld(c.hook_n), ld(c.hook_sum_us),
        ld(c.hook_max_us));
    // per policy: opens/open_ms/uncovered/lost_frames/max_delay/closes_vad/closes_state/
    // delay_cleared/delay_clear_max_ms/dropped_frames
    for (size_t i = 0; i < shadowgate::kPolicies; ++i) {
        const auto& p = c.p[i];
        Put(" p%u=%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu", unsigned(i), ld(p.opens), ld(p.open_ms),
            ld(p.uncovered), ld(p.lost_frames), ld(p.max_lag), ld(p.closes_vad), ld(p.closes_state),
            ld(p.lag_cleared), ld(p.lag_clear_max_ms), ld(p.dropped));
    }
    Flush();
    shadowgate::Event ev;
    for (size_t n = 0; n < kMaxEventsPerReport && e->events().Pop(ev); ++n) {
        Begin("sg-ev");
        Put(" t=%lld k=%s p=%d a=%lu b=%lu c=%u l=%u d=%lu f=%u r=%u", (long long)ev.t_us,
            shadowgate::KindName(ev.kind), ev.policy == shadowgate::kNoPolicy ? -1 : int(ev.policy),
            UL(ev.a), UL(ev.b), unsigned(ev.c), unsigned(ev.l), UL(ev.d), unsigned(ev.flags),
            unsigned(ev.reason));
        Flush();
    }
}
}  // namespace sg
#endif
#if CONFIG_SPUC_TURN_DIAG
// Turn diagnostic (observation only): the buffers and the reporter state live in PSRAM;
// producers ignore them until they are published. Only this task formats and prints.
namespace td {
struct Storage {
    turndiag::State state;
    turndiag::Reporter reporter;
};
Storage* storage = nullptr;  // reporter task only (after Start)
long udp_hwm_min = -1;       // lowest udp_receive high-water mark seen since boot

void Start() {
    if (storage != nullptr)
        return;
    void* mem = heap_caps_calloc(1, sizeof(Storage), MALLOC_CAP_SPIRAM);
    if (mem == nullptr) {
        ESP_LOGE(kTag, "turn diag disabled: no PSRAM for %u B", unsigned(sizeof(Storage)));
        return;
    }
    storage = new (mem) Storage();
    turndiag::g_td.store(&storage->state, std::memory_order_release);
    ESP_LOGI(kTag,
             "turn diag: %u B in PSRAM (state %u, reporter %u), bins %lu x %lu ms, window "
             "-%lu/+%lu bins, merge %lu ms, control every %lu ms",
             unsigned(sizeof(Storage)), unsigned(sizeof(turndiag::State)),
             unsigned(sizeof(turndiag::Reporter)), UL(turndiag::kBins), UL(turndiag::kBinUs / 1000),
             UL(turndiag::kPreBins), UL(turndiag::kPostBins), UL(turndiag::kMergeUs / 1000),
             UL(turndiag::kControlEveryUs / 1000));
}

__attribute__((noinline)) void Report() {
    if (storage == nullptr)
        return;
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
    // Stack high-water marks (bytes never used) of the transport tasks this diagnostic adds work
    // to, from the snapshot PutCpu() took in this report (no extra stack scan). udp_receive is
    // created per audio channel: n >= 2 means two receive tasks alive at the same time.
    long udp = -1, mqtt = -1;
    unsigned udp_n = 0;
    for (UBaseType_t i = 0; i < status_count; ++i) {
        const long h = long(statuses[i].usStackHighWaterMark);
        if (strcmp(statuses[i].pcTaskName, "udp_receive") == 0) {
            ++udp_n;
            if (udp < 0 || h < udp)
                udp = h;
        } else if (strcmp(statuses[i].pcTaskName, "mqtt_task") == 0) {
            mqtt = h;
        }
    }
    if (udp >= 0 && (udp_hwm_min < 0 || udp < udp_hwm_min))
        udp_hwm_min = udp;
    ESP_LOGI(kTag, "td-hwm udp=%ld/%ld n=%u mqtt=%ld", udp, udp_hwm_min, udp_n, mqtt);
#endif
    storage->reporter.Run(storage->state, esp_timer_get_time(),
                          [](const char* text) { ESP_LOGI(kTag, "%s", text); });
}
}  // namespace td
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
#if CONFIG_SPUC_BARGEIN_DIAG
    bi::Report(window_start_us);
#endif
#if CONFIG_SPUC_SHADOW_GATE
    sg::Report();
#endif
#if CONFIG_SPUC_TURN_DIAG
    td::Report();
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
#if CONFIG_SPUC_BARGEIN_DIAG
    bi::Start();  // before the reporter and before any producer sees the buffers
#endif
#if CONFIG_SPUC_SHADOW_GATE
    sg::Start();  // producers ignore the engine until it is published here
#endif
#if CONFIG_SPUC_TURN_DIAG
    td::Start();  // producers ignore the buffers until they are published here
#endif
#if CONFIG_SPUC_BARGEIN_DIAG_REPORTER_CORE1
    // Evaluation option (default off): same priority 0, pinned to core 1.
    started = xTaskCreateStaticPinnedToCore(ReporterTask, "D2K2", kStackBytes, nullptr, 0,
                                            reporter_stack, &reporter_tcb, 1) != nullptr;
#else
    started = xTaskCreateStatic(ReporterTask, "D2K2", kStackBytes, nullptr, 0, reporter_stack,
                                &reporter_tcb) != nullptr;
#endif
    if (!started)
        ESP_LOGE(kTag, "diag reporter not started");
}

}  // namespace diag2k2

#endif  // CONFIG_SPUC_DIAG_2K2
