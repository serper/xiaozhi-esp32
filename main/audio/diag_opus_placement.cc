// 2K.6e-opus-obs adapter: opus_codec placement probes and the D2K2 "opusp" line.
// See audio/diag_opus_placement.h. Task context only, integer only, no lock, no log on the
// audio path: the producer only stores into atomics; formatting happens in the D2K2 reporter.
#include "sdkconfig.h"
#if CONFIG_SPUC_DIAG_OPUS_PLACEMENT

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdio>

#include "audio/diag_2k2.h"
#include "audio/diag_opus_placement.h"

namespace diagopus {
namespace {

Placement placement;
// decoder_mutex_ acquisition wait in opus_codec; "slow" above 5 ms. Wall-clock only.
diag2k2::Peak decoder_lock{5000};

void PutPeak(char* line, size_t size, size_t* pos, const char* key, diag2k2::Peak& peak) {
    const auto s = peak.Take();
    int n = s.count == 0 ? snprintf(line + *pos, size - *pos, " %s=-", key)
                         : snprintf(line + *pos, size - *pos, " %s=%lu@%lu,%lu/%lu", key,
                                    (unsigned long)s.value, (unsigned long)s.at_ms,
                                    (unsigned long)s.slow, (unsigned long)s.count);
    if (n > 0)
        *pos = std::min(size - 1, *pos + size_t(n));
}

}  // namespace

int64_t NowUs() { return esp_timer_get_time(); }

Sample Now() {
    Sample s;
    s.us = NowUs();
    s.affinity = Normalize(int32_t(xTaskGetCoreID(nullptr)));
    s.core = uint8_t(xPortGetCoreID());
    return s;
}

Sample Begin(Op op) { return placement.Begin(op, Now()); }

void End(Op op, const Sample& begin) { placement.End(op, begin, Now()); }

void DecoderLockWait(int64_t start_us) {
    const int64_t now = NowUs();
    decoder_lock.Record(diag2k2::Clamp(now - start_us), start_us);
}

void Report(char* line, size_t size) {
    size_t pos = 0;
    auto put = [&](const char* fmt, auto... args) {
        int n = snprintf(line + pos, size - pos, fmt, args...);
        if (n > 0)
            pos = std::min(size - 1, pos + size_t(n));
    };
    const unsigned d0 = placement.TakeOps(kDecode, 0), d1 = placement.TakeOps(kDecode, 1);
    const unsigned e0 = placement.TakeOps(kEncode, 0), e1 = placement.TakeOps(kEncode, 1);
    put("opusp oaff=%ld chg=%lu dcore=%u/%u ecore=%u/%u", (long)placement.Affinity(),
        (unsigned long)placement.Changes(), d0, d1, e0, e1);
    // daff / eaff = count,slow,max_us for affinity unpinned / 0 / 1 (at the end of the op).
    for (Op op : {kDecode, kEncode}) {
        put("%s", op == kDecode ? " daff=" : " eaff=");
        for (unsigned b = 0; b < 3; ++b) {
            const auto w = placement.TakeByAffinity(op, b);
            put(b == 0 ? "%lu,%lu,%lu" : "/%lu,%lu,%lu", (unsigned long)w.count,
                (unsigned long)w.slow, (unsigned long)w.max_us);
        }
    }
    PutPeak(line, size, &pos, "dlk", decoder_lock);
    Transition t;
    if (placement.FirstChange(&t))
        put(" pin=%s@%lu:%ld>%ld/c%u>c%u", kOpNames[t.op], (unsigned long)(t.us / 1000),
            (long)t.before, (long)t.after, unsigned(t.core_before), unsigned(t.core_after));
    else
        put("%s", " pin=-");
    int64_t begin_us = 0;
    if (placement.RateOpen(&t, &begin_us))
        put(" rate_open=%lu+%lu:%ld>%ld/c%u>c%u", (unsigned long)(begin_us / 1000),
            (unsigned long)(t.us - begin_us), (long)t.before, (long)t.after,
            unsigned(t.core_before), unsigned(t.core_after));
    else
        put("%s", " rate_open=-");
}

}  // namespace diagopus

#endif  // CONFIG_SPUC_DIAG_OPUS_PLACEMENT
