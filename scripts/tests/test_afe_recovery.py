"""P4: AFE ingress recovery (MMR expired -> gap -> reset -> wait -> expired cascade).

Layers:
  * pure model tests of audio_ingress::ResetEpochs (afe_reset_epoch.h) and Queue::Purge;
  * the production Feed -> IngressTask -> FeedSynchronous / ApplyPendingReset chain compiled per
    recovery policy into a deterministic virtual-time simulator (fixtures/afe_recovery_driver.cc):
    legacy, E, W, E+W and EPWT (purge 40 / 60 ms, bound 100 ms);
  * source and configuration contracts (flag scoping, ordering, variants, defaults).
Invariants checked in every simulated run: I1 no PCM joined across a loss inside a vendor chunk,
I2 a reset_buffer() between discontinuous chunks, I3 no fetch of data written before the last
reset, credited fetches always find data, and no blocking call inside an ingress critical section.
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
KCONFIG = ROOT / "main/Kconfig.projbuild"
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
DRIVER = ROOT / "scripts/tests/fixtures/afe_recovery_driver.cc"
VARIANT_P4 = "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4"
VARIANT_P4_BI = "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4-bi"  # P4 + CONFIG_SPUC_BARGEIN_DIAG only
SIGNATURES = [
    "void AfeAudioEngine::Feed(std::vector<int16_t>&& data, AudioInputMetadata metadata)",
    "void AfeAudioEngine::FeedSynchronous(std::vector<int16_t>&& data, uint32_t generation)",
    "void AfeAudioEngine::WakeProcessing()",
    "void AfeAudioEngine::ResetInputSession()",
    "bool AfeAudioEngine::IngressCurrent(uint32_t generation)",
    "AudioIngressDiagnostics AfeAudioEngine::GetInputDiagnostics()",
    "void AfeAudioEngine::IngressTask()",
    "void AfeAudioEngine::ApplyPendingReset()",
    "void AfeAudioEngine::UpdateActiveState()",
]
BASE_FLAGS = ["-DCONFIG_SPUC_ASYNC_CAPTURE=1", "-DCONFIG_SPUC_AFE_FETCH_CREDITS=1"]
E = ["-DCONFIG_SPUC_AFE_RECOVERY_EPISODE=1", "-DCONFIG_SPUC_AFE_RECOVERY_PURGE_MS=0",
     "-DCONFIG_SPUC_AFE_RECOVERY_TIMEOUT_MS=0"]
W = ["-DCONFIG_SPUC_AFE_RECOVERY_NOTIFY=1"]


def epwt(purge):
    return ["-DCONFIG_SPUC_AFE_RECOVERY_EPISODE=1", f"-DCONFIG_SPUC_AFE_RECOVERY_PURGE_MS={purge}",
            "-DCONFIG_SPUC_AFE_RECOVERY_TIMEOUT_MS=100", *W]


POLICIES = {"legacy": [], "E": E, "W": W, "EW": E + W, "EPWT40": epwt(40), "EPWT60": epwt(60),
            "EPWT60BI": epwt(60) + ["-DCONFIG_SPUC_BARGEIN_DIAG=1"]}
FIXED = ("E", "W", "EW", "EPWT40", "EPWT60")
HAS_CXX = shutil.which("c++") is not None
INVARIANTS = ("splice_within", "splice_no_reset", "stale_fetch", "credit_no_data", "wait_in_critical",
              "feed_inactive", "feed_before_session_reset")


def strip_guarded(text, prefix):
    """Drop every `#if <prefix>...` block up to its matching #else/#endif (nesting aware)."""
    out, depth, skip_at = [], 0, None
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("#if"):
            depth += 1
            if skip_at is None and prefix in s:
                skip_at = depth
                continue
        elif s.startswith("#else") and skip_at == depth:
            skip_at = None
            continue
        elif s.startswith("#endif"):
            depth -= 1
            if skip_at is not None and depth < skip_at:
                skip_at = None
                continue
        if skip_at is None:
            out.append(line)
    return "\n".join(out)


def compile_cxx(source, out, flags):
    cc = out.with_suffix(".cc")
    cc.write_text(source)
    subprocess.run(["c++", "-std=c++23", "-O1", "-Wall", "-Wextra", "-Werror", "-pthread",
                    "-Wno-unused-function", "-Wno-unused-parameter", "-fsanitize=undefined",
                    "-fno-sanitize-recover=undefined", *flags, "-I", str(ROOT / "main"), str(cc),
                    "-o", str(out)], check=True)
    return out


@unittest.skipUnless(HAS_CXX, "requires a host C++ compiler")
class ResetEpochModelTests(unittest.TestCase):
    def test_epochs_wrap_monotonic_and_confirm_only_later_resets(self):
        source = r'''
#include "audio/afe_reset_epoch.h"
#include <atomic>
#include <cassert>
#include <thread>
#include <vector>
using audio_ingress::ResetEpochs;
int main() {
    for (uint32_t seed : {0u, 0x7ffffffeu, 0xfffffffdu}) {
        ResetEpochs r; r.SeedForTest(seed);
        uint32_t a = r.Request();
        assert(!r.Served(a));
        uint32_t t = r.Requested();
        uint32_t b = r.Request();          // races with the service: not covered by t
        r.MarkServed(t);
        assert(r.Served(a) && !r.Served(b));
        r.MarkServed(t - 1);               // never moves backwards (stale/duplicate service)
        assert(r.Served(a) && r.ServedEpoch() == t);
        r.MarkServed(r.Requested());
        assert(r.Served(b));
    }
    // Concurrency: a confirmation always means a reset that began after the request.
    ResetEpochs r; std::atomic<bool> pending{false}, stop{false};
    std::atomic<uint32_t> begun{0};
    std::thread afe([&] {
        while (!stop.load()) {
            if (pending.exchange(false)) {
                uint32_t target = r.Requested();
                begun.fetch_add(1);
                r.MarkServed(target);
            }
        }
    });
    std::vector<std::thread> req;
    for (int k = 0; k < 3; ++k)
        req.emplace_back([&] {
            for (int i = 0; i < 20000; ++i) {
                uint32_t before = begun.load();
                uint32_t e = r.Request();
                pending = true;
                while (!r.Served(e)) {}
                assert(begun.load() > before);
            }
        });
    for (auto& t : req) t.join();
    stop = true; afe.join();
}
'''
        with tempfile.TemporaryDirectory() as d:
            exe = compile_cxx(source, Path(d) / "epochs", ["-DCONFIG_SPUC_AFE_RECOVERY_EPISODE=1"])
            subprocess.run([str(exe)], check=True, timeout=60)

    def test_queue_purge_counts_separately_and_keeps_recent_order(self):
        source = r'''
#include "audio/mmr_ingress.h"
#include <array>
#include <cassert>
using audio_ingress::Queue;
int main() {
    Queue q; Queue::Block b; std::array<int16_t, 480> pcm{};
    for (uint32_t n = 1; n <= 12; ++n) assert(q.Push(pcm.data(), 480, {int64_t(n) * 10000, n, true}, n * 10000));
    // now = 125 ms: ages 115..5 ms; purge > 40 ms drops sequences 1..8
    assert(q.Purge(125000, 40000) == 8);
    auto d = q.Snapshot();
    assert(d.expired == 0 && d.depth == 4 && d.dropped == 0);  // purged blocks are not expired
    for (uint32_t n = 9; n <= 12; ++n) { assert(q.Pop(b, 125000)); assert(b.metadata.sequence == n); }
    assert(q.Purge(125000, 40000) == 0);
}
'''
        with tempfile.TemporaryDirectory() as d:
            exe = compile_cxx(source, Path(d) / "purge", ["-DCONFIG_SPUC_AFE_RECOVERY_EPISODE=1",
                                                         "-DCONFIG_SPUC_AFE_RECOVERY_PURGE_MS=40"])
            subprocess.run([str(exe)], check=True, timeout=10)


@unittest.skipUnless(HAS_CXX, "requires a host C++ compiler")
class RecoverySimulationTests(unittest.TestCase):
    tmp = None
    exes = {}

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        src = ENGINE.read_text()
        driver = DRIVER.read_text().replace("// @METHODS@", "\n".join(method(src, s) for s in SIGNATURES))
        for name, flags in POLICIES.items():
            cls.exes[name] = compile_cxx(driver, Path(cls.tmp.name) / f"sim_{name}", BASE_FLAGS + flags)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_sim(self, policy, **kw):
        args = [f"{k}={v}" for k, v in kw.items()]
        out = subprocess.run([str(self.exes[policy]), *args], check=True, capture_output=True,
                             text=True, timeout=120).stdout
        r = json.loads(out)
        for k in INVARIANTS:
            self.assertEqual(r[k], 0, f"{policy} {kw}: invariant {k} broken: {r}")
        return r

    def matrix(self, policies=POLICIES, **kw):
        return {p: self.run_sim(p, **kw) for p in policies}

    # ---- the cascade with the original policy, and its removal
    def test_original_policy_reproduces_the_absorbing_cascade(self):
        # One gap whose reset is served 300 ms late, at light load (45 ms per 64 ms chunk).
        r = self.matrix(duration_s=30, feed_ms=45, jitter_ms=5, lost="1000", afe_stall="10:10.3")
        self.assertGreaterEqual(r["legacy"]["storm_windows"], 3, r["legacy"])
        self.assertLess(r["legacy"]["fed_frac"], 0.5, r["legacy"])
        for p in FIXED:
            self.assertEqual(r[p]["storm_windows"], 0, (p, r[p]))
            self.assertGreater(r[p]["fed_frac"], 0.98, (p, r[p]))
        # Sustained overload (100 ms per chunk): the original collapses, the fixes stay near
        # capacity (64/100) and EPWT feeds the freshest audio.
        r = self.matrix(duration_s=20, feed_ms=100)
        self.assertLess(r["legacy"]["fed_frac"], 0.05, r["legacy"])
        for p in FIXED:
            self.assertEqual(r[p]["storm_windows"], 0, (p, r[p]))
            self.assertGreater(r[p]["fed_frac"], 0.5, (p, r[p]))
        self.assertLess(r["EPWT40"]["fed_ge60_frac"], r["EW"]["fed_ge60_frac"], r)

    def test_processing_delays_40_60_100_150_and_bursts(self):
        for feed in (40, 60):
            r = self.matrix(duration_s=20, feed_ms=feed)
            for p, x in r.items():
                self.assertEqual((x["gaps"], x["expired"], x["resets"]), (0, 0, 0), (p, x))
        for feed in (100, 150):
            r = self.matrix(duration_s=20, feed_ms=feed)
            for p in ("EPWT40", "EPWT60"):
                self.assertEqual(r[p]["storm_windows"], 0, r[p])
                self.assertLessEqual(r[p]["max_nofeed_ms"], feed + 100, r[p])
        for burst in (100, 150):  # 5 s of high delay inside a 60+-8 ms load, then recovery
            r = self.matrix(duration_s=30, feed_ms=60, jitter_ms=8, burst=f"10:15:{burst}", seed=3)
            self.assertGreaterEqual(r["legacy"]["storm_windows"], 3, r["legacy"])
            for p in FIXED:
                self.assertEqual(r[p]["storm_windows"], 0, (p, r[p]))
                self.assertGreater(r[p]["fed_frac"], 0.88, (p, r[p]))

    def test_recovery_after_sustained_delays(self):
        # 10 s at 150 ms per chunk, then a normal 45 ms load for 20 s: a single bounded episode
        # train during the overload, nothing after it.
        for p in FIXED:
            r = self.run_sim(p, duration_s=30, feed_ms=45, burst="5:15:150")
            self.assertEqual(r["storm_windows"], 0, (p, r))
            post = self.run_sim(p, duration_s=30, feed_ms=45, burst="5:15:150", seed=2)
            self.assertEqual(post["gaps"], r["gaps"])  # deterministic: same schedule, same result
        r = self.run_sim("EPWT40", duration_s=30, feed_ms=45, burst="5:15:150")
        self.assertEqual(r["recoveries"], r["p4_episodes"], r)
        self.assertEqual(r["rst_req"], r["p4_episodes"], r)
        self.assertLess(r["recovery_max_ms"], 30, r)

    def test_bargein_diagnostics_do_not_change_the_recovery(self):
        # The barge-in diagnostic hooks in the ingress only record events: identical results,
        # and one P4 open / recovered event per episode.
        for kw in (dict(duration_s=60, feed_ms=62, ar=0.9, ar_sd_ms=2.6, turns="30:10:48", seed=3),
                   dict(duration_s=30, feed_ms=45, jitter_ms=5, lost="1000", afe_stall="10:20")):
            a = self.run_sim("EPWT60", **kw)
            b = self.run_sim("EPWT60BI", **kw)
            self.assertEqual({k: v for k, v in b.items() if not k.startswith("bi_")}, a, kw)
            self.assertEqual(b["bi_open"], a["p4_episodes"], b)
            self.assertEqual(b["bi_recovered"], a["recoveries"], b)
            self.assertEqual(b["bi_lost"], 0, b)

    def test_lost_blocks_open_one_reset_each(self):
        r = self.matrix(duration_s=30, feed_ms=62, jitter_ms=6, lost="500,1200-1203,2000-2011", seed=5)
        for p, x in r.items():
            self.assertEqual(x["gaps"], 3, (p, x))
            self.assertEqual(x["storm_windows"], 0, (p, x))
        for p in ("E", "EW", "EPWT40", "EPWT60"):
            self.assertEqual((r[p]["p4_episodes"], r[p]["rst_req"], r[p]["recoveries"]), (3, 3, 3), r[p])

    # ---- notifications (W): duplicated, late, lost
    def test_wake_hints_duplicated_late_or_lost_never_confirm_a_reset(self):
        kw = dict(duration_s=30, feed_ms=60, jitter_ms=8, burst="10:15:100", lost="300,1700", seed=3)
        legacy = self.run_sim("legacy", **kw)
        for fault in ("dup", "late", "lost"):
            r = self.matrix(("W", "EW", "EPWT40"), wake_fault=fault, **kw)  # invariants checked
            for p in ("EW", "EPWT40"):
                self.assertEqual(r[p]["storm_windows"], 0, (fault, p, r[p]))
                self.assertGreater(r[p]["fed_frac"], 0.88, (fault, p, r[p]))
            # W alone degrades to the legacy 1-tick polling when the hint is late or lost: it may
            # relapse into reset storms (never worse than legacy); E is what removes them.
            self.assertGreaterEqual(r["W"]["fed_frac"], legacy["fed_frac"], (fault, r["W"], legacy))
            # a lost or late wake-up costs at most the 1-tick fallback, never a stuck wait
            self.assertLess(r["EPWT40"]["recovery_max_ms"], 45, (fault, r["EPWT40"]))

    # ---- generation changes and session transitions
    def test_generation_change_during_a_pending_reset(self):
        # gap at 10 s, audio_afe stalled until 10.3 s, ResetInputSession at 10.1 s
        r = self.matrix(duration_s=20, feed_ms=45, jitter_ms=5, lost="1000", afe_stall="10:10.3", session="10.1")
        for p, x in r.items():
            self.assertGreater(x["flushed"] + x["rejected"], 0, (p, x))
            if p != "legacy":
                self.assertEqual(x["storm_windows"], 0, (p, x))
                self.assertGreater(x["fed_frac"], 0.97, (p, x))

    def test_reset_concurrent_with_session_change(self):
        # session changes land on the same virtual instants as gap resets and their service
        for service in (0, 1, 10):
            r = self.matrix(duration_s=20, feed_ms=62, jitter_ms=6, service_ms=service,
                            lost="499,699,899", session="5.0,7.0,9.0,9.001,9.01")
            for p in FIXED:
                self.assertEqual(r[p]["storm_windows"], 0, (service, p, r[p]))

    def test_afe_deactivation_cancels_a_pending_recovery(self):
        # UpdateActiveState (EnableVoiceProcessing false/true) while an episode is open: the
        # reset is pending, audio_afe is stalled (10.0-10.5 s) and then parked while the AFE is
        # inactive. Nothing may be fed while inactive (feed_inactive) and the re-activated session
        # must not be fed before a reset served after the re-activation
        # (feed_before_session_reset): a cancelled recovery confirms nothing for the new session.
        for off, on in (("10.05", "10.2"), ("10.05", "11.0"), ("10.4", "10.45"), ("12.0", "12.5")):
            r = self.matrix(duration_s=20, feed_ms=62, jitter_ms=6, lost="1000", afe_stall="10:10.5",
                            deactivate=off, activate=on)
            for p, x in r.items():
                self.assertEqual(x["activations"], 1, (off, on, p, x))
                self.assertGreater(x["flushed"] + x["rejected"], 0, (off, on, p, x))
                if p != "legacy":
                    self.assertEqual(x["storm_windows"], 0, (off, on, p, x))
                    self.assertGreater(x["fed_frac"], 0.85, (off, on, p, x))
                    if "rst_req" in x:  # policies with E
                        self.assertEqual(x["rst_ok"], x["rst_req"], (off, on, p, x))
        # Repeated toggles during sustained overload (episodes open at every transition).
        r = self.matrix(duration_s=30, feed_ms=100, deactivate="5,10.01,15,20.3",
                        activate="5.5,10.02,17,20.31")
        for p, x in r.items():
            self.assertEqual(x["activations"], 4, (p, x))

    def test_feed_and_fetch_during_session_transitions(self):
        r = self.matrix(duration_s=60, feed_ms=60, ar=0.9, ar_sd_ms=2.6, turns="3:1:48",
                        controls="7.5,20.25,33", seed=4)
        for p, x in r.items():
            self.assertGreater(x["controls_applied"], 0, (p, x))
            self.assertGreater(x["flushed"], 0, (p, x))

    # ---- saturated queue, stopped or delayed tasks
    def test_saturated_queue_and_expired_blocks(self):
        r = self.matrix(duration_s=20, feed_ms=150)
        for p, x in r.items():
            self.assertEqual(x["high_water"], 12, (p, x))
        self.assertGreater(r["EPWT40"]["purged"], 0)

    def test_audio_afe_stalled_or_gone(self):
        # audio_afe does not respond for 10 s after a gap: nothing is fed unflushed (the
        # invariants), the bounded wait keeps the ingress live, and it resumes afterwards.
        r = self.matrix(duration_s=30, feed_ms=45, jitter_ms=5, lost="1000", afe_stall="10:20")
        for p in FIXED:
            self.assertGreaterEqual(r[p]["max_nofeed_ms"], 9900, (p, r[p]))
            self.assertEqual(r[p]["storm_windows"], 0, (p, r[p]))
            self.assertGreater(r[p]["fed_frac"], 0.65, (p, r[p]))
        self.assertGreater(r["EPWT40"]["recovery_timeouts"], 50, r["EPWT40"])
        self.assertEqual(r["E"].get("recovery_timeouts"), 0)

    def test_ingress_stop_while_waiting_is_bounded(self):
        r = self.matrix(duration_s=20, feed_ms=45, lost="1000", afe_stall="10:20", stop="12")
        for p, x in r.items():
            self.assertEqual(x["exited_in_run"], 1, (p, x))
            self.assertLessEqual(x["stop_latency_ms"], 10, (p, x))

    # ---- counters and wrap-around
    def test_sequence_epoch_and_clock_wraparound(self):
        r = self.matrix(("legacy", "EW", "EPWT40"), duration_s=20, feed_ms=62, jitter_ms=6,
                        seq0=2 ** 32 - 300, lost="290-292,310", t0_s=2 ** 40 / 1e6)
        for p, x in r.items():
            self.assertEqual(x["gaps"], 2, (p, x))  # the wrap itself is continuous
        for p in ("EW", "EPWT40"):
            x = self.run_sim(p, duration_s=20, feed_ms=62, jitter_ms=6, epoch0=2 ** 32 - 2,
                             lost="100,300,500,700")
            self.assertEqual((x["p4_episodes"], x["recoveries"]), (4, 4), (p, x))
            self.assertEqual(x["rst_ok"], x["rst_req"], (p, x))

    # ---- policy comparison on a field-like load (reported, with acceptance bounds)
    def test_policy_comparison_field_like(self):
        rows = {}
        for p in POLICIES:
            runs = [self.run_sim(p, duration_s=120, feed_ms=mean, ar=0.9, ar_sd_ms=2.6, turns="30:10:48", seed=s)
                    for mean in (58, 62) for s in (1, 2)]
            rows[p] = {k: round(sum(r[k] for r in runs) / len(runs), 4)
                       for k in ("fed_frac", "fed_ge60_frac", "storm_windows", "max_nofeed_ms", "resets")}
        print("\nP4 field-like comparison (120 s x {58,62} ms x 2 seeds):")
        for p, x in rows.items():
            print(f"  {p:7} {x}")
        self.assertGreater(rows["legacy"]["storm_windows"], 0)
        for p in FIXED:
            self.assertEqual(rows[p]["storm_windows"], 0, (p, rows[p]))
            self.assertGreater(rows[p]["fed_frac"], 0.97, (p, rows[p]))
            self.assertLess(rows[p]["max_nofeed_ms"], 200, (p, rows[p]))
        for p in ("EPWT40", "EPWT60"):
            self.assertLess(rows[p]["fed_ge60_frac"], rows["EW"]["fed_ge60_frac"], rows)


class RecoveryContractTests(unittest.TestCase):
    def test_flags_are_experimental_off_by_default_and_scoped_to_the_p4_variant(self):
        k = KCONFIG.read_text()
        for name, default in (("SPUC_AFE_RECOVERY_EPISODE", "n"), ("SPUC_AFE_RECOVERY_NOTIFY", "n"),
                              ("SPUC_AFE_RECOVERY_PURGE_MS", "0"), ("SPUC_AFE_RECOVERY_TIMEOUT_MS", "0")):
            block = k[k.index(f"config {name}\n"):].split("\nconfig ", 1)[0]
            self.assertIn(f"default {default}\n", block, name)
        builds = {b["name"]: b["sdkconfig_append"] for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        for name, opts in builds.items():
            has = any("AFE_RECOVERY" in o for o in opts)
            self.assertEqual(has, name in (VARIANT_P4, VARIANT_P4_BI), name)
        p4 = builds[VARIANT_P4]
        base = builds["spuc-s3-n16r8-dualmic-st7789-expressions-2"]
        # P4 adds only its recovery options and the Tmr Svc stack (2048 -> 3072 B, measured
        # high-water mark 48 B in the first P4 trial; see docs/esp32s3-voice-p4-afe-recovery.md).
        self.assertEqual([o for o in p4 if "AFE_RECOVERY" not in o and "TIMER_TASK_STACK" not in o], base)
        self.assertEqual([o for o in p4 if "TIMER_TASK_STACK" in o], ["CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH=3072"])
        for name, opts in builds.items():
            self.assertEqual(any("TIMER_TASK_STACK" in o for o in opts), name in (VARIANT_P4, VARIANT_P4_BI), name)
        self.assertEqual(builds[VARIANT_P4_BI], p4 + ["CONFIG_SPUC_BARGEIN_DIAG=y"])
        self.assertEqual(sorted(o for o in p4 if "AFE_RECOVERY" in o),
                         ["CONFIG_SPUC_AFE_RECOVERY_EPISODE=y", "CONFIG_SPUC_AFE_RECOVERY_NOTIFY=y",
                          "CONFIG_SPUC_AFE_RECOVERY_PURGE_MS=60", "CONFIG_SPUC_AFE_RECOVERY_TIMEOUT_MS=100"])

    def test_ordering_and_no_blocking_or_logging_in_the_ingress(self):
        src = ENGINE.read_text()
        reset = method(src, "void AfeAudioEngine::ApplyPendingReset()")
        self.assertLess(reset.index("reset_pending_.exchange(false)"), reset.index("reset_epochs_.Requested()"))
        self.assertLess(reset.index("afe_iface_->reset_buffer"), reset.index("reset_epochs_.MarkServed"))
        self.assertLess(reset.index("fetch_credits_.Reset()"), reset.index("reset_epochs_.MarkServed"))
        self.assertLess(reset.index("reset_epochs_.MarkServed"), reset.index("kIngressWake"))
        ingress = method(src, "void AfeAudioEngine::IngressTask()")
        self.assertNotIn("ESP_LOG", ingress)
        self.assertIn("xEventGroupWaitBits(event_group_, kIngressWake, pdTRUE, pdFALSE, 1);", ingress)
        self.assertLess(ingress.index("reset_epochs_.Request()"), ingress.index("reset_pending_ = true;"))
        for a, b in re.findall(r"portENTER_CRITICAL\(&ingress_lock_\);(.*?)portEXIT_CRITICAL\(&ingress_lock_\);()",
                               ingress + reset, re.S):
            self.assertIsNone(re.search(r"vTaskDelay|WaitBits|NotifyTake|ESP_LOG|lock_guard|unique_lock", a), a)
        processing = method(src, "void AfeAudioEngine::ProcessingTask()")
        self.assertRegex(processing, r"ApplyAfeControls\(\);\n#if CONFIG_SPUC_AFE_RECOVERY_NOTIFY\n\s+xEventGroupSetBits\(event_group_, kIngressWake\);")
        # every P4 addition is behind its flag: removing the guarded blocks leaves no P4 symbol
        stripped = strip_guarded(src + HEADER.read_text(), "CONFIG_SPUC_AFE_RECOVERY_")
        self.assertNotRegex(stripped, r"reset_epochs_|kIngressWake|Purge\(|g_recovery")
        # The P4 counters stay out of AudioIngressDiagnostics and of the existing "Tmr Svc"
        # reporter (DualMicI2sAudioCodec::LogDiagnostics): its stack use must not grow.
        self.assertNotIn("AFE_RECOVERY", (ROOT / "main/audio/input_metadata.h").read_text())
        self.assertNotIn("AFE_RECOVERY", (BOARD / "dual_mic_i2s_audio_codec.cc").read_text())
        report = (BOARD / "diag_2k2_report.cc").read_text()
        self.assertIn('Begin("p4");', report)
        self.assertIn("usStackHighWaterMark", report)


if __name__ == "__main__":
    unittest.main()
