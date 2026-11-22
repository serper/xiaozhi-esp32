"""2K.6c-diag (CONFIG_SPUC_DIAG_2K6 [+ _KERNEL_HOOKS]): capture model, recorder concurrency,
reset origin, offline classifier and source contracts.

The device side is a diagnostic profile; what can be proved on the host is that
  - each capture is dumped exactly once through ARMED -> POSTROLL -> FROZEN -> DUMPING -> DONE
    and nothing is printed after the budget (regression of the 2K.6 re-dump observed at
    553, 584 and 609 s), with pre-trigger history and a bounded post-roll (C++ model);
  - only resets whose oldest request came from a close from Speaking can trigger; wake-word
    opens, Connecting / server-hello timeouts and Listening -> Speaking are excluded, with the
    origin decided at the request (C++ model);
  - the analyzer infers audio_afe's state only from kernel facts, and the three openings of
    the 2K.6 session classify as internal waits, not CPU starvation (real dumps);
  - the Recorder (the only code taking the capture lock) is free of data races and lock-order
    inversions against an emulated kernel lock, under ThreadSanitizer, with hook, task, "ISR"
    and dumper threads, saturation and budget exhaustion;
  - stage 1 (no kernel hooks) never derives a scheduler state; it reports code regions;
  - the 2K.6b hooks (suspend/resume, queue send/peek, delay-until) are gone and the 2K.6 hook
    set only exists with CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS;
  - everything is flag-scoped, the hooks only use IRAM/DRAM, the ring lives in internal RAM
    and no priority, affinity or stack placement is changed.
"""
import importlib.util
import json
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
MODEL = ROOT / "main/audio/diag_2k6.h"
HOOKS = ROOT / "main/audio/diag_2k6_kernel_hooks.h"
TRACE = BOARD / "diag_2k6_trace.cc"
FIXTURE = ROOT / "scripts/tests/fixtures/d2k6_session_opens.log"
VARIANT = "spuc-s3-n16r8-dualmic-st7789-2k6d-diag"
VARIANT_SCHED = "spuc-s3-n16r8-dualmic-st7789-2k6d-sched-diag"
REMOVED_2K6B = ("traceTASK_SUSPEND", "traceTASK_RESUME", "traceTASK_RESUME_FROM_ISR",
                "traceBLOCKING_ON_QUEUE_SEND", "traceBLOCKING_ON_QUEUE_PEEK",
                "traceTASK_DELAY_UNTIL")
BASE = "spuc-s3-n16r8-dualmic-st7789-2k5-lvgl-content"

spec = importlib.util.spec_from_file_location("d2k6", ROOT / "scripts/d2k6_analyze.py")
d2k6 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(d2k6)

TCB = {"audio_afe": 0x3fc90000, "afe_ingress": 0x3fc90100, "taskLVGL": 0x3fc90200,
       "main": 0x3fc90300, "IDLE1": 0x3fc90400, "IDLE0": 0x3fc90500, "wifi": 0x3fc90600,
       "audio_input": 0x3fc90700}
IDS = {"audio_afe": 0, "afe_ingress": 1, "taskLVGL": 2, "main": 3, "audio_input": 4,
       "IDLE0": 7, "IDLE1": 8, "wifi": 10}
BASEP = {"audio_afe": 3, "afe_ingress": 3, "taskLVGL": 1, "main": 10, "IDLE1": 0, "IDLE0": 0,
         "wifi": 23, "audio_input": 8}


class Dump:
    def __init__(self, anchor=None, kernel=None, reason=None):
        self.lines, self.n, self.anchor, self.kernel, self.reason = [], 0, anchor, kernel, reason

    def ev(self, t, kind, task, core=1, aux=0, obj=None):
        k = d2k6.K[kind]
        if obj is None:
            obj = TCB.get(task, 0) if kind in ("switch", "inherit", "disinherit") else 0
        tid = IDS.get(task, 255) if task else 255
        self.lines.append(f"I (1) D2K6: ev {self.n} t={t} k={k} id={tid} c={core} a={aux} o={obj:08x}")
        self.n += 1

    def text(self):
        begin = "I (1) D2K6: dump begin n=0 overwritten=0 now_us=0"
        if self.kernel is not None:
            begin += f" kernel={self.kernel}"
        if self.reason is not None:
            begin += f" reason={self.reason}"
        if self.anchor:
            t, origin, state, latency = self.anchor
            begin += (f" dump=1/3 trigger_us=0 post=192/120000 anchor t={t} origin={origin} "
                      f"afe_state={state} occ=2 occ_prio=1 mask=02 latency={latency}")
        head = [begin]
        for name, h in TCB.items():
            head.append(f"I (1) D2K6: task h={h:08x} id={IDS[name]} name={name} base={BASEP[name]} "
                        f"eff={BASEP[name]} core={1 if name in ('audio_afe', 'taskLVGL', 'IDLE1') else 0} hwm=1000")
        return "\n".join(head + self.lines + ["I (1) D2K6: dump end"])


def stall(kind):
    """A 300 ms AFE reset stall at t=1_000_000..1_300_000 (afe on core 1), per hypothesis."""
    d = Dump()
    t0, t1 = 1_000_000, 1_300_000
    d.ev(t0 - 20000, "switch", "audio_afe", core=1, aux=3)
    d.ev(t0, "req", None, core=0)
    d.ev(t0 + 1000, "busy", "audio_afe")
    if kind == "A-PI":
        d.ev(t0 + 2000, "inherit", "taskLVGL", core=1, aux=10)   # main waits for LVGL
        d.ev(t0 + 2100, "switch", "taskLVGL", core=1, aux=10)    # LVGL runs boosted
        d.ev(t0 + 3000, "ready", "audio_afe")
        d.ev(t0 + 12000, "tfail", "main", core=2, aux=0, obj=0x3fcaaaaa)  # main gives up
        d.ev(t1 - 10, "disinherit", "taskLVGL", core=1, aux=1)
        d.ev(t1, "switch", "audio_afe", core=1, aux=3)
    elif kind == "A":
        d.ev(t0 + 2000, "switch", "wifi", core=1, aux=23)
        d.ev(t0 + 3000, "ready", "audio_afe")
        d.ev(t1, "switch", "audio_afe", core=1, aux=3)
    elif kind == "B":
        for t in range(t0 + 5000, t1, 20000):   # runs, but no reset attempt at all
            d.ev(t, "switch", "audio_afe", core=1, aux=3)
    elif kind == "C":
        d.ev(t0 + 2000, "bq", "audio_afe", obj=0x3fcbbbbb)
        d.ev(t0 + 2100, "switch", "IDLE1", core=1, aux=0)
        d.ev(t1 - 100, "ready", "audio_afe")
        d.ev(t1, "switch", "audio_afe", core=1, aux=3)
    elif kind == "D":
        d.ev(t0 + 2000, "beg", "audio_afe", aux=8, obj=0x3fcccccc)
        d.ev(t0 + 2100, "switch", "IDLE1", core=1, aux=0)
        d.ev(t1 - 100, "ready", "audio_afe")
        d.ev(t1, "switch", "audio_afe", core=1, aux=3)
    d.ev(t1 + 10, "served", "audio_afe", obj=t1 + 10 - t0)
    d.ev(t1 + 20, "trigger", "audio_afe", obj=t1 + 10 - t0)
    return d.text()


def no_history(first):
    """Ring that starts inside the stall with no audio_afe event before `first`."""
    d = Dump()
    t0, t1 = 1_000_000, 1_300_000
    d.ev(t0 + 50_000, "switch", "IDLE1", core=1)      # window starts 50 ms into the stall
    d.ev(t0 + 60_000, "switch", "taskLVGL", core=1, aux=1)
    if first == "ready":
        d.ev(t1 - 200, "ready", "audio_afe", core=0)  # woken from core 0
    elif first == "resume":
        d.ev(t1 - 210, "resume", "audio_afe", core=0)
        d.ev(t1 - 200, "ready", "audio_afe", core=0)
    elif first == "requeue":
        d.ev(t1 - 210, "inherit", "audio_afe", core=1, aux=5)
        d.ev(t1 - 200, "ready", "audio_afe", core=0)
    d.ev(t1, "switch", "audio_afe", core=1, aux=3)
    d.ev(t1 + 10, "served", "audio_afe", obj=t1 + 10 - t0)
    d.ev(t1 + 20, "trigger", "audio_afe", obj=t1 + 10 - t0)
    return d


class AnalyzerTests(unittest.TestCase):
    def test_each_hypothesis_has_a_distinct_signature(self):
        for kind, expected, cls in (("A-PI", "A-PI", "cpu-starvation"), ("A", "A", "cpu-starvation"),
                                    ("B", "B", "running-no-progress"), ("C", "C", "internal-wait"),
                                    ("D", "D", "internal-wait")):
            captures = d2k6.parse(stall(kind))
            self.assertEqual(len(captures), 1, kind)
            r = d2k6.analyze(captures[0])
            self.assertEqual(r["result"], expected, (kind, json.dumps(r)))
            self.assertEqual(r["class"], cls, kind)
            self.assertEqual(r["stall_us"], 300010, kind)
            self.assertEqual(r["afe_core"], 1, kind)

    def test_pi_signature_reports_the_boost_and_its_end(self):
        r = d2k6.analyze(d2k6.parse(stall("A-PI"))[0])
        self.assertEqual(r["lvgl_prio_max_in_stall"], 10)
        self.assertEqual(r["lvgl_inherit_events"], 1)
        self.assertEqual(r["lvgl_disinherit_at_us"], [300000 - 10])  # boost ends with the stall
        self.assertEqual(r["occupants_while_ready"][0]["task"], "taskLVGL")

    def test_no_events_alone_is_unknown_not_ready(self):
        # Neither the absence of events nor a pending reset make audio_afe Ready.
        d = no_history("none")
        r = d2k6.analyze(d2k6.parse(d.text())[0])
        self.assertEqual(r["result"], "unknown", r)
        self.assertEqual(r["class"], "undetermined")
        self.assertNotIn("ready", {k for k, v in r["shares"].items() if v > 0.01})
        self.assertGreater(r["uncovered_us"], 0)

    def test_unblock_without_resume_proves_a_wait(self):
        r = d2k6.analyze(d2k6.parse(no_history("ready").text())[0])
        self.assertEqual(r["result"], "wait", r)
        self.assertEqual(r["class"], "internal-wait")
        self.assertGreater(r["shares"]["blocked:inferred"], 0.99)

    def test_resume_means_suspended_and_requeue_means_ready(self):
        r = d2k6.analyze(d2k6.parse(no_history("resume").text())[0])
        self.assertEqual(r["result"], "suspended", r)
        r = d2k6.analyze(d2k6.parse(no_history("requeue").text())[0])
        self.assertEqual(r["result"], "A-anomaly", r)  # ready while LVGL (prio 1) runs
        self.assertEqual(r["class"], "cpu-starvation")

    def test_anchor_state_decides_from_the_request(self):
        t0 = 1_000_000
        d = Dump(anchor=(t0, "close", 1, 300010))   # eTaskGetState = Ready at the request
        d.ev(t0 - 10, "switch", "IDLE0", core=0)
        d.ev(t0 + 2000, "switch", "taskLVGL", core=1, aux=10)
        d.ev(t0 + 300_000, "switch", "audio_afe", core=1, aux=3)
        d.ev(t0 + 300_010, "served", "audio_afe", obj=300010, aux=1)
        d.ev(t0 + 300_020, "trigger", "audio_afe", obj=300010, aux=1)
        r = d2k6.analyze(d2k6.parse(d.text())[0])
        self.assertEqual(r["origin"], "close")
        self.assertEqual(r["anchor_state"], "ready")
        self.assertEqual(r["result"], "A")
        self.assertEqual(r["coverage"], 1.0)
        self.assertEqual(r["confidence"], "high")

    def test_the_three_2k6_session_openings_are_internal_waits(self):
        results = d2k6.analyze_all(FIXTURE.read_text())
        self.assertEqual(len(results), 3)
        expect = [(442000, "medium"), (10022000, "low"), (379000, "high")]
        for r, (stall_us, confidence) in zip(results, expect):
            self.assertEqual(r["stall_us"], stall_us)
            self.assertEqual(r["result"], "wait", r)
            self.assertEqual(r["class"], "internal-wait", r)
            self.assertEqual(r["confidence"], confidence, r)
            self.assertGreater(r["shares"]["blocked:inferred"], 0.99, r)
            self.assertLess(r["shares"].get("ready", 0), 0.01, r)   # not CPU starvation
            self.assertEqual(r["afe_core"], 1)
            self.assertEqual(r["lvgl_prio_max_in_stall"], 1)        # no boosted LVGL
            self.assertEqual(r["origin"], "unrecorded (2K.6)")

    def test_byte_identical_redumps_are_duplicates(self):
        text = FIXTURE.read_text()
        lines = text.splitlines()
        begin = max(i for i, l in enumerate(lines) if "D2K6: dump begin" in l)
        redump = "\n".join(lines[begin:])             # third capture printed again
        partial = "\n".join(lines[begin:begin + 200])  # stopped while re-dumping
        results = d2k6.analyze_all(text + "\n" + redump + "\n" + redump + "\n" + partial)
        self.assertEqual([r["result"] for r in results],
                         ["wait", "wait", "wait", "duplicate", "duplicate", "duplicate"])
        self.assertEqual({r.get("duplicate_of") for r in results[3:]}, {2})
        self.assertTrue(results[5]["incomplete_dump"])

    def stage1(self, regions):
        """2K.6c stage 1 dump: only task-context probes, a 300 ms close stall."""
        d = Dump(anchor=(1_000_000, "close", 2, 300010), kernel=0)
        t0 = 1_000_000
        d.ev(t0 - 40_000, "await0", "audio_afe")
        d.ev(t0 - 39_000, "loop", "audio_afe")
        d.ev(t0 - 1000, "refr0", "taskLVGL")
        d.ev(t0, "req", None, core=0, aux=1)
        for t, kind in regions:
            d.ev(t0 + t, kind, "audio_afe")
        d.ev(t0 + 250_000, "refr1", "taskLVGL")
        d.ev(t0 + 300_010, "served", "audio_afe", obj=300010, aux=1)
        d.ev(t0 + 300_020, "trigger", "audio_afe", obj=300010, aux=1)
        return d2k6.analyze(d2k6.parse(d.text())[0])

    def test_stage1_reports_regions_and_never_a_scheduler_state(self):
        r = self.stage1([(1000, "fetch0"), (290_000, "fetch1"), (290_100, "busy"), (300_000, "loop")])
        self.assertEqual(r["kernel"], 0)
        self.assertEqual(r["result"], "region:fetch", r)
        self.assertEqual(r["class"], "sched-unknown")
        self.assertEqual(set(r["shares"]), {"unknown"})        # no Ready/Blocked/Running
        self.assertGreater(r["regions"]["fetch"], 0.95)
        self.assertEqual(r["last_afe_marker_us"], 300_000)
        self.assertEqual(r["lvgl_refreshes"], [{"start_us": -1000, "dur_us": 251_000}])
        self.assertEqual(r["busy_retries_us"], [290_100])
        self.assertEqual(r["anchor_state"], "blocked:inferred")  # eTaskGetState, reported only
        r = self.stage1([(1000, "cwait0"), (299_000, "cwait1")])
        self.assertEqual(r["result"], "region:credit-wait", r)
        r = self.stage1([(1000, "fetch0"), (100_000, "fetch1"), (100_100, "cwait0"),
                         (250_000, "cwait1"), (250_100, "fetch0"), (299_000, "fetch1")])
        self.assertEqual(r["result"], "region:mixed", r)

    def episode_837(self, reason):
        """The 2K.6c stage 1 close at 837.9 s (esp_timer µs), as a 2K.6d stage 1 dump."""
        t0 = 837_906_000                                   # close request (rlat 138 ms)
        trig = t0 + 141_000 if reason == "drop" else t0 + 138_000
        d = Dump(anchor=(t0, "close", 2, 138000), kernel=0, reason=reason)
        d.ev(t0 - 2_500_000, "loop", "audio_afe")           # pre-request context
        d.ev(t0 - 47_000, "fetch0", "audio_afe")
        d.ev(t0 - 30_000, "fetch1", "audio_afe")
        d.ev(t0 - 29_000, "cwait0", "audio_afe")
        d.ev(t0 - 1, "state", None, core=6, aux=5)          # Speaking -> Listening
        d.ev(t0, "req", None, core=2, aux=1)
        d.ev(t0 + 17_000, "iwait0", "afe_ingress", core=0)
        d.ev(t0 + 138_000, "cwait1", "audio_afe")
        d.ev(t0 + 138_000, "loop", "audio_afe")
        d.ev(t0 + 138_000, "served", "audio_afe", obj=138000, aux=1)
        if reason == "latency":
            d.ev(trig, "trigger", "audio_afe", core=1, aux=1, obj=138000)
        d.ev(t0 + 141_000, "mmrdrop", "audio_input", core=0, aux=1, obj=12)
        if reason == "drop":
            d.ev(trig, "trigger", "audio_input", core=2, aux=1, obj=138000)
        d.ev(t0 + 144_000, "iwait1", "afe_ingress", core=0, aux=1, obj=127_000)
        d.ev(t0 + 151_000, "refr0", "taskLVGL")
        d.ev(t0 + 200_000, "fetch0", "audio_afe")
        d.ev(t0 + 230_000, "fetch1", "audio_afe")
        d.ev(t0 + 464_000, "refr1", "taskLVGL")
        return d2k6.analyze(d2k6.parse(d.text())[0])

    def test_2k6d_both_triggers_describe_the_same_episode(self):
        for reason in ("latency", "drop"):
            r = self.episode_837(reason)
            self.assertEqual(r["trigger_reason"], reason)
            self.assertEqual(r["origin"], "close")
            self.assertEqual(r["stall_us"], 138_000, r)               # request -> serve
            self.assertTrue(r["served_in_ring"])
            self.assertEqual(r["mmr_drops"], [{"t_us": 141_000, "blocks": 1, "depth": 12}])
            self.assertEqual(r["ingress_waits"], [{"start_us": 17_000, "dur_us": 127_000, "reason": 1}])
            self.assertEqual(r["lvgl_refreshes"], [])                 # starts after the serve
            self.assertEqual(r["result"], "region:credit-wait", r)
            self.assertEqual(r["class"], "sched-unknown")
            self.assertEqual(set(r["shares"]), {"unknown"})           # never a scheduler state
            self.assertEqual(r["afe_marker_gap_max_us"], 138_000)
            self.assertGreaterEqual(r["pre_context_us"], 2_500_000)   # start of the stall kept
            self.assertEqual(r["confidence"], "low")                  # sched coverage, by design
            self.assertEqual(r["region_coverage"], 1.0)

    def test_2k6d_drop_trigger_before_the_serve(self):
        t0 = 1_000_000
        d = Dump(anchor=(t0, "close", 2, 90_000), kernel=0, reason="drop")
        d.ev(t0 - 100_000, "fetch0", "audio_afe")
        d.ev(t0, "req", None, core=2, aux=1)
        d.ev(t0 + 90_000, "mmrdrop", "audio_input", core=0, aux=2, obj=12)
        d.ev(t0 + 90_010, "trigger", "audio_input", core=2, aux=1, obj=90_000)
        d.ev(t0 + 180_000, "fetch1", "audio_afe")
        d.ev(t0 + 181_000, "served", "audio_afe", obj=181_000, aux=1)   # inside the post-roll
        r = d2k6.analyze(d2k6.parse(d.text())[0])
        self.assertEqual(r["stall_us"], 181_000)
        self.assertEqual(r["result"], "region:fetch")
        d2 = Dump(anchor=(t0, "close", 2, 90_000), kernel=0, reason="drop")
        d2.ev(t0 - 100_000, "fetch0", "audio_afe")
        d2.ev(t0, "req", None, core=2, aux=1)
        d2.ev(t0 + 90_000, "mmrdrop", "audio_input", core=0, aux=2, obj=12)
        d2.ev(t0 + 90_010, "trigger", "audio_input", core=2, aux=1, obj=90_000)
        d2.ev(t0 + 120_000, "fetch1", "audio_afe")                      # serve beyond the ring
        r = d2k6.analyze(d2k6.parse(d2.text())[0])
        self.assertFalse(r["served_in_ring"])
        self.assertEqual(r["stall_us"], 120_000)

    def test_capture_without_trigger(self):
        d = Dump()
        d.ev(10, "switch", "audio_afe", aux=3)
        self.assertEqual(d2k6.analyze(d2k6.parse(d.text())[0])["result"], "no-trigger")

    def test_wraparound_of_the_32_bit_timestamps(self):
        d = Dump()
        base = (1 << 32) - 100_000
        d.ev(base, "switch", "audio_afe", core=1, aux=3)
        d.ev(base + 50_000, "req", None, core=0)
        d.ev(base + 51_000, "bq", "audio_afe", obj=0x3fcbbbbb)
        d.ev(base + 52_000, "switch", "IDLE1", core=1, aux=0)
        t1 = (base + 250_000) & 0xFFFFFFFF  # wrapped
        d.ev(t1, "switch", "audio_afe", core=1, aux=3)
        d.ev(t1 + 10, "served", "audio_afe", obj=200_000)
        d.ev(t1 + 20, "trigger", "audio_afe", obj=200_000)
        r = d2k6.analyze(d2k6.parse(d.text())[0])
        self.assertEqual(r["result"], "C")


MODEL_DRIVER = r'''
#include <cassert>
#include <cstdio>
#include "audio/diag_2k6.h"
#include "device_state.h"
using namespace diag2k6;
static_assert(state::kIdle == kDeviceStateIdle && state::kConnecting == kDeviceStateConnecting &&
              state::kListening == kDeviceStateListening && state::kSpeaking == kDeviceStateSpeaking);
static Event Ev(uint32_t t) { Event e; e.kind = kSwitchIn; e.t_us = t; return e; }

static void PhasesAndExactlyOnce() {
    Capture<16, 4, 1000000> c{3};
    c.Record(Ev(1));
    assert(c.Events().Size() == 0 && c.GetPhase() == Phase::kOff);  // not armed
    assert(!c.Trigger(1) && !c.BeginDump());
    c.Arm();
    assert(c.GetPhase() == Phase::kArmed && c.Recording());
    for (uint32_t i = 1; i <= 20; ++i) c.Record(Ev(i));
    assert(c.Events().Size() == 16 && c.Events().Overwritten() == 4);
    assert(c.Events().At(0).t_us == 5 && c.Events().At(15).t_us == 20);  // newest kept
    assert(!c.BeginDump());                       // armed: nothing to dump
    assert(c.Trigger(20) && !c.Trigger(21));      // one capture at a time
    for (uint32_t i = 21; i <= 30; ++i) c.Record(Ev(i));
    assert(c.GetPhase() == Phase::kFrozen && !c.Recording());
    assert(c.Events().At(15).t_us == 24);         // post-roll of exactly 4 events
    c.Record(Ev(99));
    assert(c.Events().At(15).t_us == 24);         // immutable once frozen
    assert(!c.Trigger(100));
    assert(c.BeginDump() && c.GetPhase() == Phase::kDumping);
    assert(!c.BeginDump());                       // exactly once
    c.Record(Ev(100));
    assert(c.Events().At(15).t_us == 24);         // immutable while dumping
    c.EndDump();
    assert(c.GetPhase() == Phase::kDone && c.Dumps() == 1 && !c.BeginDump() && !c.Recording());
    c.Advance();
    assert(c.GetPhase() == Phase::kArmed && c.Events().Size() == 0);  // new capture, ring cleared
    c.Record(Ev(7));
    assert(c.Events().Size() == 1 && c.Events().At(0).t_us == 7);
}

static void PostRollByTime() {
    Capture<64, 32, 120000> c{1};
    c.Arm();
    c.Record(Ev(1000));
    assert(c.Trigger(1000));
    c.Record(Ev(50000));
    assert(c.GetPhase() == Phase::kPostRoll);
    c.Record(Ev(121000));                         // 120 ms after the trigger
    assert(c.GetPhase() == Phase::kFrozen && c.Events().Size() == 3);
    Capture<64, 32, 120000> w{1};                 // 32-bit wrap of the timestamps
    w.Arm();
    assert(w.Trigger(0xFFFFFF00u));
    w.Record(Ev(0x00000010u));
    assert(w.GetPhase() == Phase::kPostRoll);
    w.Record(Ev(0x0001D500u));
    assert(w.GetPhase() == Phase::kFrozen);
}

// 2K.6 field regression: triggers at 126.9, 485.0 and 535.6 s with a budget of 3; the old
// dumper re-printed the third ring at 553.2, 584.2, 609.7 s ... until the capture stopped
// at 804.9 s. Poll every 100 ms like DumperTask; a dump takes ~15 s.
static void FieldRegressionNoRedump() {
    Capture<1024, 192, 120000> c{3};
    c.Arm();
    const uint32_t triggers_ms[] = {126900, 485000, 535600};
    unsigned next = 0, begins = 0;
    uint32_t dumping_until = 0, last_begin_ms = 0;
    for (uint32_t ms = 17000; ms <= 805000; ms += 100) {
        for (int k = 0; k < 4; ++k) c.Record(Ev(ms * 1000 + k));   // hooks keep firing
        if (next < 3 && ms >= triggers_ms[next] && c.Trigger(ms * 1000)) ++next;
        if (dumping_until && ms >= dumping_until) {
            c.EndDump();
            c.Advance();
            dumping_until = 0;
        }
        if (!dumping_until && c.BeginDump()) {
            ++begins;
            last_begin_ms = ms;
            dumping_until = ms + 15000;
        }
    }
    assert(next == 3);
    assert(begins == 3);                          // one dump per capture, never a repeat
    assert(last_begin_ms < 553000);               // nothing at 553 / 584 / 609 s
    assert(c.GetPhase() == Phase::kExhausted && !c.Recording() && c.Dumps() == 3);
    assert(!c.Trigger(900000000u) && !c.BeginDump());
    c.Advance();
    c.Arm();
    assert(c.GetPhase() == Phase::kExhausted);    // terminal
    Capture<16, 4, 1000> none{0};
    none.Arm();
    assert(none.GetPhase() == Phase::kExhausted && !none.Recording());
}

static void Origins() {
    using namespace state;
    SessionContext s;
    // Wake-word open: audio_afe requests the reset itself, still in Idle.
    s.OnTransition(kSpeaking, kIdle, 0);
    assert(s.Classify(true, 1000) == kOriginAfeSelf);
    // Idle -> Connecting -> Listening (open) and Connecting -> Idle (server hello timeout).
    s.OnTransition(kIdle, kConnecting, 10'000'000);
    assert(s.Classify(false, 10'000'001) == kOriginOpen);
    s.OnTransition(kConnecting, kListening, 10'200'000);
    assert(s.Classify(false, 10'200'001) == kOriginOpen);
    SessionContext h;
    h.OnTransition(kIdle, kConnecting, 0);
    h.OnTransition(kConnecting, kIdle, 10'000'000);
    assert(h.Classify(false, 10'000'500) == kOriginOpen);
    // Listening -> Speaking: start of a reply, not a close.
    s.OnTransition(kListening, kSpeaking, 20'000'000);
    assert(s.Classify(false, 20'000'100) == kOriginSpeakStart);
    // Speaking -> Listening: close; stays a close while the playback drains (deferred start).
    s.OnTransition(kSpeaking, kListening, 30'000'000);
    assert(s.Classify(false, 30'000'100) == kOriginClose);
    assert(s.Classify(false, 34'900'000) == kOriginClose);
    assert(s.Classify(false, 35'100'000) != kOriginClose);   // window expired
    // 2K.5 episode at 2023.4 s: Speaking -> Listening, then Listening -> Idle 40 ms later.
    SessionContext g;
    g.OnTransition(kListening, kSpeaking, 2'020'259'000);
    g.OnTransition(kSpeaking, kListening, 2'023'429'000);
    g.OnTransition(kListening, kIdle, 2'023'469'000);
    assert(g.Classify(false, 2'023'470'000) == kOriginClose);
    // ... but a wake-word open later in that Idle is never a close.
    assert(g.Classify(true, 2'024'000'000) == kOriginAfeSelf);
    g.OnTransition(kIdle, kConnecting, 2'024'100'000);
    assert(g.Classify(false, 2'024'100'100) == kOriginOpen);
    // A new turn ends the close context.
    SessionContext n;
    n.OnTransition(kSpeaking, kListening, 0);
    n.OnTransition(kListening, kSpeaking, 1000);
    assert(n.Classify(false, 2000) == kOriginSpeakStart);
}

static void PendingAndTrigger() {
    PendingReset p;
    Anchor close;
    close.t_us = 100;
    close.origin = kOriginClose;
    close.afe_state = kAfeReady;
    Anchor wake;
    wake.t_us = 200;
    wake.origin = kOriginAfeSelf;
    p.Request(close);
    p.Request(wake);                              // coalesced: the oldest decides
    Anchor a = p.Served();
    assert(a.valid && a.t_us == 100 && a.origin == kOriginClose && a.afe_state == kAfeReady);
    assert(a.mask == ((1u << kOriginClose) | (1u << kOriginAfeSelf)));
    assert(!p.Served().valid);
    assert(ShouldTrigger(a, 150000, 150000) && !ShouldTrigger(a, 149999, 150000));
    p.Request(wake);
    p.Request(close);
    a = p.Served();
    assert(a.origin == kOriginAfeSelf && !ShouldTrigger(a, 442000, 150000));  // 2K.6 dump 1
    Anchor open;
    open.origin = kOriginOpen;
    open.valid = true;
    assert(!ShouldTrigger(open, 10022000, 150000));                          // 2K.6 dump 2
    Anchor invalid;
    invalid.origin = kOriginClose;
    assert(!ShouldTrigger(invalid, 400000, 150000));
}

static void Filters() {
    assert(KeepSwitch(kAfe, 0, 1) && KeepSwitch(kLvgl, 0, 1) && KeepSwitch(kMain, 0, 1));
    assert(KeepSwitch(kOther, 1, 1) && KeepSwitch(kWifi, 1, 1) && KeepSwitch(kIdle1, 1, 1));
    assert(!KeepSwitch(kOther, 0, 1) && !KeepSwitch(kWifi, 0, 1) && !KeepSwitch(kIdle0, 0, 1));
    assert(KeepSwitch(kWifi, 0, -1));             // afe core not known yet: keep all
    assert(KeepInherit(kLvgl) && KeepInherit(kAfe) && !KeepInherit(kOther) && !KeepInherit(kWifi));
    assert(StateTracked(kAfe) && !StateTracked(kOpus));
}

// Adverse orderings the adapter could produce (dumper vs probes vs triggers).
static void AdverseInterleavings() {
    Capture<8, 2, 1000000> c{2};
    c.EndDump();
    c.Advance();                                  // no-ops outside DUMPING / DONE
    assert(c.GetPhase() == Phase::kOff);
    c.Arm();
    c.Arm();                                      // idempotent
    assert(c.GetPhase() == Phase::kArmed);
    assert(c.Trigger(1));
    assert(!c.Trigger(2));                        // trigger during POSTROLL rejected
    assert(!c.BeginDump());                       // not frozen yet
    c.Record(Ev(3));
    c.Record(Ev(4));
    assert(c.GetPhase() == Phase::kFrozen);
    assert(!c.Trigger(5));                        // trigger while FROZEN rejected
    c.Advance();                                  // DONE expected: no-op
    assert(c.GetPhase() == Phase::kFrozen);
    assert(c.BeginDump());
    assert(!c.Trigger(6));                        // trigger while DUMPING rejected
    c.Advance();                                  // still DUMPING: no-op
    assert(c.GetPhase() == Phase::kDumping);
    c.EndDump();
    c.EndDump();                                  // counted once
    assert(c.Dumps() == 1);
    c.Advance();
    assert(c.GetPhase() == Phase::kArmed && c.Events().Size() == 0);
    // Saturation with nothing but overwrites, then the last capture of the budget.
    for (uint32_t i = 0; i < 100000; ++i) c.Record(Ev(i));
    assert(c.Events().Size() == 8 && c.Events().Overwritten() == 100000 - 8);
    assert(c.Trigger(100000));
    c.Record(Ev(100001));
    c.Record(Ev(100002));
    assert(c.BeginDump());
    c.EndDump();
    c.Advance();
    assert(c.GetPhase() == Phase::kExhausted && c.Dumps() == 2 && c.Events().Size() == 0);
}

struct NoLock {
    void Enter() {}
    void Exit() {}
};

// Boot ordering: probes run before the reporter arms the recorder (Poll) and after the budget.
static void RecorderBootAndExhaustion() {
    Recorder<Capture<8, 2, 1000000>, NoLock> r{1};
    assert(!r.Recording());
    r.Put(Ev(1));                                 // before Arm(): nothing stored
    assert(r.Snap().fill == 0 && r.Snap().phase == Phase::kOff);
    assert(!r.Trigger(1));
    r.Arm();
    assert(r.Recording());
    r.Put(Ev(2));
    assert(r.Trigger(2));
    r.Put(Ev(3));
    r.Put(Ev(4));
    assert(!r.Recording() && r.Snap().phase == Phase::kFrozen);
    int prints = 0;
    auto print = [&](const Ring<8>& ring, uint32_t trigger_us, uint32_t dumps) {
        assert(ring.Size() == 3 && trigger_us == 2 && dumps == 0);
        ++prints;
    };
    assert(r.DumpIfFrozen(print));
    for (int i = 0; i < 1000; ++i) assert(!r.DumpIfFrozen(print));  // never again
    assert(prints == 1 && !r.Recording() && r.Snap().phase == Phase::kExhausted);
    r.Put(Ev(5));
    assert(r.Snap().fill == 0);
}

// 2K.6d triggers: 100 ms threshold, drop window, one capture per episode whatever comes first.
static void DropAndLatencyTriggers() {
    using namespace state;
    Anchor close;
    close.valid = true;
    close.origin = kOriginClose;
    close.t_us = 837906;
    assert(ShouldTrigger(close, 138000, 100000) && !ShouldTrigger(close, 99999, 100000));
    Anchor wake = close;
    wake.origin = kOriginAfeSelf;
    assert(!ShouldTrigger(wake, 356000, 100000));            // openings stay excluded
    Anchor none;
    // pending close reset: always in the close
    assert(DropInClose(close, -1, 5'000'000'000));
    // served already: inside the window after the close transition only
    assert(DropInClose(none, 837'906'000, 838'047'000));     // 2K.6c: 141 ms after the close
    assert(DropInClose(none, 0, kDropWindowUs));
    assert(!DropInClose(none, 0, kDropWindowUs + 1));
    assert(!DropInClose(none, -1, 1000));                    // no close context (Idle, opening)
    assert(!DropInClose(wake, -1, 1000));                    // pending opening reset
    assert(!DropInClose(none, 2000, 1000));                  // clock before the close: no
    SessionContext s;
    s.OnTransition(kSpeaking, kListening, 100);
    assert(s.CloseSinceUs() == 100);
    s.OnTransition(kListening, kSpeaking, 200);
    assert(s.CloseSinceUs() == -1);                          // new turn ends the window
    // One capture per episode: latency trigger then drop, drop then latency, same instant.
    for (int order = 0; order < 3; ++order) {
        Recorder<Capture<64, 8, 120000>, NoLock> r{3};
        r.Arm();
        const bool first = r.Trigger(1000);
        const bool second = r.Trigger(order == 2 ? 1000 : 1003);
        assert(first && !second);
        for (uint32_t t = 1001; t < 1100; ++t) r.Put(Ev(t));
        assert(r.Snap().phase == Phase::kFrozen && !r.Trigger(2000));  // frozen until dumped
        int prints = 0;
        assert(r.DumpIfFrozen([&](const Ring<64>&, uint32_t, uint32_t) { ++prints; }));
        assert(prints == 1 && r.Snap().phase == Phase::kArmed && r.Snap().dumps == 1);
    }
}

// Replay of the 2K.6c stage 1 session with the 2K.6d rules (120 ms, drop trigger, 2 s window).
// Times are esp_timer ms (D2K2), closes are the Speaking->Listening resets of closes.json.
static void ReplayStage1Session() {
    using namespace state;
    constexpr uint32_t kThreshold = 120000;
    struct Close { uint32_t t_ms, rlat_us; };
    const Close closes[] = {{484880, 353000}, {503899, 67000}, {516289, 42000}, {524024, 26000},
                            {535832, 56000}, {548376, 102000}, {557986, 8000}, {567739, 15000},
                            {582662, 24000}, {593700, 51000}, {605241, 77000}, {612895, 51000},
                            {618649, 40000}, {630205, 34000}, {641269, 7000}, {682619, 37000},
                            {693058, 5000}, {701908, 13000}, {710800, 16000}, {718118, 71000},
                            {753039, 10000}, {768541, 32000}, {775546, 95000}, {816715, 111000},
                            {837906, 138000}, {845805, 14000}};
    // 484880 is the wake-word opening (origin afe) recorded in the same D2K2 window: not a close.
    Recorder<Capture<1024, 192, 120000>, NoLock> r{3};
    r.Arm();
    SessionContext s;
    int captures = 0, latency_triggers = 0, drop_triggers = 0;
    bool drop_in_capture = false;
    for (const auto& c : closes) {
        const int64_t t = int64_t(c.t_ms) * 1000;
        const bool opening = c.t_ms == 484880;
        if (!opening)
            s.OnTransition(kSpeaking, kListening, t);
        Anchor a;
        a.valid = true;
        a.t_us = uint32_t(t);
        a.origin = s.Classify(opening, t);
        assert(opening ? a.origin == kOriginAfeSelf : a.origin == kOriginClose);
        for (uint32_t k = 0; k < 40; ++k) r.Put(Ev(uint32_t(t) - 400000 + k * 10000));  // context
        const uint32_t served = uint32_t(t) + c.rlat_us;
        if (ShouldTrigger(a, c.rlat_us, kThreshold) && r.Trigger(served)) {
            ++latency_triggers;
            ++captures;
        }
        if (c.t_ms == 837906) {
            // the real drop: 838.047 s, 3 ms after the serve, no reset pending any more
            Anchor none;
            assert(DropInClose(none, s.CloseSinceUs(), 838047000));
            if (r.Trigger(838047000u)) {  // rejected: the latency trigger already fired
                ++drop_triggers;
                ++captures;
            }
            Event d;
            d.kind = kMmrDrop;
            d.t_us = 838047000u;
            r.Put(d);  // inside the post-roll of the latency capture
        }
        for (uint32_t k = 1; k <= 250; ++k) r.Put(Ev(served + k * 1000));  // post-roll traffic
        if (r.Snap().phase == Phase::kFrozen) {
            r.DumpIfFrozen([&](const Ring<1024>& ring, uint32_t trigger_us, uint32_t) {
                assert(trigger_us == 838044000u);  // the only capture: 837.906 + 138 ms
                for (size_t i = 0; i < ring.Size(); ++i)
                    drop_in_capture = drop_in_capture || ring.At(i).kind == kMmrDrop;
            });
        }
        s.OnTransition(kListening, kSpeaking, t + 2500000);  // next turn closes the window
        Anchor none;
        assert(!DropInClose(none, s.CloseSinceUs(), t + 2600000));
    }
    assert(captures == 1 && latency_triggers == 1 && drop_triggers == 0);  // 102/111 ms: none
    assert(drop_in_capture);                         // the drop is in the single capture
    assert(r.Snap().dumps == 1 && r.Snap().phase == Phase::kArmed);  // 2 of 3 left
    // 2398.94 s (121 ms) was a Listening->Speaking request: origin speak, never a close.
    SessionContext sp;
    sp.OnTransition(kListening, kSpeaking, 2398931000);
    Anchor speak;
    speak.valid = true;
    speak.origin = sp.Classify(false, 2398941000);
    assert(speak.origin == kOriginSpeakStart && !ShouldTrigger(speak, 121000, kThreshold));
    // Without the latency trigger (e.g. 115 ms) the drop alone captures the same episode.
    Recorder<Capture<1024, 192, 120000>, NoLock> r2{3};
    r2.Arm();
    Anchor c115;
    c115.valid = true;
    c115.origin = kOriginClose;
    assert(!ShouldTrigger(c115, 115000, kThreshold));
    Anchor none;
    assert(DropInClose(none, 837906000, 838024000) && r2.Trigger(838024000u));
}

int main() {
    ReplayStage1Session();
    DropAndLatencyTriggers();
    AdverseInterleavings();
    RecorderBootAndExhaustion();
    PhasesAndExactlyOnce();
    PostRollByTime();
    FieldRegressionNoRedump();
    Origins();
    PendingAndTrigger();
    Filters();
    std::puts("ok");
}
'''


@unittest.skipUnless(shutil.which("c++"), "requires native C++")
class CaptureModelTests(unittest.TestCase):
    def test_capture_phases_origins_filters_and_field_regression(self):
        d = Path(tempfile.mkdtemp())
        try:
            (d / "t.cc").write_text(MODEL_DRIVER)
            subprocess.run(["c++", "-std=c++23", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=undefined,address", "-I", str(ROOT / "main"),
                            str(d / "t.cc"), "-o", str(d / "t")], check=True)
            out = subprocess.run([str(d / "t")], capture_output=True, text=True, check=True)
            self.assertIn("ok", out.stdout)
        finally:
            shutil.rmtree(d, ignore_errors=True)


CONCURRENCY_DRIVER = r'''
// Recorder under contention: two "core" hook threads holding an emulated xKernelLock (as the
// kernel does around every trace macro), a task-context probe thread that also triggers, an
// "ISR" thread and the dumper. Checks: each capture is printed exactly once, the ring does not
// change while it is printed, nothing is recorded once EXHAUSTED, and (ThreadSanitizer) no
// data race and no lock-order inversion between the kernel lock and the recorder lock.
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>
#include "audio/diag_2k6.h"
using namespace diag2k6;
struct MutexLock {  // a real mutex so that TSan tracks lock order
    std::mutex m;
    void Enter() { m.lock(); }
    void Exit() { m.unlock(); }
};
struct SpinLock {
    std::atomic_flag f = ATOMIC_FLAG_INIT;
    void Enter() { while (f.test_and_set(std::memory_order_acquire)) {} }
    void Exit() { f.clear(std::memory_order_release); }
};
template <class Lock>
static void Run() {
    using C = Capture<256, 32, 1000000>;
    static Recorder<C, Lock> rec{3};
    std::mutex kernel_lock;
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> seq{0};
    auto ev = [&](uint8_t kind) {
        Event e;
        e.kind = kind;
        e.t_us = seq.fetch_add(1, std::memory_order_relaxed);
        return e;
    };
    std::vector<std::thread> t;
    for (int core = 0; core < 2; ++core)
        t.emplace_back([&] {
            while (!stop.load()) {
                std::lock_guard<std::mutex> k(kernel_lock);  // hook runs inside the kernel lock
                if (rec.Recording()) rec.Put(ev(kSwitchIn));
            }
        });
    t.emplace_back([&] {                                   // task-context probes + triggers
        uint32_t n = 0;
        while (!stop.load()) {
            if (rec.Recording()) rec.Put(ev(kAfeFetchEnter));
            if (++n % 5000 == 0) rec.Trigger(seq.load());
        }
    });
    t.emplace_back([&] {                                   // "ISR": no kernel lock
        while (!stop.load()) if (rec.Recording()) rec.Put(ev(kLvRefrStart));
    });
    t.emplace_back([&] {                                   // audio_input: MMR drops trigger too
        uint32_t n = 0;
        while (!stop.load()) {
            if (rec.Recording()) rec.Put(ev(kMmrDrop));
            if (++n % 4999 == 0) rec.Trigger(seq.load());
        }
    });
    int prints = 0;
    std::vector<uint32_t> firsts;
    rec.Arm();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (rec.Snap().phase != Phase::kExhausted && std::chrono::steady_clock::now() < deadline) {
        rec.DumpIfFrozen([&](const Ring<256>& ring, uint32_t, uint32_t dumps) {
            assert(int(dumps) == prints);
            uint64_t a = 0, b = 0;
            for (size_t i = 0; i < ring.Size(); ++i) a = a * 31 + ring.At(i).t_us;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));  // writers keep running
            for (size_t i = 0; i < ring.Size(); ++i) b = b * 31 + ring.At(i).t_us;
            assert(a == b && ring.Size() > 0);                          // immutable while printed
            firsts.push_back(ring.At(0).t_us);
            ++prints;
        });
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));      // probes after EXHAUSTED
    stop = true;
    for (auto& x : t) x.join();
    assert(prints == 3);
    assert(firsts[0] != firsts[1] && firsts[1] != firsts[2]);         // three distinct captures
    const auto s = rec.Snap();
    assert(s.phase == Phase::kExhausted && s.fill == 0 && s.dumps == 3 && !rec.Recording());
    assert(!rec.DumpIfFrozen([](const Ring<256>&, uint32_t, uint32_t) { assert(false); }));
}
// Latency (audio_afe) and drop (audio_input) triggers racing for the same episode: exactly one
// wins every round, the other is rejected, and the capture is dumped exactly once.
template <class Lock>
static void Race() {
    using C = Capture<64, 4, 1000000>;
    for (int round = 0; round < 300; ++round) {
        Recorder<C, Lock> rec{1};
        rec.Arm();
        std::atomic<int> go{0}, wins{0};
        auto shooter = [&](uint32_t t) {
            go.fetch_add(1);
            while (go.load() < 2) {}
            if (rec.Trigger(t)) wins.fetch_add(1);
            Event e;
            e.kind = kMmrDrop;
            e.t_us = t;
            for (int k = 0; k < 8; ++k) rec.Put(e);  // post-roll traffic from both sides
        };
        std::thread a(shooter, 1000u), b(shooter, 1001u);
        a.join();
        b.join();
        assert(wins.load() == 1);
        int prints = 0;
        rec.DumpIfFrozen([&](const Ring<64>&, uint32_t t, uint32_t) { assert(t == 1000u || t == 1001u); ++prints; });
        assert(prints == 1 && rec.Snap().phase == Phase::kExhausted);
    }
}
int main() {
#ifdef USE_SPIN
    Race<SpinLock>();
    Run<SpinLock>();
#else
    Race<MutexLock>();
    Run<MutexLock>();
#endif
    std::puts("ok");
}
'''


def _cxx_ok(flag):
    if not shutil.which("c++"):
        return False
    d = Path(tempfile.mkdtemp())
    try:
        (d / "t.cc").write_text("int main(){}")
        return subprocess.run(["c++", flag, str(d / "t.cc"), "-o", str(d / "t")],
                              capture_output=True).returncode == 0
    finally:
        shutil.rmtree(d, ignore_errors=True)


class RecorderConcurrencyTests(unittest.TestCase):
    def build_run(self, flags):
        d = Path(tempfile.mkdtemp())
        try:
            (d / "t.cc").write_text(CONCURRENCY_DRIVER)
            subprocess.run(["c++", "-std=c++23", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-pthread",
                            "-I", str(ROOT / "main"), *flags, str(d / "t.cc"), "-o", str(d / "t")],
                           check=True)
            out = subprocess.run([str(d / "t")], capture_output=True, text=True, timeout=120,
                                 env={"TSAN_OPTIONS": "halt_on_error=1 detect_deadlocks=1",
                                      "ASAN_OPTIONS": "detect_leaks=0"})
            self.assertEqual(out.returncode, 0, out.stderr[-4000:])
            self.assertIn("ok", out.stdout)
            self.assertNotIn("ThreadSanitizer", out.stderr)
        finally:
            shutil.rmtree(d, ignore_errors=True)

    @unittest.skipUnless(_cxx_ok("-fsanitize=thread"), "requires ThreadSanitizer")
    def test_tsan_mutex_lock_no_race_no_lock_order_inversion(self):
        self.build_run(["-fsanitize=thread"])

    @unittest.skipUnless(_cxx_ok("-fsanitize=address"), "requires AddressSanitizer")
    def test_asan_ubsan_spinlock(self):
        self.build_run(["-DUSE_SPIN", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"])


class ContractTests(unittest.TestCase):
    def test_kconfig_and_variant(self):
        text = (ROOT / "main/Kconfig.projbuild").read_text()
        block = text[text.index("config SPUC_DIAG_2K6\n"):]
        block = block[:block.index("\nconfig ")]
        self.assertIn("default n", block)
        self.assertIn("depends on SPUC_MAIN_LVGL_UI_CONTENT && SPUC_DIAG_2K2", block)
        self.assertIn("depends on !SPUC_SCHED_DIAGNOSTICS && !FREERTOS_SMP", block)
        ring = text[text.index("config SPUC_DIAG_2K6_RING_EVENTS\n"):]
        ring = ring[:ring.index("\nconfig ")]
        self.assertIn("range 256 1536", ring)
        self.assertIn("default 1024", ring)
        trig = text[text.index("config SPUC_DIAG_2K6_TRIGGER_MS\n"):]
        trig = trig[:trig.index("\nconfig ")]
        self.assertIn("default 120", trig)
        drop = text[text.index("config SPUC_DIAG_2K6_DROP_TRIGGER\n"):]
        drop = drop[:drop.index("\nconfig ")]
        self.assertIn("default y", drop)
        builds = {b["name"]: b["sdkconfig_append"]
                  for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        for gone in ("spuc-s3-n16r8-dualmic-st7789-2k6-diag", "spuc-s3-n16r8-dualmic-st7789-2k6b-diag"):
            self.assertNotIn(gone, builds)
        self.assertEqual(sorted(set(builds[VARIANT]) - set(builds[BASE])), ["CONFIG_SPUC_DIAG_2K6=y"])
        self.assertEqual(sorted(set(builds[VARIANT_SCHED]) - set(builds[BASE])),
                         ["CONFIG_SPUC_DIAG_2K6=y", "CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS=y"])
        for v in (VARIANT, VARIANT_SCHED):
            self.assertEqual(set(builds[BASE]) - set(builds[v]), set())
        for name, opts in builds.items():
            self.assertEqual("CONFIG_SPUC_DIAG_2K6=y" in opts, name in (VARIANT, VARIANT_SCHED), name)
            self.assertEqual("CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS=y" in opts, name == VARIANT_SCHED, name)
        hooks = text[text.index("config SPUC_DIAG_2K6_KERNEL_HOOKS\n"):]
        hooks = hooks[:hooks.index("\nconfig ")]
        self.assertIn("default n", hooks)
        self.assertIn("depends on SPUC_DIAG_2K6", hooks)

    def test_hooks_injected_only_with_the_flag(self):
        cmake = (ROOT / "main/CMakeLists.txt").read_text()
        self.assertNotIn("if(CONFIG_SPUC_DIAG_2K6)", cmake)
        block = cmake[cmake.index("if(CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS)"):]
        block = block[:block.index("endif()")]
        self.assertIn("diag_2k6_kernel_hooks.h", block)
        self.assertEqual(cmake.count("diag_2k6_kernel_hooks.h"), 1)
        hooks = HOOKS.read_text()
        self.assertIn("#if CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS && !defined(__ASSEMBLER__)", hooks)
        for macro in REMOVED_2K6B:
            self.assertNotIn("#define " + macro + "(", hooks)
        defined = sorted(re.findall(r"#define (trace\w+)\(", hooks))
        self.assertEqual(defined, sorted([
            "traceTASK_SWITCHED_IN", "traceMOVED_TASK_TO_READY_STATE", "traceBLOCKING_ON_QUEUE_RECEIVE",
            "traceEVENT_GROUP_WAIT_BITS_BLOCK", "traceTASK_DELAY", "traceTASK_NOTIFY_TAKE_BLOCK",
            "traceTASK_NOTIFY_WAIT_BLOCK", "traceTASK_PRIORITY_INHERIT", "traceTASK_PRIORITY_DISINHERIT",
            "traceQUEUE_RECEIVE_FAILED"]))  # exactly the 2K.6 set

    def test_probes_flag_scoped(self):
        for rel in ("main/audio/engines/afe_audio_engine.cc",
                    "main/display/lvgl_display/lvgl_display.cc",
                    "main/application.cc",
                    "main/boards/custom/spuc-s3-n16r8-dualmic-st7789/diag_2k2_report.cc"):
            text = (ROOT / rel).read_text()
            outside = re.sub(r"#if CONFIG_SPUC_DIAG_2K6\n.*?#endif", "", text, flags=re.S)
            self.assertNotIn("diag2k6", outside, rel)
            self.assertNotIn("diag_2k6", outside, rel)
        app = (ROOT / "main/application.cc").read_text()
        listener = app[app.index("state_machine_.AddStateChangeListener("):]
        listener = listener[:listener.index("});")]
        self.assertIn("diag2k6::OnDeviceState(", listener)
        self.assertNotIn("diag2k6", (ROOT / "main/device_state_machine.cc").read_text())
        self.assertTrue(TRACE.read_text().lstrip().startswith("// 2K.6d-diag adapter"))
        engine = (ROOT / "main/audio/engines/afe_audio_engine.cc").read_text()
        for kind in ("kAfeActiveWaitEnter", "kAfeCreditWaitEnter", "kAfeCreditWaitExit",
                     "kAfeFetchEnter", "kAfeFetchExit"):
            self.assertEqual(engine.count("diag2k6::AfeMark(diag2k6::" + kind + ")"), 1, kind)
        # The drop probe only runs on the existing drop branch; the ingress probes only while
        # the ingress is already waiting: no cost on a normal push / feed.
        self.assertIn("    if (diag_dropped)  // rare drop path only (DIAG_2K6 depends on DIAG_2K2)\n"
                      "        diag2k6::MmrDrop(diag_dropped, diag_depth);", engine)
        self.assertEqual(engine.count("diag2k6::MmrDrop("), 1)
        loop = engine[engine.index("bool diag6_waiting = false;"):]
        loop = loop[:loop.index("vTaskDelay(1);")]
        self.assertIn("while ((reset_pending_.load() || afe_control_dirty_.load())", loop)  # inside the wait
        self.assertIn("diag2k6::IngressWait(true);", loop)
        self.assertIn("if (diag6_waiting)\n            diag2k6::IngressWait(false,", engine)
        self.assertEqual(engine.count("diag2k6::IngressWait("), 2)
        self.assertIn("#if CONFIG_SPUC_DIAG_2K6\n", TRACE.read_text())

    def test_hooks_are_iram_and_ring_is_internal_ram(self):
        text = TRACE.read_text()
        for hook in ("spuc_k6_switch_in", "spuc_k6_ready", "spuc_k6_block", "spuc_k6_inherit",
                     "spuc_k6_disinherit", "spuc_k6_take_failed"):
            self.assertRegex(text, r'extern "C" IRAM_ATTR void ' + hook + r"\(")
        self.assertNotIn("spuc_k6_suspend", text)
        for helper in ("IdOf", "Put", "HookCost"):
            self.assertRegex(text, r"IRAM_ATTR inline \w+ " + helper + r"\(")
        self.assertIn("DRAM_ATTR RecorderT rec{", text)
        self.assertIn("DRAM_ATTR Aggregates agg;", text)
        self.assertIn("DIAG2K6_HOT void Enter() { portENTER_CRITICAL_SAFE(&mux); }", text)
        hooks = text[text.index("// ---- kernel hooks"):]
        self.assertTrue(text[:text.index("// ---- kernel hooks")].rstrip().endswith(
            "#if CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS"))
        for word in ("ESP_LOG", "malloc", "xTaskGetCurrentTaskHandle(", "printf", "new ",
                     "eTaskGetState", "uxTaskPriorityGet", "ctx_lock"):
            self.assertNotIn(word, hooks, word)
        model = MODEL.read_text()
        self.assertIn("DIAG2K6_HOT void Record", model)
        self.assertIn("DIAG2K6_HOT void Push", model)
        self.assertIn("DIAG2K6_HOT void Put", model)
        self.assertIn("DIAG2K6_HOT bool Recording", model)

    def test_dumper_prints_only_through_the_phase_machine(self):
        text = TRACE.read_text()
        dumper = text[text.index("void DumperTask"):text.index("}  // namespace\n")]
        self.assertIn("rec.DumpIfFrozen(PrintCapture)", dumper)
        self.assertIn("Phase::kExhausted", dumper)
        model = MODEL.read_text()
        dump = model[model.index("bool DumpIfFrozen"):]
        dump = dump[:dump.index("private:")]
        self.assertLess(dump.index("cap_.BeginDump()"), dump.index("print(cap_.Events()"))
        self.assertLess(dump.index("print(cap_.Events()"), dump.index("cap_.EndDump();"))
        self.assertLess(dump.index("cap_.EndDump();"), dump.index("cap_.Advance();"))
        self.assertNotIn("Frozen()", text)            # the 2K.6 flag that caused the re-dump
        self.assertNotIn("Rearm", text)
        self.assertIn("constexpr int kLinesPer100Ms = 4;", text)

    def test_trigger_requires_a_close_origin(self):
        text = TRACE.read_text()
        served = text[text.index("void AfeServed"):text.index("void AfeLoop")]
        self.assertIn("ShouldTrigger(a, latency, threshold)", served)
        self.assertLess(served.index("ShouldTrigger"), served.index("rec.Trigger(now)"))
        request = text[text.index("void AfeRequest"):text.index("void AfeBusy")]
        self.assertIn("ctx.Classify(from_afe, now)", request)

    def test_no_priority_affinity_or_stack_change(self):
        for path in (TRACE, MODEL, HOOKS):
            text = re.sub(r"//.*", "", path.read_text())
            for word in ("vTaskPrioritySet", "vTaskCoreAffinitySet", "xTaskCreatePinnedToCore",
                         "heap_caps_malloc(kProcessing"):
                self.assertNotIn(word, text, (path.name, word))
        engine = (ROOT / "main/audio/engines/afe_audio_engine.cc").read_text()
        self.assertIn("heap_caps_malloc(kProcessingTaskStackSize, MALLOC_CAP_SPIRAM)", engine)


if __name__ == "__main__":
    unittest.main()
