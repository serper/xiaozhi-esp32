"""2K.5: session screen writes never wait for LVGL (CONFIG_SPUC_MAIN_LVGL_UI_CONTENT).

Same harness and production-code extraction as test_lvgl_2k4 (fixtures/app_lvgl_2k4_main.cc),
comparing the installed 2K.4 (k4) with the candidate (k5): subtitles (STT/TTS), emotions,
alerts and the state visuals go into the latest-value screen model of
main/display/screen_updates.h, drawn by the 2K.4 LVGL timer or a non-blocking try.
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
import test_lvgl_2k4 as k4

ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "main/application.cc"
MODEL = ROOT / "main/display/screen_updates.h"
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
VARIANT = "spuc-s3-n16r8-dualmic-st7789-2k5-lvgl-content"
BASE = "spuc-s3-n16r8-dualmic-st7789-2k4-lvgl-ui"
BUILDS = ("k4", "k5")
SCENARIOS = ["spksub pi", "spksub30 pi", "seq5 pi", "subsfast pi", "emotions pi",
             "latealert pi", "lateemotion pi", "alertburst pi", "stale pi", "flood pi",
             "restart pi", "tickstate pi", "subs pi", "cont30 pi", "hold310 pi", "free pi",
             "spksub nopi", "alert2sub pi", "alertclosealert pi",
             "race_handle pi", "race_feed pi", "race_fetch pi",
             "race_handle_close pi", "race_feed_close pi", "race_fetch_close pi"]
CONTENT = ("subs", "lateemotion", "latealert", "spksub", "subsfast", "emotions", "alertburst",
           "stale", "flood", "restart")  # scenarios with server content writes

_RESULTS = {}


def results():
    if not _RESULTS:
        d = Path(diag.tempfile.mkdtemp())
        try:
            with concurrent.futures.ThreadPoolExecutor(2) as pool:
                exes = dict(zip(BUILDS, pool.map(lambda b: k4.compile_build(b, d), BUILDS)))
            jobs = [(b, s) for b in BUILDS for s in SCENARIOS]

            def run(job):
                b, s = job
                o = subprocess.run([str(exes[b]), *s.split()], check=True, capture_output=True,
                                   text=True, timeout=120).stdout
                return job, k4.parse(o)

            with concurrent.futures.ThreadPoolExecutor(8) as pool:
                for job, r in pool.map(run, jobs):
                    _RESULTS[job] = r
        finally:
            shutil.rmtree(d, ignore_errors=True)
    return _RESULTS


@unittest.skipUnless(shutil.which("c++"), "requires native C++")
class Lvgl2k5ProductionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.r = results()
        for s in SCENARIOS:
            for b in BUILDS:
                print(f"[2K.5] {b} {json.dumps(cls.r[(b, s)])}")

    def test_integrity_in_every_scenario(self):
        for (b, s), r in self.r.items():
            for k in ("audio_under_lvgl", "lock_violations", "stale_after_reset",
                      "order_errors", "vendor_warnings", "c_invalidated", "order_violations",
                      "alert_order_violations"):
                self.assertEqual(r[k], 0, (b, s, k))
            if b == "k5" and not s.startswith(("restart", "alertclosealert", "alert2sub")):
                # alert*: two different alerts both show the status "error".
                # restart: Idle and Connecting are superseded by Listening before a frame, so
                # Listening follows Listening on screen (also in 2K.4) - not a redraw.
                self.assertEqual(r["dup_status"], 0, s)
                self.assertEqual(r["vis_undrawn"], 0, s)

    def test_main_never_waits_for_lvgl_with_content(self):
        for s in SCENARIOS:
            k5 = self.r[("k5", s)]
            self.assertLessEqual(k5["main_wait_max_us"], 15000, s)  # only the 10 ms transition try
        for s in ("spksub pi", "spksub30 pi", "subs pi", "flood pi"):
            self.assertGreaterEqual(self.r[("k4", s)]["main_wait_max_us"], 90000, s)

    def test_speaking_then_subtitle_no_longer_stalls_the_reset(self):
        for s in ("spksub pi", "spksub30 pi"):
            k4r, k5 = self.r[("k4", s)], self.r[("k5", s)]
            self.assertGreater(k4r["mmr_drop"], 0, s)  # the field episode (386 s / 925 s)
            self.assertGreaterEqual(k4r["rlat_max"], 150000, s)
            self.assertEqual(k5["mmr_drop"], 0, s)
            self.assertLess(k5["rlat_max"], 120000, s)
        for s in SCENARIOS:
            self.assertEqual(self.r[("k5", s)]["mmr_drop"], 0, s)
        self.assertEqual(self.r[("k4", "spksub nopi")]["mmr_drop"], 0)  # needs the coupling

    def test_final_screen(self):
        idle = (3, "standby", "neutral", "-")
        for s in SCENARIOS:
            r = self.r[("k5", s)]
            final = (r["final_state"], r["final_status"], r["final_emotion"], r["final_chat"])
            if s.startswith("alertclosealert"):
                continue  # ends on the alert (test_alert_saturation_in_the_application)
            if s.startswith("lateemotion"):
                self.assertEqual(final[1:3], ("listening", "happy"), s)
            elif s.startswith("latealert"):
                self.assertEqual(final[1:], ("error", "sad", "network_down"), s)
            else:
                self.assertEqual(final, idle, s)

    def test_subtitles_and_emotions_in_order_latest_wins(self):
        for b in BUILDS:
            r = self.r[(b, "subsfast pi")]
            self.assertEqual(r["last_fast"], 99, b)  # the last subtitle is always drawn
        k5 = self.r[("k5", "subsfast pi")]
        self.assertGreater(k5["vcoal"], 0)  # superseded before a frame: coalesced, counted
        self.assertEqual(self.r[("k5", "flood pi")]["last_fast"], 29)
        self.assertGreaterEqual(self.r[("k5", "flood pi")]["vcoal"], 20)

    def test_alert_is_shown_even_if_dismissed_at_once(self):
        for b in BUILDS:
            self.assertGreaterEqual(self.r[(b, "alertburst pi")]["alert_drawn"], 1, b)

    def test_old_session_content_is_dropped(self):
        k4r, k5 = self.r[("k4", "stale pi")], self.r[("k5", "stale pi")]
        self.assertEqual(k4r["stale_drawn"], 1)  # 2K.4: old subtitle on the Idle screen
        self.assertEqual(k4r["final_chat"], "old")
        self.assertEqual(k5["stale_drawn"], 0)
        self.assertEqual(k5["vstale"], 1)

    def test_reset_interleavings_keep_session_integrity(self):
        # Deterministic gates: the reset is requested (by Listening or by the close) while
        # ProcessingTask is handling a result, or after fetch read a chunk, or while the
        # ingress is inside the vendor feed after its generation check.
        for b in BUILDS:
            for kind in ("handle", "feed", "fetch"):
                for suffix in ("", "_close"):
                    r = self.r[(b, f"race_{kind}{suffix} pi")]
                    key = (b, kind, suffix)
                    self.assertEqual(r["gates_entered"], 3, key)
                    self.assertEqual(r["stale_after_reset"], 0, key)
                    self.assertEqual(r["order_errors"], 0, key)
                    if kind == "handle":
                        # Already past the engine's post-fetch check when the request came:
                        # delivered, as the engine allows (in flight). The legacy metric
                        # counts exactly these: the isolated old_epoch_processed=2.
                        self.assertEqual(r["tagged_delivered"], 3, key)
                        self.assertEqual(r["old_epoch_processed"], 3, key)
                    else:
                        # Read or fed for the old session after its request: discarded.
                        self.assertEqual(r["tagged_delivered"], 0, key)

    def test_alert_saturation_in_the_application(self):
        r = self.r[("k5", "alert2sub pi")]
        self.assertGreaterEqual(r["alert2_drawn"], 1)  # the newer alert is shown
        self.assertEqual(r["alert_order_violations"], 0)
        r = self.r[("k5", "alertclosealert pi")]
        self.assertGreaterEqual(r["alert_drawn"], 1)
        self.assertGreaterEqual(r["alert2_drawn"], 1)
        self.assertEqual(r["alert_order_violations"], 0)
        self.assertEqual((r["final_status"], r["final_chat"]), ("error", "server_down"))

    def test_visual_latency_bounded(self):
        for s in ("spksub30 pi", "cont30 pi", "subs pi", "tickstate pi", "restart pi"):
            self.assertLess(self.r[("k5", s)]["vis_lat_max_us"], 500000, s)

    def test_tick_one_try_per_second(self):
        r = self.r[("k5", "tickstate pi")]
        self.assertGreater(r["bars"] + r["tskip"], 0)
        self.assertEqual(r["dup_status"], 0)


@unittest.skipUnless(shutil.which("c++"), "requires native C++")
class ScreenModelSemanticsTests(unittest.TestCase):
    """The production model alone (fixtures/screen_model_main.cc): deterministic frames."""

    def test_alerts_saturation_and_random_interleavings(self):
        d = Path(diag.tempfile.mkdtemp())
        try:
            exe = d / "model"
            subprocess.run([*diag.CXX, "-I", str(ROOT / "main"),
                            str(ROOT / "scripts/tests/fixtures/screen_model_main.cc"), "-o",
                            str(exe)], check=True)
            out = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
        finally:
            shutil.rmtree(d, ignore_errors=True)
        print(out.stdout)
        self.assertEqual(out.returncode, 0, out.stdout)
        self.assertIn("failures=0", out.stdout)
        self.assertIn("scenario=saturation frames=2", out.stdout)


class Lvgl2k5ContractTests(unittest.TestCase):
    def test_flag_off_is_2k4(self):
        s = APP.read_text()
        r4 = k3.resolve(s, k4.flags("k4"))
        self.assertNotIn("screen_", r4)
        self.assertIn("#define SPUC_UI(display) (display)", r4)
        self.assertEqual(s.count("SPUC_UI_FLUSH();"), 12)
        self.assertEqual(s.count("SPUC_UI_SESSION_CHECK();"), 4)

    def test_writers_never_take_the_display_lock(self):
        text = MODEL.read_text()
        writers = text[text.index("// --- writers"):text.index("// --- drawer")]
        writers = re.sub(r"//.*", "", writers)
        for word in ("Lock(", "lvgl", "lv_", "vTaskDelay", "display"):
            self.assertNotIn(word, writers, word)
        apply = method(k3.resolve(APP.read_text(), k4.flags("k5")),
                       "void Application::ApplyPendingVisuals()")
        for word in ("audio_service_", "Lock(", "vTaskDelay", "last_error_message_"):
            self.assertNotIn(word, apply, word)

    def test_bounded_structure(self):
        text = MODEL.read_text()
        self.assertIn("Batch batch_[2];", text)
        for word in ("std::deque", "std::list", "std::queue", "push_back("):
            self.assertNotIn(word, text, word)

    def test_kconfig_and_variant(self):
        text = (ROOT / "main/Kconfig.projbuild").read_text()
        block = text[text.index("config SPUC_MAIN_LVGL_UI_CONTENT"):]
        block = block[:block.index("\nconfig ")]
        self.assertIn("default n", block)
        self.assertIn("depends on SPUC_MAIN_LVGL_UI_APPLY && USE_DEFAULT_MESSAGE_STYLE", block)
        builds = {b["name"]: b["sdkconfig_append"]
                  for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        self.assertEqual(sorted(set(builds[VARIANT]) - set(builds[BASE])),
                         ["CONFIG_SPUC_MAIN_LVGL_UI_CONTENT=y"])
        self.assertEqual(set(builds[BASE]) - set(builds[VARIANT]), set())
        for name, opts in builds.items():
            self.assertEqual("CONFIG_SPUC_MAIN_LVGL_UI_CONTENT=y" in opts,
                             name in (VARIANT, "spuc-s3-n16r8-dualmic-st7789-2k6d-diag", "spuc-s3-n16r8-dualmic-st7789-2k6d-sched-diag", "spuc-s3-n16r8-dualmic-st7789-2k6e-opus-obs", "spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1", "spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40", "spuc-s3-n16r8-dualmic-st7789-expressions-1", "spuc-s3-n16r8-dualmic-st7789-expressions-2", "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4", "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4-bi"), name)

    def test_no_priority_affinity_spi_or_audio_parameter_change(self):
        for path in (APP, ROOT / "main/application.h", MODEL):
            text = path.read_text()
            blocks = re.findall(r"#if CONFIG_SPUC_MAIN_LVGL_UI_CONTENT\n(.*?)#(?:endif|else|elif)",
                                text, re.S)
            if path == MODEL:
                blocks = [text]
            for block in blocks:
                for word in ("vTaskPrioritySet", "xTaskCreate", "CoreAffinity", "pclk", "spi_",
                             "flush_wait", "MAX_ENCODE", "OPUS", "heap_caps"):
                    self.assertNotIn(word, block, (path, word))


if __name__ == "__main__":
    unittest.main()
