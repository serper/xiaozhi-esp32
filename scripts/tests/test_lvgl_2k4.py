"""2K.4: postponed screen work is drawn by the LVGL task (CONFIG_SPUC_MAIN_LVGL_UI_APPLY).

Compares, with production code extracted per configuration from main/application.{h,cc} and
main/display/display.h, four builds in the same harness (fixtures/app_lvgl_2k4_main.cc):
  off  - original code (no 2K.3)
  k3   - 2K.3 (installed): postponed visuals retried by a non-blocking try on the 1 Hz tick
  k3t  - evaluation only: 2K.3 with the tick retry waiting ~1 FreeRTOS tick (10 ms)
  k4   - candidate: postponed visuals drawn by a 50 ms LVGL timer in the LVGL task, and
         newer main-task screen writes draw still-pending visuals first (VisualOrderGuard)
The LVGL task is modelled after esp_lvgl_port's loop; continuous contention = 200 ms frames.
"""
import concurrent.futures
import json
import re
import shutil
import subprocess
import unittest
from pathlib import Path

from test_audio_output_cancel import method
import test_diag_2k2 as diag
import test_lvgl_2k3 as k3

ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "main/application.cc"
APP_H = ROOT / "main/application.h"
DISPLAY_H = ROOT / "main/display/display.h"
LVGL_DISPLAY = ROOT / "main/display/lvgl_display/lvgl_display.cc"
FIXTURE = ROOT / "scripts/tests/fixtures/app_lvgl_2k4_main.cc"
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
VARIANT = "spuc-s3-n16r8-dualmic-st7789-2k4-lvgl-ui"
BASE = "spuc-s3-n16r8-dualmic-st7789-2k3-lvgl"
BUILDS = ("off", "k3", "k3t", "k4")
SCENARIOS = ["free pi", "hold80 pi", "hold310 pi", "hold1200 pi", "seq5 pi", "cont5 pi",
             "cont30 pi", "subs pi", "lateemotion pi", "latealert pi", "hold310 nopi",
             "cont5 nopi"]


def flags(build):
    return {"CONFIG_SPUC_MAIN_LVGL_NONBLOCKING": build != "off",
            "CONFIG_SPUC_MAIN_LVGL_UI_APPLY": build in ("k4", "k5"),
            "CONFIG_SPUC_MAIN_LVGL_UI_CONTENT": build == "k5", "CONFIG_SPUC_DIAG_2K2": True}


def lambda_after(source, head):
    """The lambda that starts at `head` (capture list ... closing brace)."""
    text = method(source, head)
    return text[text.index("["):]


def sources(build):
    f = flags(build)
    s = k3.resolve(APP.read_text(), f)
    h = APP_H.read_text()
    i = h.index("#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING\n    // 2K.3: the main task never waits")
    members = k3.resolve(h[i:h.index("\n    // Event handlers", i)], f)
    raw = APP.read_text()
    j = raw.index("#if CONFIG_SPUC_MAIN_LVGL_UI_CONTENT\n// 2K.5: session screen writes")
    end = "#define SPUC_UI_SESSION_CHECK() ((void)0)\n#endif\n"
    prelude = k3.resolve(raw[j:raw.index(end, j) + len(end)], f).replace("#include <optional>\n", "")
    d = k3.resolve(DISPLAY_H.read_text(), f)
    guards = method(d, "class DisplayLockGuard {") + ";\n"
    if f["CONFIG_SPUC_MAIN_LVGL_NONBLOCKING"]:
        guards = method(d, "class DisplayTryLockGuard {") + ";\n" + guards
    names = ["bool Application::SetDeviceState(DeviceState state)",
             "void Application::StartListeningAudio()",
             "void Application::ConfigureWakeWordForListening()",
             "void Application::HandleStateChangedEvent() {",
             "void Application::Alert(const char* status", "void Application::DismissAlert()"]
    if build != "off":
        names += ["bool Application::TryApplyStateVisuals(int timeout_ms)",
                  "void Application::HandleClockTick()",
                  "void Application::FinishAudioChannelClosed()"]
    names += (["void Application::RequestStateVisuals()", "bool Application::VisualsPending() const",
               "void Application::ApplyPendingVisuals()",
               "void Application::DrawStateVisuals(uint32_t request)"] if build in ("k4", "k5") else
              ["void Application::ApplyStateVisuals(DeviceState state)"] if build != "off" else [])
    methods = [method(s, n) for n in names]
    if build == "k3t":  # evaluation: the tick retry waits ~1 FreeRTOS tick instead of a try
        tick = methods[names.index("void Application::HandleClockTick()")]
        assert tick.count("TryApplyStateVisuals(1);") == 1
        methods[names.index("void Application::HandleClockTick()")] = tick.replace(
            "TryApplyStateVisuals(1);", "TryApplyStateVisuals(10);")
    if build == "k5":
        names += ["void Application::FlushScreen()",
                  "bool Application::VisualSessionCurrent(uint32_t session)"]
        methods = [method(s, n) for n in names]
    hook = re.findall(r"^\s*display->SetUiTaskHook\(.*\);$", s, re.M)
    assert len(hook) == (1 if build in ("k4", "k5") else 0)
    tick = method(s, "if (bits & MAIN_EVENT_CLOCK_TICK) {")
    close = lambda_after(s, "protocol_->OnAudioChannelClosed(")
    emotion = lambda_after(s, "[display, emotion_str = std::string(emotion->valuestring)")
    sentence = lambda_after(s, "Schedule([display, message = std::string(text->valuestring),\n"
                               "                              glyphs")
    stt = lambda_after(s, "Schedule([display, message = std::string(text->valuestring),\n"
                          "                          glyphs")
    methods += [
        "void Application::Register() {\n    auto display = Board::GetInstance().GetDisplay();\n"
        "    (void)display;\n" + "".join(x + "\n" for x in hook) + "}",
        "void Application::CloseCallback() {\n    auto& board = Board::GetInstance();\n"
        "    auto cb = " + close + ";\n    cb();\n}",
        "void Application::ClockTickBlock() {\n    const unsigned bits = MAIN_EVENT_CLOCK_TICK;\n    "
        + tick + "\n}",
        "void Application::ServerEmotion(const char* value) {\n"
        "    struct { const char* valuestring; } item{value};\n    auto* emotion = &item;\n"
        "    auto display = Board::GetInstance().GetDisplay();\n    Schedule(" + emotion + ");\n}",
        "void Application::ServerSentence(const char* value) {\n"
        "    struct { const char* valuestring; } item{value};\n    auto* text = &item;\n"
        "    auto display = Board::GetInstance().GetDisplay();\n"
        "    std::vector<TextGlyph> glyphs;\n    uint8_t bpp = 0;\n    Schedule(" + sentence + ");\n}",
        "void Application::ServerStt(const char* value) {\n"
        "    struct { const char* valuestring; } item{value};\n    auto* text = &item;\n"
        "    auto display = Board::GetInstance().GetDisplay();\n"
        "    std::vector<TextGlyph> glyphs;\n    uint8_t bpp = 0;\n    Schedule(" + stt + ");\n}",
    ]
    main = FIXTURE.read_text()
    for key, value in (("// @GUARDS@", guards), ("// @APPMEMBERS@", members),
                       ("// @PRELUDE@", prelude), ("// @APPMETHODS@", "\n\n".join(methods))):
        assert main.count(key) == 1, key
        main = main.replace(key, value)
    return k3.base_driver() + main


def compile_build(build, outdir):
    defs = [f"-D{k}={int(v)}" for k, v in flags(build).items()]
    src = outdir / f"{build}.cc"
    src.write_text(sources(build))
    exe = outdir / build
    subprocess.run([*diag.CXX, *k3.FLAGS[:2], "-DCONFIG_SPUC_MAIN_LVGL_TRANSITION_TIMEOUT_MS=10",
                    *defs, "-I", str(ROOT / "main"), str(src), "-o", str(exe)], check=True)
    return exe


def parse(out):
    kv = dict(x.split("=", 1) for x in out.split())
    text = ("scenario", "final_status", "final_emotion", "final_chat")
    return {k: (v if k in text else int(v)) for k, v in kv.items()}


_RESULTS = {}


def results():
    if not _RESULTS:
        d = Path(diag.tempfile.mkdtemp())
        try:
            with concurrent.futures.ThreadPoolExecutor(4) as pool:
                exes = dict(zip(BUILDS, pool.map(lambda b: compile_build(b, d), BUILDS)))
            jobs = [(b, s) for b in BUILDS for s in SCENARIOS]

            def run(job):
                b, s = job
                o = subprocess.run([str(exes[b]), *s.split()], check=True, capture_output=True,
                                   text=True, timeout=120).stdout
                return job, parse(o)

            with concurrent.futures.ThreadPoolExecutor(8) as pool:
                for (b, s), r in pool.map(run, jobs):
                    _RESULTS[(b, s)] = r
        finally:
            shutil.rmtree(d, ignore_errors=True)
    return _RESULTS


@unittest.skipUnless(shutil.which("c++"), "requires native C++")
class Lvgl2k4ProductionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.r = results()
        for s in SCENARIOS:
            for b in BUILDS:
                print(f"[2K.4] {b:4} {json.dumps(cls.r[(b, s)])}")

    def integrity(self, r, key):
        for k in ("audio_under_lvgl", "lock_violations", "stale_after_reset", "order_errors",
                  "vendor_warnings", "c_invalidated", "vis_undrawn"):
            self.assertEqual(r[k], 0, (key, k))
        if key[0] in ("off", "k4"):
            # 2K.3 can draw the same status twice in a row when the state in between was
            # superseded before its (failing) retries; the candidate draws each request once.
            self.assertEqual(r["dup_status"], 0, key)

    def test_all_builds_keep_audio_integrity_and_draw_the_final_state(self):
        for (b, s), r in self.r.items():
            self.integrity(r, (b, s))
            if not s.startswith(("lateemotion", "latealert")):
                self.assertEqual((r["final_state"], r["final_status"], r["final_emotion"],
                                  r["final_chat"]), (3, "standby", "neutral", "-"), (b, s))

    def test_candidate_never_waits_for_lvgl_in_transitions_or_ticks(self):
        for s in SCENARIOS:
            r = self.r[("k4", s)]
            if s.startswith(("subs", "lateemotion", "latealert")):
                continue  # those also contain blocking subtitle/emotion/alert writes
            self.assertLessEqual(r["main_wait_max_us"], 15000, s)  # 10 ms (1 tick) + slack

    def test_candidate_recovers_visuals_within_a_frame_under_continuous_contention(self):
        for s in ("cont5 pi", "cont30 pi", "cont5 nopi", "subs pi"):
            k4, k3r = self.r[("k4", s)], self.r[("k3", s)]
            self.assertLess(k4["vis_lat_max_us"], 400000, s)  # 200 ms frame + 50 ms timer
            self.assertLess(k4["vrec_max"], 400000, s)
            self.assertGreater(k4["hook_runs"], 0, s)
        # 2K.3 reproduces the field problem: seconds under continuous rendering, and most
        # transitions are never drawn at all (superseded while every retry failed).
        k3c, k4c = self.r[("k3", "cont30 pi")], self.r[("k4", "cont30 pi")]
        self.assertGreater(k3c["vrec_max"], 5000000)
        self.assertGreater(k3c["vis_superseded"], 4 * max(1, k4c["vis_superseded"]))
        self.assertGreater(k4c["vis_drawn"], 4 * k3c["vis_drawn"])

    def test_one_tick_wait_is_not_a_fix(self):
        # The ~1 tick retry still fails most ticks while frames are long, and it adds main-task
        # waits (i.e. coupling time) on every tick with pending visuals.
        t, k3c = self.r[("k3t", "cont30 pi")], self.r[("k3", "cont30 pi")]
        self.assertGreater(t["vrec_max"], 5000000)
        self.assertGreater(t["vis_superseded"],
                           4 * max(1, self.r[("k4", "cont30 pi")]["vis_superseded"]))
        self.assertGreater(t["main_wait_sum_us"], k3c["main_wait_sum_us"])

    def test_newer_content_is_never_overwritten_by_late_visuals(self):
        for b in ("off", "k4"):
            e = self.r[(b, "lateemotion pi")]
            self.assertEqual((e["final_status"], e["final_emotion"]), ("listening", "happy"), b)
            a = self.r[(b, "latealert pi")]
            self.assertEqual((a["final_status"], a["final_emotion"], a["final_chat"]),
                             ("error", "sad", "network_down"), b)
        # 2K.3 overwrites: the postponed "neutral" / Idle screen lands after the newer content.
        self.assertEqual(self.r[("k3", "lateemotion pi")]["final_emotion"], "neutral")
        self.assertEqual(self.r[("k3", "latealert pi")]["final_status"], "standby")

    def test_candidate_keeps_the_2k3_audio_result(self):
        for s in SCENARIOS:
            k4, k3r = self.r[("k4", s)], self.r[("k3", s)]
            if not s.startswith(("subs", "lateemotion", "latealert")):
                self.assertLessEqual(k4["mmr_drop"], k3r["mmr_drop"], s)  # never worse than 2K.3
                self.assertEqual(k4["mmr_drop"], 0, s)
                self.assertLess(k4["rlat_max"], 120000, s)
        # Residual, identical in 2K.3 (field: 0 drops): with subtitles the session reset is
        # requested first and the blocking subtitle write that follows (out of scope) can still
        # stall ProcessingTask in the coupling model.
        self.assertLessEqual(self.r[("k4", "subs pi")]["mmr_drop"], 2)
        for s in ("hold310 pi", "hold1200 pi", "seq5 pi"):
            self.assertGreater(self.r[("off", s)]["mmr_drop"], 0, s)  # the field coupling model
        # (cont30: in the original order the reset follows the blocking draw, so whether a
        # later wait stalls it depends on timing; not asserted.)

    def test_tick_skips_without_accumulating(self):
        for s in ("cont5 pi", "cont30 pi"):
            r = self.r[("k4", s)]
            seconds = 6 if s.startswith("cont5") else 31
            self.assertLessEqual(r["bars"] + r["tskip"], seconds + 2, s)  # one try per tick
            self.assertGreater(r["tskip"], 0, s)

    def test_without_coupling_no_audio_difference(self):
        for b in BUILDS:
            for s in ("hold310 nopi", "cont5 nopi"):
                self.assertEqual(self.r[(b, s)]["mmr_drop"], 0, (b, s))


class Lvgl2k4ContractTests(unittest.TestCase):
    def test_flag_scoped_and_2k3_preserved(self):
        s = APP.read_text()
        r3 = k3.resolve(s, flags("k3"))
        self.assertNotIn("SPUC_MAIN_LVGL_UI_APPLY", r3)
        self.assertNotIn("VisualOrderGuard", r3)
        self.assertIn("#define SPUC_VISUAL_ORDER() ((void)0)", r3)
        self.assertEqual(s.count("SPUC_VISUAL_ORDER();"), 8)
        for path in (DISPLAY_H, LVGL_DISPLAY, ROOT / "main/display/lvgl_display/lvgl_display.h"):
            self.assertNotIn("SetUiTaskHook", k3.resolve(path.read_text(), flags("k3")), path)

    def test_same_screen_calls_as_2k3(self):
        s = APP.read_text()
        squash = lambda t: re.sub(r"\s+", "", t)
        old = re.findall(r"display->\w+\([^;]*\);",
                         method(k3.resolve(s, flags("k3")), "void Application::ApplyStateVisuals("))
        new = squash(method(k3.resolve(s, flags("k4")), "void Application::DrawStateVisuals("))
        self.assertEqual(len(old), 9)
        for call in old:
            self.assertIn(squash(call), new)

    def test_ui_hook_is_an_lvgl_timer_and_nothing_blocks_in_it(self):
        text = k3.resolve(LVGL_DISPLAY.read_text(), flags("k4"))
        body = method(text, "void LvglDisplay::SetUiTaskHook(")
        self.assertIn("lv_timer_create(", body)
        self.assertIn("50, this)", body)
        apply = method(k3.resolve(APP.read_text(), flags("k4")), "void Application::ApplyPendingVisuals()")
        for word in ("audio_service_", "Lock(", "vTaskDelay", "Schedule(", "last_error_message_",
                     "GetDeviceState()"):
            self.assertNotIn(word, apply, word)  # LVGL-task safe: atomics + display calls only

    def test_no_priority_affinity_spi_or_audio_parameter_change(self):
        for path in (APP, APP_H, DISPLAY_H, LVGL_DISPLAY):
            text = path.read_text()
            for block in re.findall(r"#if CONFIG_SPUC_MAIN_LVGL_UI_APPLY\n(.*?)#(?:endif|else)",
                                    text, re.S):
                for word in ("vTaskPrioritySet", "xTaskCreate", "CoreAffinity", "pclk", "spi_",
                             "flush_wait", "lv_display_set", "MAX_ENCODE", "OPUS", "heap_caps"):
                    self.assertNotIn(word, block, (path, word))

    def test_kconfig_and_variant(self):
        text = (ROOT / "main/Kconfig.projbuild").read_text()
        block = text[text.index("config SPUC_MAIN_LVGL_UI_APPLY"):]
        block = block[:block.index("\nconfig ")]
        self.assertIn("default n", block)
        self.assertIn("depends on SPUC_MAIN_LVGL_NONBLOCKING", block)
        builds = {b["name"]: b["sdkconfig_append"]
                  for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        self.assertEqual(sorted(set(builds[VARIANT]) - set(builds[BASE])),
                         ["CONFIG_SPUC_MAIN_LVGL_UI_APPLY=y"])
        self.assertEqual(set(builds[BASE]) - set(builds[VARIANT]), set())
        for name, opts in builds.items():
            self.assertEqual("CONFIG_SPUC_MAIN_LVGL_UI_APPLY=y" in opts,
                             name in (VARIANT, "spuc-s3-n16r8-dualmic-st7789-2k5-lvgl-content", "spuc-s3-n16r8-dualmic-st7789-2k6d-diag", "spuc-s3-n16r8-dualmic-st7789-2k6d-sched-diag", "spuc-s3-n16r8-dualmic-st7789-2k6e-opus-obs", "spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1", "spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40", "spuc-s3-n16r8-dualmic-st7789-expressions-1", "spuc-s3-n16r8-dualmic-st7789-expressions-2", "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4", "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4-bi"), name)


if __name__ == "__main__":
    unittest.main()
