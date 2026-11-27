"""2K.2-diag: lightweight timing counters (CONFIG_SPUC_DIAG_2K2) must not change behaviour.

  * model tests of diag_2k2.h (Peak/Events/Pending/Op/UdpRx/WriteCadence), incl. concurrency;
  * the production AFE path (afe_credit_driver) built with and without the counters:
    identical functional results, counters populated consistently;
  * the session-close scenarios (afe_close_main) with injected stalls: the counters name the
    stalled stage (controls, reset, feed or consumer) - the discrimination the field test needs;
  * source/config contracts: flag-scoped, no mutex/allocation/log in the hot path, only the
    2k2-diag variant enables it.
"""
import json
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_audio_output_cancel import method

ROOT = Path(__file__).resolve().parents[2]
ENGINE = ROOT / "main/audio/engines/afe_audio_engine.cc"
DIAG = ROOT / "main/audio/diag_2k2.h"
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
FIXTURES = ROOT / "scripts/tests/fixtures"
VARIANT = "spuc-s3-n16r8-dualmic-st7789-2k2-diag"
BASE = "spuc-s3-n16r8-dualmic-st7789-2k-fetch-credits"
CXX = ["c++", "-std=c++23", "-O1", "-Wall", "-Wextra", "-Werror", "-pthread",
       "-fsanitize=undefined", "-fno-sanitize-recover=undefined"]
CREDITS = ["-DCONFIG_SPUC_ASYNC_CAPTURE=1", "-DCONFIG_SPUC_AFE_FETCH_CREDITS=1"]

MODEL_TEST = r"""
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>
#include "audio/diag_2k2.h"
static int64_t fake_now = 1'000'000;
static uint32_t fake_runtime = 0;
int64_t diag2k2::NowUs() { return fake_now; }
uint32_t diag2k2::SelfRunTime() { return fake_runtime; }
uint32_t diag2k2::SelfTag() { return 0x41424344; }
using namespace diag2k2;
int main() {
    {   // max with its start time, slow threshold and window reset
        Peak p(100);
        p.Record(50, 2'000'000, 7);
        p.Record(150, 3'000'000, 8);
        p.Record(120, 4'000'000, 9);
        auto s = p.Take();
        assert(s.value == 150 && s.at_ms == 3000 && s.aux == 8 && s.count == 3 && s.slow == 2);
        auto e = p.Take();
        assert(e.value == 0 && e.count == 0 && e.slow == 0);
    }
    {   // concurrent writers: exact count and true maximum
        Peak p(1000);
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t)
            threads.emplace_back([&p, t] {
                for (uint32_t i = 0; i < 20000; ++i) p.Record(i * 4 + t, 0);
            });
        for (auto& th : threads) th.join();
        auto s = p.Take();
        assert(s.count == 80000 && s.value == 19999 * 4 + 3);
        assert(s.slow == 80000 - 1000);
    }
    {   // events: weight, hits, first/last, cumulative total; 0 means none
        Events ev;
        auto none = ev.Take();
        assert(none.hits == 0 && none.first_ms == 0);
        ev.Hit(5'000'000, 3);
        ev.Hit(6'500'000);
        auto s = ev.Take();
        assert(s.count == 4 && s.hits == 2 && (s.first_ms | 1) == (5000 | 1) &&
               (s.last_ms | 1) == (6500 | 1) && s.total == 4);
        ev.Hit(7'000'000);
        assert(ev.Take().total == 5);
    }
    {   // pending: oldest request wins, served once
        Pending pd;
        assert(pd.Served(1'000'000) < 0);
        pd.Request(1'000'000);
        pd.Request(1'200'000);
        auto lat = pd.Served(1'300'000);
        assert(lat >= 299000 && lat <= 301000);
        assert(pd.Served(1'400'000) < 0);
    }
    {   // scoped op: wall duration, run-time delta as switched-out discriminator
        Peak p;
        fake_now = 10'000'000;
        fake_runtime = 500;
        {
            Op op(p, true);
            fake_now += 120'000;
        }
        auto s = p.Take();
        assert(s.value == 120000 && s.aux == 0 && s.switched == 0 && s.at_ms == 10000);
        {
            Op op(p, true);
            fake_now += 90'000;
            fake_runtime += 4000;  // switched out once
        }
        s = p.Take();
        assert(s.value == 90000 && s.aux == 4000 && s.switched == 1);
        {
            Op op(p, false, 42);
            fake_now += 5;
            op.End();
            fake_now += 1'000'000;  // End() is final
        }
        s = p.Take();
        assert(s.value == 5 && s.aux == 42 && s.count == 1);
    }
    {   // UDP arrivals: gap peak and the burst that follows a long gap
        g.udp_gap.Take();
        g.udp_burst.Take();
        UdpRx rx;
        int64_t t = 50'000'000;
        for (int i = 0; i < 5; ++i) rx.Arrival(t += 60'000);
        rx.Arrival(t += 400'000);                  // 400 ms gap
        for (int i = 0; i < 6; ++i) rx.Arrival(t += 1'000);  // burst of 6
        rx.Arrival(t += 60'000);                   // back to cadence: burst recorded
        auto gap = g.udp_gap.Take();
        auto burst = g.udp_burst.Take();
        assert(gap.value == 400000 && burst.value == 6 && burst.count == 1);
    }
    {   // write cadence: intervals only within one generation
        g.write_interval.Take();
        g.write_duration.Take();
        WriteCadence w;
        w.Written(0, 10'000, 1);
        w.Written(10'000, 20'000, 1);
        w.Written(500'000, 510'000, 2);  // new generation: no interval
        w.Written(530'000, 540'000, 2);
        auto iv = g.write_interval.Take();
        auto du = g.write_duration.Take();
        assert(iv.count == 2 && iv.value == 30000 && du.count == 4 && du.value == 10000);
    }
    std::puts("diag model ok");
}
"""


def compile_run(source, flags, args=(), timeout=60):
    d = Path(tempfile.mkdtemp())
    try:
        (d / "t.cc").write_text(source)
        subprocess.run([*CXX, *flags, "-I", str(ROOT / "main"), str(d / "t.cc"), "-o",
                        str(d / "t")], check=True)
        outs = []
        for a in args or [None]:
            cmd = [str(d / "t")] + ([a] if a else [])
            outs.append(subprocess.run(cmd, check=True, capture_output=True, text=True,
                                       timeout=timeout).stdout)
        return outs
    finally:
        shutil.rmtree(d, ignore_errors=True)


def parse(out):
    kv = dict(x.split("=", 1) for x in out.split())
    return {k: (v if k == "scenario" else int(v)) for k, v in kv.items()}


CREDIT_SIGNATURES = [
    "void AfeAudioEngine::Feed(std::vector<int16_t>&& data, AudioInputMetadata metadata)",
    "void AfeAudioEngine::FeedSynchronous(std::vector<int16_t>&& data, uint32_t generation)",
    "void AfeAudioEngine::ResetInputSession()",
    "bool AfeAudioEngine::IngressCurrent(uint32_t generation)",
    "AudioIngressDiagnostics AfeAudioEngine::GetInputDiagnostics()",
    "void AfeAudioEngine::IngressTask()",
    "void AfeAudioEngine::ApplyPendingReset()",
    "void AfeAudioEngine::ProcessingTask()",
    "void AfeAudioEngine::UpdateAecState()",
    "void AfeAudioEngine::WakeProcessing()",
]
CLOSE_SIGNATURES = CREDIT_SIGNATURES + [
    "void AfeAudioEngine::ApplyAfeControls()",
    "void AfeAudioEngine::EnableWakeWordDetection(bool enable)",
    "void AfeAudioEngine::EnableVoiceProcessing(bool enable)",
    "void AfeAudioEngine::UpdateActiveState()",
]


def methods(signatures):
    source = ENGINE.read_text()
    return "\n".join(method(source, s) for s in signatures)


def close_driver(main_fixture="afe_close_main.cc"):
    """afe_credit_driver + injectable vendor control delays + production control methods."""
    d = (FIXTURES / "afe_credit_driver.cc").read_text()

    def rep(old, new):
        nonlocal d
        assert d.count(old) == 1, old[:60]
        d = d.replace(old, new)

    rep("static void vTaskDelay(int ticks) { std::this_thread::sleep_for(ticks * 10ms); }", r'''
#include <map>
static std::mutex delay_mutex;
struct DelayRun { Clock::time_point start, last; double max_ms = 0; long calls = 0; };
static std::map<std::thread::id, DelayRun> delay_runs;
static void vTaskDelay(int ticks) {
    auto begin = Clock::now();
    std::this_thread::sleep_for(ticks * 10ms);
    auto end = Clock::now();
    std::lock_guard l(delay_mutex);
    auto& r = delay_runs[std::this_thread::get_id()];
    if (r.calls == 0 || begin - r.last > 3ms) r.start = begin;
    r.last = end; ++r.calls;
    r.max_ms = std::max(r.max_ms, std::chrono::duration<double, std::milli>(end - r.start).count());
}''')
    rep("    void reset_buffer(void*) {\n        std::lock_guard l(m);", r'''    std::atomic<int> wn_delay_ms{0}, aec_delay_ms{0}, reset_delay_ms{0}, feed_spike_ms{0};
    std::atomic<int> wn_on{0}, wn_off{0}, aec_on{0}, aec_off{0};
    static void Sleep(std::atomic<int>& ms) { if (int v = ms.exchange(0)) std::this_thread::sleep_for(std::chrono::milliseconds(v)); }
    int enable_wakenet(void*) { AssertNoEngineLock(); Sleep(wn_delay_ms); ++wn_on; return 1; }
    int disable_wakenet(void*) { AssertNoEngineLock(); ++wn_off; return 1; }
    int enable_aec(void*) { AssertNoEngineLock(); Sleep(aec_delay_ms); ++aec_on; return 1; }
    int disable_aec(void*) { AssertNoEngineLock(); ++aec_off; return 1; }
    void reset_buffer(void*) {
        Sleep(reset_delay_ms);
        std::lock_guard l(m);''')
    rep("        std::this_thread::sleep_for(std::chrono::milliseconds(feed_cost_ms));",
        "        std::this_thread::sleep_for(std::chrono::milliseconds(feed_cost_ms));\n"
        "        Sleep(feed_spike_ms);")
    rep("    void ApplyAfeControls() { ++controls_applied; }\n", '''    void ApplyAfeControls();
    void EnableWakeWordDetection(bool enable);
    void EnableVoiceProcessing(bool enable);
    void UpdateActiveState();
    enum class WakeDetector { kNone, kWakeNet, kMultiNet };
    WakeDetector wake_detector_ = WakeDetector::kWakeNet;
    struct CustomWakeWord { void Start() {} void Stop() {} } custom_wake_word_obj_;
    CustomWakeWord* custom_wake_word_ = &custom_wake_word_obj_;
    std::atomic<bool> device_aec_enabled_{true};
    bool HasWakeWord() const { return true; }
''')
    rep("static void Reset(AfeAudioEngine& e) {", "[[maybe_unused]] static void Reset(AfeAudioEngine& e) {")
    d = d[:d.index("int main(int argc, char** argv) {")]
    d = d.replace("// @METHODS@", methods(CLOSE_SIGNATURES))
    return d if main_fixture is None else d + (FIXTURES / main_fixture).read_text()


@unittest.skipUnless(shutil.which("c++"), "requires native C++")
class DiagModelTests(unittest.TestCase):
    def test_model(self):
        out = compile_run(MODEL_TEST, [])[0]
        self.assertIn("diag model ok", out)


@unittest.skipUnless(shutil.which("c++"), "requires native C++")
class DiagProductionTests(unittest.TestCase):
    SCENARIOS = ["steady", "idle", "stopresume", "full", "reject", "desync", "streamreset",
                 "resetrace"]

    def credit_runs(self, diag):
        driver = (FIXTURES / "afe_credit_driver.cc").read_text().replace(
            "// @METHODS@", methods(CREDIT_SIGNATURES))
        flags = CREDITS + (["-DCONFIG_SPUC_DIAG_2K2=1"] if diag else [])
        return [parse(o) for o in compile_run(driver, flags, self.SCENARIOS, timeout=30)]

    def test_counters_do_not_change_behaviour(self):
        plain, diag = self.credit_runs(False), self.credit_runs(True)
        for p, d in zip(plain, diag):
            print(f"\n[2K.2] {p['scenario']}: plain={json.dumps(p)}\n       diag={json.dumps(d)}")
            for r in (p, d):
                self.assertEqual(r["lock_violations"], 0)
                self.assertEqual(r["old_epoch_processed"], 0)
                self.assertEqual(r["order_errors"], 0)
                self.assertEqual(r["pending"], 0)
                self.assertEqual(r["written"], r["results"] + r["c_stale"] + r["cleared"])
                self.assertEqual(r["c_feeds"], r["accepted"])
            # Same functional outcome; timing-driven counts within host jitter.
            self.assertEqual(p["vendor_warnings"], d["vendor_warnings"], p["scenario"])
            self.assertEqual(p["c_invalidated"], d["c_invalidated"], p["scenario"])
            self.assertLessEqual(abs(p["accepted"] - d["accepted"]), 2, p["scenario"])
            self.assertLessEqual(abs(p["results"] - d["results"]), 4, p["scenario"])
            self.assertEqual(d["mmr_dropped"], p["mmr_dropped"])
            # Counters are consistent with what the path did.
            self.assertEqual(d["d_feed_n"], d["feeds"], d["scenario"])  # every vendor feed()
            self.assertEqual(d["d_fetch_n"], d["fetch_calls"], d["scenario"])
            self.assertEqual(d["d_drop"], d["mmr_dropped"])
            self.assertGreaterEqual(d["d_rlat_n"], 1)                  # session reset served
            self.assertGreaterEqual(d["d_reset_n"], d["resets"] - 1)
            # Timing: reset/control responsiveness unchanged (host jitter allowance 5 ms).
            for key in ("reset_latency_us", "control_latency_us"):
                if p[key] >= 0 and d[key] >= 0:
                    self.assertLess(abs(p[key] - d[key]), 5000, (p["scenario"], key))

    def test_close_stalls_are_attributed(self):
        rows = {r["scenario"]: r for r in (parse(o) for o in compile_run(
            close_driver(), CREDITS + ["-DCONFIG_SPUC_DIAG_2K2=1"],
            ["close", "wn300", "aec300", "reset300", "feed300", "consumer300"], timeout=30))}
        for r in rows.values():
            print(f"\n[2K.2 close] {json.dumps(r)}")
            self.assertEqual(r["lock_violations"], 0)
        c = rows["close"]
        for key in ("d_wait_max", "d_ctl_max", "d_rst_max", "d_voice_max", "d_clat_max"):
            self.assertLess(c[key], 50000, key)
        self.assertEqual(c["d_drop"], 0)
        self.assertLess(c["d_gap_max"], 50000)
        self.assertLess(c["d_lock_max"], 20000)
        # Every injected stall shows up as an ingress feed gap that explains the MMR drops ...
        for name in ("wn300", "aec300", "reset300", "feed300", "consumer300"):
            r = rows[name]
            self.assertGreater(r["d_drop"], 0, name)
            self.assertEqual(r["d_drop"], r["mmr_drop"], name)
            self.assertGreaterEqual(r["d_gap_max"], 250000, name)
        # ... and the stage-specific counters name the cause.
        for name in ("wn300", "aec300"):  # vendor control call; ingress blocked on input mutex
            r = rows[name]
            self.assertGreaterEqual(r["d_ctl_max"], 250000, name)
            self.assertGreaterEqual(r["d_lock_max"], 250000, name)
            self.assertLess(r["d_feed_max"], 50000, name)
            self.assertLess(r["d_rst_max"], 50000, name)
        # vendor reset_buffer. reset_pending_ is consumed before reset_buffer(), so the ingress
        # is seen waiting for the controls queued behind the reset: the wait reason alone does
        # not name the cause; the stage peaks do.
        r = rows["reset300"]
        self.assertGreaterEqual(r["d_rst_max"], 250000)
        self.assertGreaterEqual(r["d_rlat_max"], 250000)
        self.assertGreaterEqual(r["d_wait_max"], 250000)
        self.assertNotEqual(r["d_wait_reason"], 0)
        self.assertLess(r["d_ctl_max"], 50000)
        r = rows["feed300"]  # vendor feed (AEC/SE) itself
        self.assertGreaterEqual(r["d_feed_max"], 250000)
        self.assertLess(r["d_ctl_max"], 50000)
        self.assertLess(r["d_lock_max"], 50000)
        r = rows["consumer300"]  # ProcessingTask consumer; ingress waited for reset/controls
        self.assertGreaterEqual(r["d_voice_max"], 250000)
        self.assertGreaterEqual(r["d_wait_max"], 250000)
        self.assertLess(r["d_ctl_max"], 50000)
        self.assertLess(r["d_feed_max"], 50000)


class DiagContractTests(unittest.TestCase):
    HOOKED = [
        "main/audio/engines/afe_audio_engine.cc", "main/audio/audio_service.cc",
        "main/audio/audio_service.h", "main/application.cc", "main/protocols/mqtt_protocol.cc",
        "main/protocols/mqtt_protocol.h",
        "main/display/lcd_display.cc",
        "main/boards/custom/spuc-s3-n16r8-dualmic-st7789/dual_mic_i2s_audio_codec.cc",
        "main/boards/custom/spuc-s3-n16r8-dualmic-st7789/dual_mic_i2s_audio_codec.h",
    ]

    def test_every_hook_is_flag_scoped(self):
        for rel in self.HOOKED:
            text = (ROOT / rel).read_text()
            # 2K.3 adds `#elif CONFIG_SPUC_DIAG_2K2` branches (fix / diag-only / original).
            outside = re.sub(r"#(?:el)?if CONFIG_SPUC_DIAG_2K2\n.*?#(?:endif|else)", "", text,
                             flags=re.S)
            self.assertNotIn("diag2k2", outside, rel)
            self.assertNotIn("diag_2k2", outside, rel)
        report = (BOARD / "diag_2k2_report.cc").read_text()
        self.assertIn("#if CONFIG_SPUC_DIAG_2K2", report.split("namespace")[0])

    def test_hot_path_has_no_lock_allocation_or_log(self):
        header = DIAG.read_text()
        body = header[header.index("namespace diag2k2"):header.index("#ifdef ESP_PLATFORM\n// Starts")]
        code = re.sub(r"//.*", "", body)
        for word in ("mutex", "new ", "malloc", "ESP_LOG", "printf", "std::vector", "std::string",
                     "portENTER_CRITICAL"):
            self.assertNotIn(word, code, word)
        report = (BOARD / "diag_2k2_report.cc").read_text()
        self.assertIn("xTaskCreateStatic(ReporterTask, \"D2K2\", kStackBytes, nullptr, 0,", report)
        self.assertEqual(report.count("heap_caps_malloc"), 2)  # once, at start
        self.assertNotIn("xTaskCreatePinnedToCore", report)
        self.assertNotIn("vTaskPrioritySet", report)

    def test_diag_blocks_change_no_scheduling_or_parameters(self):
        for rel in self.HOOKED:
            text = (ROOT / rel).read_text()
            for block in re.findall(r"#if CONFIG_SPUC_DIAG_2K2\n(.*?)#(?:endif|else)", text, re.S):
                for word in ("xTaskCreate", "vTaskPrioritySet", "vTaskCoreAffinitySet",
                             "MAX_ENCODE", "MAX_DECODE", "MAX_SEND", "MAX_PLAYBACK", "pclk_hz",
                             "esp_opus_enc_open", "esp_opus_dec_open", "set_ps(", "ESP_LOG",
                             "std::mutex", "lock_guard", "unique_lock", "malloc", "vTaskDelay"):
                    self.assertNotIn(word, block, (rel, word))

    def test_kconfig_and_variant(self):
        text = (ROOT / "main/Kconfig.projbuild").read_text()
        block = text[text.index("config SPUC_DIAG_2K2"):]
        block = block[:block.index("\nconfig ") if "\nconfig " in block else len(block)]
        self.assertIn("default n", block)
        self.assertIn("depends on SPUC_AFE_FETCH_CREDITS", block)
        builds = {b["name"]: b["sdkconfig_append"]
                  for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        self.assertEqual(sorted(set(builds[VARIANT]) - set(builds[BASE])),
                         ["CONFIG_SPUC_DIAG_2K2=y"])
        self.assertEqual(set(builds[BASE]) - set(builds[VARIANT]), set())
        for name, opts in builds.items():
            self.assertEqual("CONFIG_SPUC_DIAG_2K2=y" in opts,
                             name in (VARIANT, "spuc-s3-n16r8-dualmic-st7789-2k3-lvgl",
                                      "spuc-s3-n16r8-dualmic-st7789-2k4-lvgl-ui",
                                      "spuc-s3-n16r8-dualmic-st7789-2k5-lvgl-content", "spuc-s3-n16r8-dualmic-st7789-2k6d-diag", "spuc-s3-n16r8-dualmic-st7789-2k6d-sched-diag", "spuc-s3-n16r8-dualmic-st7789-2k6e-opus-obs", "spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1", "spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40", "spuc-s3-n16r8-dualmic-st7789-expressions-1", "spuc-s3-n16r8-dualmic-st7789-expressions-2", "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4", "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4-bi"), name)


if __name__ == "__main__":
    unittest.main()
