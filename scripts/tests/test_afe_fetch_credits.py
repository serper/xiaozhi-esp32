"""Phase 2K.1: credit-driven AFE fetch for the synchronous ESP-SR 2.4.7 2-mic AFE.

ESP-SR 2.4.7 (esp_afe_sr_2mic, disassembled) writes the processed block into its ring before
feed() returns (or rejects it with 0 when the ring is full) and fetch() only reads that ring.
Credits are therefore added only after an accepted feed, mean "readable now", and a fetch
without data invalidates the credits outstanding at the call. Three layers:
  * pure model tests of audio_ingress::FetchCredits / RateLimit (afe_fetch_credits.h);
  * a discrete-event comparison of legacy 20 ms polling vs credits on the synchronous model;
  * the production Feed -> IngressTask -> FeedSynchronous -> ProcessingTask chain compiled
    twice (legacy vs CONFIG_SPUC_AFE_FETCH_CREDITS) against a synchronous fake AFE;
  * source contracts (flag scoping, ordering, no locks across waits, no notifications).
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
HEADER = ROOT / "main/audio/engines/afe_audio_engine.h"
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
DRIVER = ROOT / "scripts/tests/fixtures/afe_credit_driver.cc"
VARIANT = "spuc-s3-n16r8-dualmic-st7789-2k-fetch-credits"
BASE_2J1 = "spuc-s3-n16r8-dualmic-st7789-wifi-boot-2j1"
VARIANT_2K2_DIAG = "spuc-s3-n16r8-dualmic-st7789-2k2-diag"
VARIANT_2K3 = "spuc-s3-n16r8-dualmic-st7789-2k3-lvgl"
VARIANT_2K4 = "spuc-s3-n16r8-dualmic-st7789-2k4-lvgl-ui"
VARIANT_2K5 = "spuc-s3-n16r8-dualmic-st7789-2k5-lvgl-content"
VARIANT_2K6 = "spuc-s3-n16r8-dualmic-st7789-2k6d-diag"
VARIANT_2K6S = "spuc-s3-n16r8-dualmic-st7789-2k6d-sched-diag"
VARIANT_2K6E = "spuc-s3-n16r8-dualmic-st7789-2k6e-opus-obs"
VARIANT_2K6F = "spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1"
VARIANT_DISPLAY = "spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40"
VARIANT_EXPR = "spuc-s3-n16r8-dualmic-st7789-expressions-1"  # display-rot180-spi40 + the expressive face
VARIANT_EXPR2 = "spuc-s3-n16r8-dualmic-st7789-expressions-2"  # expressions-1 + oval eyes
VARIANT_EXPR2_P4 = "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4"  # expressions-2 + P4 AFE recovery
VARIANT_EXPR2_P4_BI = "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4-bi"  # P4 + barge-in diagnostics
CXX = ["c++", "-std=c++23", "-O1", "-Wall", "-Wextra", "-Werror", "-pthread",
       "-fsanitize=undefined", "-fno-sanitize-recover=undefined"]

MODEL_TEST = r"""
#include <cassert>
#include <cstdio>
#include "audio/afe_fetch_credits.h"
using audio_ingress::FetchCredits;
using O = FetchCredits::Outcome;
using V = FetchCredits::Verdict;
int main() {
    {   // nothing readable -> no fetch attempt is allowed or counted
        FetchCredits c(2);
        assert(c.BeginFetchIfExpected() == 0 && c.counters().attempts == 0 && !c.expecting());
        c.OnFeedAccepted();
        unsigned o = c.BeginFetchIfExpected();
        assert(o == 2 && c.OnOutcome(O::Data, o) == V::None);
        o = c.BeginFetchIfExpected();
        assert(o == 1 && c.OnOutcome(O::Data, o) == V::None);
        assert(c.BeginFetchIfExpected() == 0);
        assert(c.counters().attempts == 2 && c.counters().results == 2 &&
               c.counters().feeds == 1 && c.counters().timeouts == 0);
    }
    {   // a rejected feed never creates credits
        FetchCredits c(2);
        c.OnFeedRejected();
        c.OnFeedRejected();
        assert(c.outstanding() == 0 && c.counters().rejects == 2 && c.counters().feeds == 0);
    }
    {   // one timeout invalidates exactly the credits outstanding at the call: no retry, no probe
        FetchCredits c(2);
        c.OnFeedAccepted();
        unsigned o = c.BeginFetchIfExpected();
        assert(c.OnOutcome(O::Timeout, o) == V::Invalidated && c.outstanding() == 0);
        assert(c.BeginFetchIfExpected() == 0);
        assert(c.counters().invalidated == 2 && c.counters().timeouts == 1);
        c.OnFeedAccepted();
        assert(c.outstanding() == 2);  // the next feed brings exactly its own chunks back
    }
    {   // a feed accepted during the failed call keeps its (real) credits
        FetchCredits c(2);
        c.OnFeedAccepted();
        unsigned o = c.BeginFetchIfExpected();  // 2
        c.OnFeedAccepted();                     // 4, written after the ring was found empty
        assert(c.OnOutcome(O::Timeout, o) == V::Invalidated && c.outstanding() == 2);
        assert(c.counters().invalidated == 2);
    }
    {   // NULL result: same invalidation, counted as an error
        FetchCredits c(2);
        c.OnFeedAccepted();
        c.OnFeedAccepted();
        unsigned o = c.BeginFetchIfExpected();
        assert(c.OnOutcome(O::Error, o) == V::Invalidated && c.outstanding() == 0);
        assert(c.BeginFetchIfExpected() == 0 && c.counters().errors == 1);
    }
    {   // reset clears credits; counters survive
        FetchCredits c(2);
        c.OnFeedAccepted();
        c.Reset();
        assert(c.outstanding() == 0 && c.BeginFetchIfExpected() == 0);
        c.OnStale();
        assert(c.counters().stale == 1 && c.counters().feeds == 1);
    }
    {   // cap and degenerate ratio
        FetchCredits c(2);
        for (int i = 0; i < 1000; ++i) c.OnFeedAccepted();
        assert(c.outstanding() == FetchCredits::kMaxCredits);
        FetchCredits d(0);
        assert(d.per_feed() == 1);
    }
    {   // rate limit: first event passes, then one per period
        audio_ingress::RateLimit r(5'000'000);
        assert(r.Allow(0) && !r.Allow(1) && !r.Allow(4'999'999) && r.Allow(5'000'000));
        assert(!r.Allow(5'000'001) && r.Allow(20'000'000));
    }
    std::puts("model ok");
}
"""


def simulate(policy, duration_ms=10_000, feed_ms=64.0, cost_ms=8.0, feeds_until_ms=None,
             short_every=0):
    """Discrete-event model of the synchronous AFE: feed i starts at i*feed_ms, spends cost_ms
    (AEC/SE) and then makes its chunks readable at once. Returns fetch calls, vendor warnings
    (fetch calls that found the ring empty), frames and the worst consumption delay."""
    feeds_until_ms = duration_ms if feeds_until_ms is None else feeds_until_ms
    writes = []  # (time, chunks actually written)
    for i in range(int(feeds_until_ms // feed_ms)):
        n = 1 if short_every and (i + 1) % short_every == 0 else 2
        writes.append((i * feed_ms + cost_ms, n))
    ring = []  # ready times
    wi = 0
    t = 0.0
    calls = warnings = results = 0
    max_delay = 0.0
    credits = 0

    def advance(now):
        nonlocal wi, credits
        while wi < len(writes) and writes[wi][0] <= now:
            wt, n = writes[wi]
            wi += 1
            ring.extend([wt] * n)
            credits = min(64, credits + 2)  # the geometry says 2

    while t < duration_ms:
        advance(t)
        if policy == "credit" and credits == 0:
            nxt = writes[wi][0] if wi < len(writes) else duration_ms
            t = min(max(nxt, t), t + 100.0)
            continue
        calls += 1
        at_call = credits
        deadline = t + 20.0
        while not ring:
            nxt = writes[wi][0] if wi < len(writes) else float("inf")
            if nxt > deadline:
                break
            t = nxt
            advance(t)
        if ring:
            ready = ring.pop(0)
            results += 1
            max_delay = max(max_delay, t - ready)
            if policy == "credit":
                credits -= 1
        else:
            t = deadline
            warnings += 1
            if policy == "credit":
                credits -= min(at_call, credits)
    produced = sum(n for _, n in writes)
    return dict(calls=calls, warnings=warnings, results=results, max_delay=max_delay,
                produced=produced, pending=len(ring), feeds=len(writes))


@unittest.skipUnless(shutil.which("c++"), "requires native C++")
class FetchCreditModelTests(unittest.TestCase):
    def test_model(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d)
            (p / "m.cc").write_text(MODEL_TEST)
            subprocess.run([*CXX, "-I", str(ROOT / "main"), str(p / "m.cc"), "-o", str(p / "m")],
                           check=True)
            out = subprocess.run([str(p / "m")], check=True, capture_output=True, text=True,
                                 timeout=10).stdout
            self.assertIn("model ok", out)


class FetchPolicySimulationTests(unittest.TestCase):
    def test_steady_state(self):
        legacy, credit = simulate("legacy"), simulate("credit")
        # Legacy: chunks are taken at once, then 20 ms polls run dry until the next feed.
        self.assertGreaterEqual(legacy["warnings"], 2 * legacy["feeds"])
        self.assertEqual(credit["warnings"], 0)
        self.assertEqual(credit["calls"], credit["produced"])
        self.assertEqual(credit["results"], credit["produced"])
        self.assertEqual(credit["max_delay"], 0.0)
        self.assertEqual(legacy["max_delay"], 0.0)

    def test_stop_and_idle_never_poll(self):
        self.assertEqual(simulate("credit", feeds_until_ms=2_000)["warnings"], 0)
        self.assertEqual(simulate("credit", feeds_until_ms=0)["calls"], 0)
        self.assertGreater(simulate("legacy", feeds_until_ms=2_000)["warnings"], 8_000 // 20 - 10)

    def test_mismatch_costs_one_warning_and_loses_nothing(self):
        credit = simulate("credit", short_every=5)
        short = credit["feeds"] // 5
        self.assertEqual(credit["warnings"], short)
        self.assertEqual(credit["results"], credit["produced"])
        self.assertEqual(credit["max_delay"], 0.0)


@unittest.skipUnless(shutil.which("c++"), "requires native C++")
class ProductionFetchPathTests(unittest.TestCase):
    _cache = {}

    @classmethod
    def build(cls, credits):
        if credits in cls._cache:
            return cls._cache[credits]
        source = ENGINE.read_text()
        signatures = [
            "void AfeAudioEngine::Feed(std::vector<int16_t>&& data, AudioInputMetadata metadata)",
            "void AfeAudioEngine::FeedSynchronous(std::vector<int16_t>&& data, uint32_t generation)",
            "void AfeAudioEngine::ResetInputSession()",
            "bool AfeAudioEngine::IngressCurrent(uint32_t generation)",
            "AudioIngressDiagnostics AfeAudioEngine::GetInputDiagnostics()",
            "void AfeAudioEngine::IngressTask()",
            "void AfeAudioEngine::ApplyPendingReset()",
            "void AfeAudioEngine::ProcessingTask()",
            "void AfeAudioEngine::UpdateAecState()",
        ]
        if credits:
            signatures.append("void AfeAudioEngine::WakeProcessing()")
        driver = DRIVER.read_text().replace(
            "// @METHODS@", "\n".join(method(source, s) for s in signatures))
        d = Path(tempfile.mkdtemp())
        (d / "t.cc").write_text(driver)
        flags = ["-DCONFIG_SPUC_ASYNC_CAPTURE=1"]
        if credits:
            flags.append("-DCONFIG_SPUC_AFE_FETCH_CREDITS=1")
        subprocess.run([*CXX, *flags, "-I", str(ROOT / "main"), str(d / "t.cc"), "-o",
                        str(d / "t")], check=True)
        cls._cache[credits] = d / "t"
        return d / "t"

    @classmethod
    def tearDownClass(cls):
        for exe in cls._cache.values():
            shutil.rmtree(exe.parent, ignore_errors=True)
        cls._cache.clear()

    def run_case(self, credits, scenario):
        out = subprocess.run([str(self.build(credits)), scenario], check=True,
                             capture_output=True, text=True, timeout=30).stdout
        m = dict(kv.split("=", 1) for kv in out.split())
        r = {k: (v if k == "scenario" else int(v)) for k, v in m.items()}
        print(f"\n[2K.1] {'credit' if credits else 'legacy'} {json.dumps(r)}")
        self.assertEqual(r["lock_violations"], 0)
        self.assertEqual(r["notify_other"], 0)
        self.assertEqual(r["order_errors"], 0)
        return r

    def both(self, scenario):
        return self.run_case(False, scenario), self.run_case(True, scenario)

    def assert_no_loss(self, c):
        # Every chunk written is processed, discarded as stale, cleared by a reset or pending.
        self.assertEqual(c["written"], c["results"] + c["c_stale"] + c["cleared"] + c["pending"])
        self.assertEqual(c["pending"], 0)
        self.assertEqual(c["c_feeds"], c["accepted"])
        self.assertEqual(c["c_rejects"], c["rejected"])
        self.assertEqual(c["c_results"], c["results"] + c["c_stale"])

    def assert_no_unproductive_fetch(self, c):
        self.assertEqual(c["vendor_warnings"], 0)
        self.assertEqual(c["c_timeouts"] + c["c_errors"] + c["c_invalidated"], 0)
        self.assertEqual(c["fetch_calls"], c["c_attempts"])
        self.assertEqual(c["c_attempts"], c["c_results"])
        self.assertEqual(c["own_warnings"], 0)

    def assert_mmr_clean(self, r):
        self.assertEqual(r["mmr_dropped"], 0)
        self.assertEqual(r["mmr_expired"], 0)

    def test_steady_state(self):
        legacy, credit = self.both("steady")
        for r in (legacy, credit):
            self.assert_mmr_clean(r)
            self.assertEqual(r["mmr_gaps"], 0)
            self.assertGreaterEqual(r["accepted"], 15)
        self.assertGreaterEqual(legacy["vendor_warnings"], legacy["accepted"])  # field symptom
        self.assert_no_unproductive_fetch(credit)
        self.assert_no_loss(credit)
        self.assertEqual(credit["old_epoch_processed"], 0)

    def test_idle_active_afe_is_not_polled_and_reset_control_stay_prompt(self):
        legacy, credit = self.both("idle")
        self.assertGreaterEqual(legacy["window_calls"], 15)  # ~30 in 600 ms
        self.assertEqual(credit["window_calls"], 0)
        self.assertEqual(credit["fetch_calls"], 0)
        for r in (legacy, credit):
            self.assertLess(r["reset_latency_us"], 40_000)
            self.assertLess(r["control_latency_us"], 40_000)

    def test_stop_and_resume(self):
        legacy, credit = self.both("stopresume")
        self.assertGreaterEqual(legacy["window_warnings"], 15)
        self.assertEqual(credit["window_calls"], 0)
        self.assert_mmr_clean(credit)
        self.assert_no_unproductive_fetch(credit)
        self.assert_no_loss(credit)
        self.assertGreaterEqual(credit["results"], 2 * 12)  # both segments delivered

    def test_full_ring_rejected_feed_creates_no_credit(self):
        legacy, credit = self.both("full")
        self.assertGreater(credit["rejected"], 0)
        self.assertGreater(credit["full_warnings"], 0)
        self.assert_no_unproductive_fetch(credit)
        self.assert_no_loss(credit)
        self.assertGreater(legacy["vendor_warnings"], 0)

    def test_rejected_feed_makes_no_fetch(self):
        legacy, credit = self.both("reject")
        self.assertGreater(credit["c_rejects"], 3)
        self.assertEqual(credit["window_calls"], 0)
        self.assertGreater(legacy["window_calls"], 10)
        self.assert_no_unproductive_fetch(credit)
        self.assert_no_loss(credit)

    def test_accounting_mismatch_is_invalidated_once_without_loss(self):
        legacy, credit = self.both("desync")
        short = credit["accepted"] // 5
        self.assertGreaterEqual(short, 2)
        # Exactly one empty fetch per injected mismatch, then the credit is gone.
        self.assertEqual(credit["c_timeouts"], credit["vendor_warnings"])
        self.assertLessEqual(credit["vendor_warnings"], short + 1)
        self.assertGreaterEqual(credit["vendor_warnings"], short)
        self.assertEqual(credit["c_invalidated"], credit["c_timeouts"])
        self.assertLessEqual(credit["own_warnings"], 1)  # rate-limited, 1 per 5 s
        self.assertEqual(credit["c_warnings"], credit["own_warnings"])
        self.assert_no_loss(credit)
        self.assertGreater(legacy["vendor_warnings"], 5 * credit["vendor_warnings"])

    def test_null_result_never_hot_loops(self):
        credit = self.run_case(True, "error")
        self.assertLessEqual(credit["fetch_calls"], credit["accepted"] + 2)
        self.assertEqual(credit["c_errors"], credit["fetch_calls"])
        self.assertLessEqual(credit["own_warnings"], 1)

    def test_reset_and_control_while_streaming(self):
        legacy, credit = self.both("streamreset")
        for r in (legacy, credit):
            self.assertEqual(r["mmr_dropped"], 0)
            self.assertLess(r["reset_latency_us"], 80_000)
            self.assertLess(r["control_latency_us"], 80_000)
        self.assert_no_unproductive_fetch(credit)
        self.assert_no_loss(credit)

    def test_reset_racing_a_just_completed_feed_leaves_no_stale_credit(self):
        credit = self.run_case(True, "resetrace")
        self.assertGreaterEqual(credit["resets"], 11)
        self.assertEqual(credit["old_epoch_processed"], 0)  # no pre-reset chunk reaches users
        self.assert_no_unproductive_fetch(credit)  # no credit survived its reset
        self.assert_no_loss(credit)


class SourceContractTests(unittest.TestCase):
    def credit_blocks(self, text):
        return re.findall(r"#if CONFIG_SPUC_AFE_FETCH_CREDITS(.*?)#(?:endif|else)", text, re.S)

    def test_credit_after_accepted_feed_under_the_input_mutex(self):
        body = method(ENGINE.read_text(),
                      "void AfeAudioEngine::FeedSynchronous(std::vector<int16_t>&& data, "
                      "uint32_t generation)")
        lock = body.index("std::lock_guard<std::mutex> lock(input_buffer_mutex_);")
        fed = body.index("const int fed = afe_iface_->feed(")
        accepted = body.index("fetch_credits_.OnFeedAccepted();")
        self.assertLess(lock, fed)
        self.assertLess(fed, accepted)
        self.assertIn("if (fed > 0)\n                    fetch_credits_.OnFeedAccepted();", body)
        self.assertIn("fetch_credits_.OnFeedRejected();", body)
        self.assertNotIn("OnFeed()", ENGINE.read_text())
        reset = method(ENGINE.read_text(), "void AfeAudioEngine::ApplyPendingReset()")
        self.assertIn("std::try_to_lock", reset)
        self.assertLess(reset.index("reset_buffer(afe_data_)"), reset.index("fetch_credits_.Reset()"))

    def test_credit_blocks_hold_no_lock_across_waits_and_use_event_bits(self):
        body = method(ENGINE.read_text(), "void AfeAudioEngine::ProcessingTask()")
        for block in self.credit_blocks(body):
            self.assertNotIn("ulTaskNotifyTake", block)
            self.assertNotIn("xTaskNotifyGive", block)
            for section in re.findall(r"portENTER_CRITICAL(.*?)portEXIT_CRITICAL", block, re.S):
                for forbidden in ("WaitBits", "afe_iface_", "ESP_LOG", "vTaskDelay"):
                    self.assertNotIn(forbidden, section)
        self.assertIn("ret_value == ESP_FAIL", body)
        self.assertNotIn("data_size > 0", body)
        self.assertIn("pdMS_TO_TICKS(kCreditFetchTimeoutMs)", body)
        header = HEADER.read_text()
        self.assertIn("kFetchWake = 1 << 3", header)
        self.assertIn("kCreditFetchTimeoutMs = 20;", header)
        driver = DRIVER.read_text()
        for name, value in (("kWakeWordEnabled", "1 << 0"), ("kVoiceProcessingEnabled", "1 << 1"),
                            ("kAfeActive", "1 << 2")):
            self.assertIn(f"EventBits_t {name} = {value};", header)
            self.assertIn(f"{name} = {value}", driver)

    def test_no_reconciliation_streak_probe_or_priming(self):
        model = (ROOT / "main/audio/afe_fetch_credits.h").read_text()
        code = re.sub(r"//.*", "", model)
        for word in ("streak", "probe", "kReconcile", "prime", "PRIME"):
            self.assertNotIn(word, code)

    def test_flag_scoping_and_legacy_code_preserved(self):
        # 2K.2-diag hooks (nested inside credit blocks, never with #else) are removed first.
        engine = re.sub(r"#if CONFIG_SPUC_DIAG_2K2\n.*?#endif\n", "", ENGINE.read_text(),
                        flags=re.S)

        def strip(match):  # keep only the #else branch of each credit-only block
            body = match.group(1)
            return body.split("#else\n", 1)[1] if "#else\n" in body else ""

        legacy = re.sub(r"#if [^\n]*CONFIG_SPUC_AFE_FETCH_CREDITS[^\n]*\n(.*?)#endif\n", strip, engine,
                        flags=re.S)
        self.assertNotIn("fetch_credits_", legacy)
        self.assertIn("pdMS_TO_TICKS(20)", method(legacy, "void AfeAudioEngine::ProcessingTask()"))
        self.assertIn("            afe_iface_->feed(afe_data_, input_buffer_.data());\n", legacy)
        meta = (ROOT / "main/audio/input_metadata.h").read_text()
        self.assertIn("#if CONFIG_SPUC_AFE_FETCH_CREDITS", meta)

    def test_kconfig_default_off_and_exclusive(self):
        text = (ROOT / "main/Kconfig.projbuild").read_text()
        block = text[text.index("config SPUC_AFE_FETCH_CREDITS"):]
        block = block[:block.index("\nconfig ") if "\nconfig " in block else len(block)]
        self.assertIn("default n", block)
        for dep in ("BOARD_TYPE_SPUC_S3_N16R8_DUALMIC_ST7789", "SPUC_ASYNC_CAPTURE",
                    "!SPUC_AFE_FETCH_GATE"):
            self.assertIn(dep, block)

    def test_variant_is_2j1_plus_exactly_one_option(self):
        builds = {b["name"]: b["sdkconfig_append"]
                  for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        new, base = builds[VARIANT], builds[BASE_2J1]
        self.assertEqual(sorted(set(new) - set(base)), ["CONFIG_SPUC_AFE_FETCH_CREDITS=y"])
        self.assertEqual(set(base) - set(new), set())
        for name, opts in builds.items():
            self.assertEqual("CONFIG_SPUC_AFE_FETCH_CREDITS=y" in opts,
                             name in (VARIANT, VARIANT_2K2_DIAG, VARIANT_2K3, VARIANT_2K4,
                                      VARIANT_2K5, VARIANT_2K6, VARIANT_2K6S, VARIANT_2K6E, VARIANT_2K6F, VARIANT_DISPLAY, VARIANT_EXPR, VARIANT_EXPR2, VARIANT_EXPR2_P4, VARIANT_EXPR2_P4_BI), name)

    def test_codec_report_line_is_flag_scoped(self):
        codec = (BOARD / "dual_mic_i2s_audio_codec.cc").read_text()
        i = codec.index('"AFE fetch: feeds=')
        self.assertIn("#if CONFIG_SPUC_AFE_FETCH_CREDITS", codec[i - 200:i])
        self.assertIn("rejects=", codec[i:i + 200])
        self.assertIn("invalidated=", codec[i:i + 200])


if __name__ == "__main__":
    unittest.main()
