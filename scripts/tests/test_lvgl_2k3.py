"""2K.3: the main task never waits long for the LVGL lock (CONFIG_SPUC_MAIN_LVGL_NONBLOCKING).

Production code under test (extracted from main/application.cc and main/display/display.h):
HandleStateChangedEvent, ApplyStateVisuals, TryApplyStateVisuals, HandleClockTick,
FinishAudioChannelClosed, StartListeningAudio, ConfigureWakeWordForListening, SetDeviceState
and DisplayTryLockGuard (fix on), or the original HandleStateChangedEvent, clock-tick block and
close lambda (fix off) - together with the production AFE path (Feed/Ingress/Processing,
reset/controls) of the session-close driver. See fixtures/app_lvgl_main.cc for the model.
"""
import json
import re
import shutil
import subprocess
import unittest
from pathlib import Path

from test_audio_output_cancel import method
import test_diag_2k2 as diag

ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "main/application.cc"
DISPLAY_H = ROOT / "main/display/display.h"
FIXTURE = ROOT / "scripts/tests/fixtures/app_lvgl_main.cc"
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
VARIANT = "spuc-s3-n16r8-dualmic-st7789-2k3-lvgl"
VARIANT_2K4 = "spuc-s3-n16r8-dualmic-st7789-2k4-lvgl-ui"
BASE = "spuc-s3-n16r8-dualmic-st7789-2k2-diag"
FLAGS = diag.CREDITS + ["-DCONFIG_SPUC_DIAG_2K2=1", "-DCONFIG_SPUC_MAIN_LVGL_TRANSITION_TIMEOUT_MS=10"]
SCENARIOS = ["free", "hold80", "hold310", "hold1200", "tickclose", "resetpending", "seq",
             "ticksfail"]


def nth_method(source, signature, n):
    start = -1
    for _ in range(n):
        start = source.index(signature, start + 1)
    return method(source[start:], signature)


_DIRECTIVE = re.compile(r"^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)$")


def resolve(text, flags):
    """Resolve only the #if/#elif/#else/#endif chains whose conditions are the plain Kconfig
    symbols in `flags` (name -> bool, optionally negated with '!'); all other directives are
    kept. Used to extract the production code of one configuration (2K.3 / 2K.4 / off)."""
    def known(cond):
        c = re.sub(r"//.*|/\*.*?\*/", "", cond).strip()
        neg = c.startswith("!")
        name = c[1:].strip() if neg else c
        if name in flags:
            return (not flags[name]) if neg else bool(flags[name])
        return None

    out, stack = [], []  # stack: [is_known, parent_active, taken, active]
    active = lambda: all(s[3] for s in stack)
    for line in text.splitlines(keepends=True):
        m = _DIRECTIVE.match(line)
        if not m:
            if active():
                out.append(line)
            continue
        kind, cond = m.group(1), m.group(2)
        if kind in ("if", "ifdef", "ifndef"):
            parent = active()
            value = known(cond) if kind == "if" else None
            if value is None:
                stack.append([False, parent, True, True])
                if parent:
                    out.append(line)
            else:
                stack.append([True, parent, value, value])
        elif kind == "elif":
            top = stack[-1]
            if not top[0]:
                assert known(cond) is None, line
                if top[1]:
                    out.append(line)
                continue
            value = known(cond)
            assert value is not None, line
            top[3] = value and not top[2]
            top[2] = top[2] or value
        elif kind == "else":
            top = stack[-1]
            if not top[0]:
                if top[1]:
                    out.append(line)
                continue
            top[3] = not top[2]
            top[2] = True
        else:
            top = stack.pop()
            if not top[0] and top[1]:
                out.append(line)
    assert not stack
    return "".join(out)


def k3_flags(fix):
    return {"CONFIG_SPUC_MAIN_LVGL_NONBLOCKING": fix, "CONFIG_SPUC_MAIN_LVGL_UI_APPLY": False,
            "CONFIG_SPUC_MAIN_LVGL_UI_CONTENT": False,
            "CONFIG_SPUC_DIAG_2K2": True}


def app_methods(fix):
    s = APP.read_text()
    common = [method(s, "bool Application::SetDeviceState(DeviceState state)"),
              method(s, "void Application::StartListeningAudio()"),
              method(s, "void Application::ConfigureWakeWordForListening()")]
    if fix:
        r = resolve(s, k3_flags(True))  # the 2K.3 code (2K.4 off)
        return "\n".join(common + [
            nth_method(r, "void Application::HandleStateChangedEvent() {", 1),
            method(r, "void Application::ApplyStateVisuals(DeviceState state)"),
            method(r, "bool Application::TryApplyStateVisuals(int timeout_ms)"),
            method(r, "void Application::HandleClockTick()"),
            method(r, "void Application::FinishAudioChannelClosed()"),
        ])
    original = nth_method(s, "void Application::HandleStateChangedEvent() {", 2)
    i = s.index("            HandleClockTick();\n#else\n") + len("            HandleClockTick();\n#else\n")
    tick = s[i:s.index("#endif", i)]
    marker = ("#else\n    protocol_->OnAudioChannelClosed([this, &board]() {\n"
              "        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);\n"
              "        Schedule([this]() {\n")
    j = s.index(marker) + len(marker)
    close = s[j:s.index("        });", j)]
    return "\n".join(common + [original, "void Application::OffClockTick() {\n" + tick + "}",
                               "void Application::OffClose() {\n" + close + "}"])


def trylock_guard():
    text = DISPLAY_H.read_text()
    return method(text, "class DisplayTryLockGuard {") + ";"


def driver(fix):
    return base_driver() + fixture_main(fix)


def base_driver():
    d = diag.close_driver(None)

    def rep(old, new):
        nonlocal d
        assert d.count(old) == 1, old[:60]
        d = d.replace(old, new)

    rep("static std::atomic<bool> g_stop{false};\n", """static std::atomic<bool> g_stop{false};
// Coupling model: ProcessingTask does not run while the main task waits for LVGL.
static std::atomic<bool> g_pi_freeze{false};
static std::atomic<std::thread::id> g_processing_id{};
static void PiGate() {
    if (std::this_thread::get_id() == g_processing_id.load())
        while (g_pi_freeze && !g_stop)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
""")
    rep("    unsigned bits = eg_bits;\n    if (ok() && clear)",
        "    l.unlock();\n    PiGate();\n    l.lock();\n    unsigned bits = eg_bits;\n    if (ok() && clear)")
    rep("        static Result r;\n        ++fetch_calls;", "        PiGate();\n        static Result r;\n        ++fetch_calls;")
    rep("    void reset_buffer(void*) {\n        Sleep(reset_delay_ms);",
        "    void reset_buffer(void*) {\n        PiGate();\n        Sleep(reset_delay_ms);")
    # --- 2K.5 review: precise session-integrity accounting and deterministic interleavings ---
    # The legacy metric (old_epoch_processed) labels a chunk with the harness counter
    # reset_requests, which the fake AudioService increments *before* calling the engine, and
    # compares it when the result is handled: a result that already passed the engine's
    # post-fetch check (or is fetched in that window) is counted although the engine had not
    # received the request yet. The precise metric labels each chunk with the ingress
    # generation of the block being fed (argument of the production FeedSynchronous) and
    # counts a delivery only if a reset_buffer() that ran at a newer ingress generation should
    # have removed it: stale_after_reset. Gates let the test place a reset request exactly
    # (1) inside HandleVoiceResult, (2) inside the vendor feed after the ingress check,
    # (3) inside fetch after the chunk was read; the involved chunk is tagged.
    rep("struct Chunk {\n    int epoch;  // number of ResetInputSession() calls when the chunk was written\n    int seq;\n};",
        """struct Chunk {
    int epoch;  // number of ResetInputSession() calls when the chunk was written
    int seq;
    uint32_t gen = 0;     // ingress generation of the block it was fed from (precise)
    bool tagged = false;  // involved in a gated interleaving
};
static thread_local uint32_t t_feed_generation = 0;
static std::function<uint32_t()> g_ingress_generation;
static std::atomic<int> g_gate_point{0}, g_gate_state{0};  // state: 0 off 1 armed 2 inside 3 go
static bool GateHere(int point) {
    int armed = 1;
    if (g_gate_point.load() != point || !g_gate_state.compare_exchange_strong(armed, 2))
        return false;
    while (g_gate_state.load() != 3 && !g_stop)
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    return true;
}""")
    rep("            for (int k = 0; k < n; ++k) {\n                ring.push_back({reset_requests.load(), ++seq});",
        "            l.unlock();\n            const bool tag = GateHere(2);  // reset requested after the ingress check\n"
        "            l.lock();\n"
        "            for (int k = 0; k < n; ++k) {\n"
        "                ring.push_back({reset_requests.load(), ++seq, t_feed_generation, tag});")
    rep("        r.chunk = ring.front();\n        ring.pop_front();\n        return &r;",
        "        r.chunk = ring.front();\n        ring.pop_front();\n        l.unlock();\n"
        "        if (GateHere(3))  // reset requested after the chunk was read\n"
        "            r.chunk.tagged = true;\n        return &r;")
    rep("        std::lock_guard l(m);\n        cleared += int(ring.size());",
        "        std::lock_guard l(m);\n"
        "        applied_gen = g_ingress_generation ? g_ingress_generation() : 0;\n"
        "        cleared += int(ring.size());")
    rep("    std::atomic<int> feeds{0}, accepted{0},",
        "    std::atomic<uint32_t> applied_gen{0};\n"
        "    std::atomic<int> stale_after_reset{0}, tagged_delivered{0};\n"
        "    std::atomic<int> feeds{0}, accepted{0},")
    rep("        if (r->chunk.epoch != reset_requests.load())\n            ++old_epoch_processed;",
        "        if (r->chunk.tagged)\n            ++afe.tagged_delivered;\n"
        "        if (GateHere(1))  // reset requested while this result is being handled\n"
        "            ++afe.tagged_delivered;\n"
        "        if (r->chunk.gen < afe.applied_gen.load())\n            ++afe.stale_after_reset;\n"
        "        if (r->chunk.epoch != reset_requests.load())\n            ++old_epoch_processed;")
    rep("    input_buffer_.insert(input_buffer_.end(), data.begin(), data.end());",
        "    t_feed_generation = generation;  // harness label (precise integrity metric)\n"
        "    input_buffer_.insert(input_buffer_.end(), data.begin(), data.end());")
    return d


def fixture_main(fix):
    main = FIXTURE.read_text().replace("// @TRYLOCKGUARD@", trylock_guard() if fix else "")
    main = main.replace("// @APPMETHODS@", app_methods(fix))
    return main


_CACHE = {}


def runs(fix, args):
    key = (fix, tuple(args))
    if key not in _CACHE:
        flags = FLAGS + (["-DCONFIG_SPUC_MAIN_LVGL_NONBLOCKING=1"] if fix else [])
        outs = []
        d = Path(diag.tempfile.mkdtemp())
        try:
            (d / "t.cc").write_text(driver(fix))
            subprocess.run([*diag.CXX, *flags, "-I", str(ROOT / "main"), str(d / "t.cc"), "-o",
                            str(d / "t")], check=True)
            for a in args:
                o = subprocess.run([str(d / "t"), *a.split()], check=True, capture_output=True,
                                   text=True, timeout=60).stdout
                kv = dict(x.split("=", 1) for x in o.split())
                outs.append({k: (v if k in ("scenario", "final_status", "final_emotion") else int(v))
                             for k, v in kv.items()})
        finally:
            shutil.rmtree(d, ignore_errors=True)
        _CACHE[key] = outs
    return _CACHE[key]


@unittest.skipUnless(shutil.which("c++"), "requires native C++")
class LvglProductionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        args = [f"{s} pi" for s in SCENARIOS] + ["hold310 nopi", "free nopi"]
        cls.off = {(r["scenario"], r["pi"]): r for r in runs(False, args)}
        cls.on = {(r["scenario"], r["pi"]): r for r in runs(True, args)}
        for key in cls.on:
            print(f"\n[2K.3] OFF {json.dumps(cls.off[key])}\n[2K.3] ON  {json.dumps(cls.on[key])}")

    def common(self, r):
        # stale_after_reset: precise session integrity (see base_driver); the legacy
        # old_epoch_processed compares against a request the engine may not have yet.
        for k in ("audio_under_lvgl", "lock_violations", "stale_after_reset", "order_errors",
                  "vendor_warnings", "c_invalidated"):
            self.assertEqual(r[k], 0, (r["scenario"], k))  # incl. Fetch Credits unaffected
        self.assertEqual(r["final_state"], 3, r["scenario"])  # Idle
        # Visual recovery: the final screen is the Idle screen, drawn once per close.
        self.assertEqual(r["final_status"], "standby", r["scenario"])
        self.assertEqual(r["final_emotion"], "neutral", r["scenario"])
        self.assertEqual(r["final_chat_empty"], 1, r["scenario"])
        self.assertEqual(r["dup_status"], 0, r["scenario"])  # never the same screen twice
        self.assertGreaterEqual(r["status_standby"], 1, r["scenario"])

    def test_both_builds_keep_function_and_visual_result(self):
        for key in self.on:
            off, on = self.off[key], self.on[key]
            self.common(off)
            self.common(on)
            # Off draws every transition; on draws each at most once and may skip a screen
            # superseded by a newer state before the lock was free (latest state wins).
            self.assertEqual(off["status_standby"], off["cycles"], key)
            self.assertLessEqual(on["status_standby"], off["status_standby"], key)
            self.assertLessEqual(on["sys_chat"], off["sys_chat"], key)

    def test_fix_bounds_main_wait_and_runs_audio_first(self):
        for (name, pi), r in self.on.items():
            self.assertLessEqual(r["main_wait_max_us"], 15000, name)  # timeout 10 ms (1 tick)
            self.assertLess(r["listen_audio_us"], 15000, name)
            self.assertLess(r["idle_audio_us"], 15000, name)
            if r["hold_ms"] >= 80:
                self.assertGreater(r["vdef"], 0, name)  # screen work postponed, not waited for
                self.assertEqual(r["vrec_n"] > 0, True, name)  # ... and recovered later
            else:
                self.assertEqual(r["vdef"], 0, name)
                self.assertEqual(r["vrec_n"], 0, name)
        for (name, pi), r in self.off.items():
            if r["hold_ms"] >= 80:
                self.assertGreaterEqual(r["main_wait_max_us"], r["hold_ms"] * 1000 * 0.8, name)

    def test_coupled_close_reproduces_field_drops_without_fix_and_not_with_it(self):
        off, on = self.off[("hold310", 1)], self.on[("hold310", 1)]
        self.assertGreaterEqual(off["rlat_max"], 250000)
        self.assertGreater(off["mmr_drop"], 0)
        self.assertEqual(on["mmr_drop"], 0)
        self.assertLess(on["rlat_max"], 60000)
        self.assertLess(on["clat_max"], 60000)
        for name in ("hold1200", "tickclose", "resetpending", "seq"):
            self.assertGreater(self.off[(name, 1)]["mmr_drop"], 0, name)
            self.assertEqual(self.on[(name, 1)]["mmr_drop"], 0, name)
            self.assertLess(self.on[(name, 1)]["rlat_max"], 120000, name)
            self.assertLessEqual(self.on[(name, 1)]["mmr_depth_max"], 11, name)

    def test_without_coupling_the_host_shows_no_audio_difference(self):
        # Honesty check: with no main->ProcessingTask coupling both builds serve the reset
        # promptly; the audio benefit relies on the coupling observed on the device.
        for b in (self.off, self.on):
            r = b[("hold310", 0)]
            self.assertEqual(r["mmr_drop"], 0)
            self.assertLess(r["rlat_max"], 60000)

    def test_tick_never_blocks_and_skips_without_accumulating(self):
        on, off = self.on[("ticksfail", 1)], self.off[("ticksfail", 1)]
        self.assertEqual(on["tskip"], 3)          # three ticks while LVGL was busy
        self.assertEqual(on["bars"], 1)           # one refresh after recovery, none replayed
        self.assertEqual(off["bars"], 4)          # off: every tick waited and refreshed
        self.assertEqual(on["status_standby"], 1)
        self.assertLessEqual(on["main_wait_max_us"], 15000)
        self.assertGreaterEqual(off["main_wait_max_us"], 900000)
        r = self.on[("tickclose", 1)]
        self.assertGreaterEqual(r["tskip"], 1)


class LvglContractTests(unittest.TestCase):
    def test_flag_scoped_and_original_preserved(self):
        s = APP.read_text()
        self.assertEqual(s.count("void Application::HandleStateChangedEvent() {"), 2)
        self.assertIn("#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING\n// 2K.3: identical audio work", s)
        h = (ROOT / "main/application.h").read_text()
        self.assertIn("#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING", h)
        self.assertIn("#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING\n    friend class DisplayTryLockGuard;",
                      DISPLAY_H.read_text())

    def test_no_audio_work_under_the_lvgl_lock_and_no_zero_timeout(self):
        s = APP.read_text()
        for sig in ("bool Application::TryApplyStateVisuals(int timeout_ms)",
                    "void Application::ApplyStateVisuals(DeviceState state)",
                    "void Application::HandleClockTick()"):
            body = method(s, sig)
            self.assertNotIn("audio_service_", body, sig)
            self.assertNotIn("Lock(0", body, sig)
            self.assertNotIn("vTaskDelay", body, sig)
        guard = trylock_guard()
        self.assertIn("timeout_ms < 1 ? 1 : timeout_ms", guard)  # 0 would mean forever
        new = nth_method(s, "void Application::HandleStateChangedEvent() {", 1)
        self.assertNotIn("display->", new)  # screen work only through ApplyStateVisuals
        self.assertLess(new.index("switch (new_state)"), new.index("TryApplyStateVisuals("))

    def test_original_audio_sequence_preserved_per_state(self):
        s = APP.read_text()
        new = nth_method(s, "void Application::HandleStateChangedEvent() {", 1)
        old = nth_method(s, "void Application::HandleStateChangedEvent() {", 2)
        audio = lambda body: re.findall(r"(audio_service_\.\w+\([^;]*\);|StartListeningAudio\(\);|"
                                        r"ConfigureWakeWordForListening\(\);|pending_listening_start_ = true;)",
                                        body)
        self.assertEqual(audio(new), audio(old))
        squash = lambda t: re.sub(r"\s+", "", t)
        visuals = squash(method(s, "void Application::ApplyStateVisuals(DeviceState state)"))
        for call in re.findall(r"display->\w+\([^;]*\);", old):
            self.assertIn(squash(call), visuals)

    def test_no_priority_affinity_spi_or_audio_parameter_change(self):
        for rel in ("main/application.cc", "main/application.h", "main/display/display.h"):
            text = (ROOT / rel).read_text()
            for block in re.findall(r"#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING\n(.*?)#(?:endif|else)",
                                    text, re.S):
                for word in ("vTaskPrioritySet", "xTaskCreate", "CoreAffinity", "pclk", "spi_",
                             "flush_wait", "lv_display_set", "MAX_ENCODE", "OPUS"):
                    self.assertNotIn(word, block, (rel, word))

    def test_kconfig_and_variant(self):
        text = (ROOT / "main/Kconfig.projbuild").read_text()
        block = text[text.index("config SPUC_MAIN_LVGL_NONBLOCKING"):]
        block = block[:block.index("\nconfig ")]
        self.assertIn("default n", block)
        self.assertIn("depends on BOARD_TYPE_SPUC_S3_N16R8_DUALMIC_ST7789", block)
        builds = {b["name"]: b["sdkconfig_append"]
                  for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        self.assertEqual(sorted(set(builds[VARIANT]) - set(builds[BASE])),
                         ["CONFIG_SPUC_MAIN_LVGL_NONBLOCKING=y"])
        self.assertEqual(set(builds[BASE]) - set(builds[VARIANT]), set())
        for name, opts in builds.items():
            self.assertEqual("CONFIG_SPUC_MAIN_LVGL_NONBLOCKING=y" in opts,
                             name in (VARIANT, VARIANT_2K4,
                                      "spuc-s3-n16r8-dualmic-st7789-2k5-lvgl-content", "spuc-s3-n16r8-dualmic-st7789-2k6d-diag", "spuc-s3-n16r8-dualmic-st7789-2k6d-sched-diag", "spuc-s3-n16r8-dualmic-st7789-2k6e-opus-obs", "spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1", "spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40", "spuc-s3-n16r8-dualmic-st7789-expressions-1", "spuc-s3-n16r8-dualmic-st7789-expressions-2", "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4", "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4-bi"), name)


if __name__ == "__main__":
    unittest.main()
