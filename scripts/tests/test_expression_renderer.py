"""EyesRenderer / ExpressionDriver / ExpressionDisplay with real LVGL on the host.

The production face code (model, renderer, driver, the board's ExpressionDisplay) and the
production ScreenUpdates run against the real LVGL renderer; only the panel (a fake that records
every flushed area), the clock, the device state and the base display class are stand-ins
(scripts/tests/fixtures/expression_stubs). Each scenario of
scripts/tests/fixtures/expression_renderer_driver.cc runs in its own process.

The LVGL build is cached in $SPUC_LVGL_HOST_BUILD/expression when that variable is set.
"""
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
EXPR = ROOT / "main/display/expression"
FIX = ROOT / "scripts/tests/fixtures"
LVGL = ROOT / "managed_components/lvgl__lvgl"
SOURCES = [FIX / "expression_renderer_driver.cc", BOARD / "expression_display.cc", EXPR / "expression_driver.cc",
           EXPR / "eyes_renderer.cc", EXPR / "expression_model.cc"]
OVAL_SOURCES = SOURCES + [EXPR / "oval_renderer.cc"]
WRAPS = ["lv_malloc", "lv_malloc_zeroed", "lv_realloc", "lv_timer_ready", "lv_timer_set_period",
         "lv_obj_set_pos", "lv_obj_invalidate"]


def code(path):
    text = re.sub(r"/\*.*?\*/", "", path.read_text(), flags=re.S)
    return re.sub(r"//.*", "", text)


@unittest.skipUnless(shutil.which("c++") and shutil.which("cmake") and shutil.which("ninja") and LVGL.exists(),
                     "requires C++/CMake/Ninja and the managed LVGL component")
class RendererTests(unittest.TestCase):
    metrics = {}

    @classmethod
    def setUpClass(cls):
        cls.temporary = None
        if os.environ.get("SPUC_LVGL_HOST_BUILD"):
            base = Path(os.environ["SPUC_LVGL_HOST_BUILD"]) / "expression"
            base.mkdir(parents=True, exist_ok=True)
        else:
            cls.temporary = tempfile.TemporaryDirectory()
            base = Path(cls.temporary.name)
        conf = ("#ifndef LV_CONF_H\n#define LV_CONF_H\n#define LV_COLOR_DEPTH 16\n#define LV_MEM_SIZE (256U*1024U)\n"
                "#define LV_USE_OS LV_OS_NONE\n#define LV_USE_LOG 0\n#define LV_USE_THORVG_INTERNAL 0\n"
                "#define LV_USE_LINE 1\n#endif\n")
        if not (base / "lv_conf.h").exists() or (base / "lv_conf.h").read_text() != conf:
            (base / "lv_conf.h").write_text(conf)
        srcs = "\n    ".join(f'"{s}"' for s in SOURCES)
        oval_srcs = "\n    ".join(f'"{s}"' for s in OVAL_SOURCES)
        wraps = " ".join(f"-Wl,--wrap={w}" for w in WRAPS)
        target = lambda name, sources, defs: f'''add_executable({name}
    {sources})
target_compile_features({name} PRIVATE cxx_std_20)
target_compile_options({name} PRIVATE -Wall -Wextra -Werror -g)
target_compile_definitions({name} PRIVATE {defs})
target_include_directories({name} PRIVATE "{FIX / 'expression_stubs'}" "{ROOT / 'main'}" "{BOARD}")
target_link_libraries({name} PRIVATE lvgl pthread m)
target_link_options({name} PRIVATE {wraps})
'''
        cmake = f'''cmake_minimum_required(VERSION 3.20)
project(expression_host C CXX)
set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_USE_THORVG_INTERNAL OFF CACHE BOOL "" FORCE)
set(LV_BUILD_CONF_PATH "${{CMAKE_CURRENT_SOURCE_DIR}}/lv_conf.h" CACHE STRING "" FORCE)
add_compile_options(-fsanitize=undefined -fno-sanitize-recover=undefined)
add_link_options(-fsanitize=undefined -fno-sanitize-recover=undefined)
add_subdirectory("{LVGL}" lvgl)
''' + target("face", srcs, "CONFIG_SPUC_EXPRESSIONS=1 CONFIG_SPUC_EXPRESSIONS_DIAG=1") + target(
            "face_oval", oval_srcs, "CONFIG_SPUC_EXPRESSIONS=1 CONFIG_SPUC_EXPRESSIONS_DIAG=1 CONFIG_SPUC_EXPRESSIONS_OVAL=1")
        if not (base / "CMakeLists.txt").exists() or (base / "CMakeLists.txt").read_text() != cmake:
            (base / "CMakeLists.txt").write_text(cmake)
        with (base / "build.log").open("w") as log:
            subprocess.run(["cmake", "-G", "Ninja", "-S", str(base), "-B", str(base / "build"),
                            "-DCMAKE_C_COMPILER=" + shutil.which("cc"), "-DCMAKE_CXX_COMPILER=" + shutil.which("c++"),
                            "-DCMAKE_ASM_COMPILER=" + shutil.which("cc")], stdout=log, stderr=subprocess.STDOUT, check=True)
            built = subprocess.run(["cmake", "--build", str(base / "build"), "-j", "4"], stdout=log,
                                   stderr=subprocess.STDOUT)
        if built.returncode != 0:
            raise RuntimeError((base / "build.log").read_text()[-4000:])
        cls.binaries = {"classic": base / "build/face", "oval": base / "build/face_oval"}

    @classmethod
    def tearDownClass(cls):
        if cls.temporary:
            cls.temporary.cleanup()
        if cls.metrics and os.environ.get("EXPRESSION_METRICS_OUT"):
            Path(os.environ["EXPRESSION_METRICS_OUT"]).write_text(
                "".join(f"{k} {v}\n" for k, v in sorted(cls.metrics.items())))

    def run_case(self, name, build="classic", env=None):
        p = subprocess.run([str(self.binaries[build]), name], text=True, capture_output=True, timeout=180,
                           env={**os.environ, **(env or {})})
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn(f"scenario {name} ok", p.stdout)
        for line in p.stdout.splitlines():
            if line.startswith("METRIC "):
                _, key, value = line.split()
                RendererTests.metrics[f"{build}.{name}.{key}"] = value
        return p.stdout

    def test_nine_objects_created_once_in_the_right_place_base_class_still_gets_the_text(self):
        self.run_case("create")

    def test_layout_is_symmetric_slanted_and_inside_the_screen(self):
        self.run_case("layout")

    def test_expressions_in_real_pixels(self):
        self.run_case("pixels")

    def test_blink_closes_and_opens_the_eyes(self):
        self.run_case("blink")

    def test_still_face_touches_nothing_and_sends_no_pixel(self):
        self.run_case("static")

    def test_animation_only_redraws_the_eye_rows(self):
        self.run_case("dirty")

    def test_no_allocation_per_frame_in_the_face_or_in_its_rendering(self):
        self.run_case("alloc")

    def test_calls_from_other_tasks_take_the_lock_and_lock_hold_is_measured(self):
        self.run_case("lock")

    def test_screen_updates_drive_the_face(self):
        self.run_case("screen")

    def test_render_flush_callback_wait_and_timer_costs_are_kept_apart(self):
        self.run_case("metrics")

    def test_governor_slows_the_face_down_and_tries_again(self):
        self.run_case("governor")

    def test_theme_change_recolours_the_face(self):
        self.run_case("theme")


    # ---- expressions-1 renderer: geometry reference and cost for the comparison ----
    def test_classic_eyes_are_rounded_rectangles_with_straight_sides(self):
        self.run_case("geometry")

    def test_classic_cost_reference(self):
        self.run_case("cost")

    # ---- expressions-2 renderer (CONFIG_SPUC_EXPRESSIONS_OVAL) ----
    def test_oval_three_objects_created_once(self):
        self.run_case("create", "oval")

    def test_oval_layout(self):
        self.run_case("layout", "oval")

    def test_oval_sides_follow_a_true_ellipse_without_straight_segments(self):
        self.run_case("geometry", "oval")

    def test_oval_colours_and_expressions_in_real_pixels(self):
        self.run_case("oval-pixels", "oval")

    def test_oval_blink_closes_and_opens(self):
        self.run_case("oval-blink", "oval")

    def test_oval_scene_stays_black_through_transitions_and_theme_changes(self):
        self.run_case("black-scene", "oval")

    def test_oval_still_face_touches_nothing(self):
        self.run_case("static", "oval")

    def test_oval_animation_only_redraws_the_eye_rows(self):
        self.run_case("dirty", "oval")

    def test_oval_no_allocation_per_frame(self):
        self.run_case("alloc", "oval")

    def test_oval_lock_contract(self):
        self.run_case("lock", "oval")

    def test_oval_screen_updates_drive_the_face(self):
        self.run_case("screen", "oval")

    def test_oval_measures_kept_apart(self):
        self.run_case("metrics", "oval")

    def test_oval_governor(self):
        self.run_case("governor", "oval")

    def test_oval_cost(self):
        self.run_case("cost", "oval")

    def test_classic_bars_still_follow_the_theme(self):
        self.run_case("chrome")

    def test_oval_bars_and_texts_light_on_black_in_both_themes(self):
        self.run_case("chrome", "oval")

    def test_classic_subtitles_unchanged(self):
        self.run_case("subtitles")

    def test_oval_subtitles_on_one_line_and_removal_still_matches(self):
        self.run_case("subtitles", "oval")

    def test_captures_of_both_renderers(self):
        out = os.environ.get("EXPRESSION_CAPTURES_OUT")
        with tempfile.TemporaryDirectory() as d:
            for build in ("classic", "oval"):
                target = Path(d) / build
                target.mkdir()
                self.run_case("captures", build, {"CAPTURE_DIR": str(target)})
                self.assertEqual(len(list(target.glob("*.ppm"))), 8 if build == "classic" else 11)
            if out:
                Path(out).mkdir(parents=True, exist_ok=True)
                for build in ("classic", "oval"):
                    for f in (Path(d) / build).glob("*.ppm"):
                        shutil.copy2(f, Path(out) / f"{build}-{f.name}")


class SourceContractTests(unittest.TestCase):
    FACE = [EXPR / "eyes_renderer.cc", EXPR / "eyes_renderer.h", EXPR / "oval_renderer.cc", EXPR / "oval_renderer.h",
            EXPR / "face_renderer.h", EXPR / "expression_driver.cc",
            EXPR / "expression_driver.h", BOARD / "expression_display.cc", BOARD / "expression_display.h"]

    def test_no_png_canvas_animation_float_or_per_frame_allocation(self):
        # The oval renderer draws its own persistent image buffers; everything else is forbidden
        # to all face files.
        image_words = ("lv_image", "lv_draw_buf")
        for path in self.FACE:
            c = code(path)
            # The one std::string is the subtitle scratch (expression_display.h), used only by
            # SetChatMessage / RemoveChatMessage, never per frame; checked below.
            if path.name == "expression_display.h":
                self.assertEqual(c.count("std::string"), 1, path.name)
                self.assertIn("std::string chat_line_;", c)
                c = c.replace("std::string chat_line_;", "")
            for word in ("lv_anim", "lv_canvas", "lv_img", "lv_gif", "png", "lodepng", "lv_malloc",
                         "lv_free", "malloc(", "calloc(", "realloc(", "new ", "std::vector", "std::string",
                         "std::function", "std::make_unique", "lv_snapshot", "opa_layer",
                         "transform_", "lv_obj_set_style_opa", "bg_grad", "shadow", "sqrt(", "sin(", "cos("):
                self.assertNotIn(word, c, f"{path.name}: {word}")
            if path.name not in ("oval_renderer.cc", "oval_renderer.h"):
                for word in image_words:
                    self.assertNotIn(word, c, f"{path.name}: {word}")
            self.assertIsNone(re.search(r"\b(float|double)\b", c), path.name)

    def test_subtitle_normalisation_only_in_the_text_calls_of_expressions_2(self):
        c = code(BOARD / "expression_display.cc")
        self.assertEqual(c.count("ToSingleLine("), 2)
        for method in ("SetChatMessage", "RemoveChatMessage"):
            body = c[c.index(f"ExpressionDisplay::{method}("):]
            body = body[:body.index("\n}\n")]
            self.assertIn("ToSingleLine(", body, method)
            self.assertLess(body.index("DisplayLockGuard lock(this)"), body.index("ToSingleLine("), method)
        # Only with the oval renderer: expressions-1 keeps its SetChatMessage as it was.
        set_body = c[c.index("ExpressionDisplay::SetChatMessage("):]
        set_body = set_body[:set_body.index("\n}\n")]
        self.assertLess(set_body.index("#if CONFIG_SPUC_EXPRESSIONS_OVAL"), set_body.index("ToSingleLine("))
        self.assertLess(set_body.index("ToSingleLine("), set_body.index("#else"))
        rm = c[:c.index("ExpressionDisplay::RemoveChatMessage(")]
        self.assertGreater(rm.rindex("#if CONFIG_SPUC_EXPRESSIONS_OVAL"), rm.rindex("#endif"))
        for path in (ROOT / "main/application.cc", ROOT / "main/display/screen_updates.h", ROOT / "main/display/lcd_display.cc"):
            self.assertNotIn("ToSingleLine", path.read_text(), path.name)

    def test_oval_buffers_and_images_are_created_once(self):
        c = code(EXPR / "oval_renderer.cc")
        create = c[c.index("bool OvalEyesRenderer::Create("):]
        create = create[:create.index("\n}\n")]
        rest = c.replace(create, "")
        for word in ("lv_draw_buf_create", "lv_image_create", "lv_obj_create"):
            self.assertIn(word, create, word)
            self.assertNotIn(word, rest, word)  # never per frame
        self.assertEqual(rest.count("lv_draw_buf_destroy"), 1)  # only in Destroy()
        # The image source is re-set only when the size of an eye changes.
        apply = c[c.index("void OvalEyesRenderer::ApplyEye("):]
        apply = apply[:apply.index("\n}\n")]
        self.assertLess(apply.index("if (resized)"), apply.index("lv_image_set_src"))

    def test_oval_palette_contrast_on_black_and_distinct_colours(self):
        text = (BOARD / "expression_display.cc").read_text()
        block = text[text.index("#if CONFIG_SPUC_EXPRESSIONS_OVAL"):text.index("#else", text.index("#if CONFIG_SPUC_EXPRESSIONS_OVAL"))]
        colours = dict(re.findall(r"Palette::k(\w+)\)\] = lv_color_hex\(0x([0-9A-Fa-f]{6})\)", block))
        colours["Sad"] = re.search(r"c\.sad = lv_color_hex\(0x([0-9A-Fa-f]{6})\)", block).group(1)
        self.assertIn("c.background = lv_color_black()", block)
        self.assertIn("c.pupil = lv_color_black()", block)
        self.assertEqual(set(colours), {"Normal", "Listening", "Thinking", "Speaking", "Notice", "System", "Error", "Sad"})

        def lin(v):
            v /= 255
            return v / 12.92 if v <= 0.04045 else ((v + 0.055) / 1.055) ** 2.4

        def lab(h):
            r, g, b = (lin(int(h[i:i + 2], 16)) for i in (0, 2, 4))
            x = (0.4124 * r + 0.3576 * g + 0.1805 * b) / 0.95047
            y = 0.2126 * r + 0.7152 * g + 0.0722 * b
            z = (0.0193 * r + 0.1192 * g + 0.9505 * b) / 1.08883
            f = lambda t: t ** (1 / 3) if t > 0.008856 else 7.787 * t + 16 / 116
            return 116 * f(y) - 16, 500 * (f(x) - f(y)), 200 * (f(y) - f(z)), y

        report = {}
        for name, h in colours.items():
            contrast = (lab(h)[3] + 0.05) / 0.05
            report[name] = round(contrast, 2)
            self.assertGreaterEqual(contrast, 4.5, f"{name} #{h}: {contrast:.2f}:1 on black")
        names = sorted(colours)
        closest = min(((sum((p - q) ** 2 for p, q in zip(lab(colours[a])[:3], lab(colours[b])[:3]))) ** 0.5, a, b)
                      for i, a in enumerate(names) for b in names[i + 1:])
        self.assertGreater(closest[0], 25, closest)  # CIE76: every pair clearly distinguishable
        # The pairs the brief names explicitly.
        for a, b in (("Listening", "Thinking"), ("Error", "Sad"), ("Normal", "Listening")):
            d = sum((p - q) ** 2 for p, q in zip(lab(colours[a])[:3], lab(colours[b])[:3])) ** 0.5
            self.assertGreater(d, 25, (a, b, d))
            RendererTests.metrics[f"palette.deltaE.{a}-{b}"] = f"{d:.1f}"
        RendererTests.metrics.update({f"palette.contrast.{k}": v for k, v in report.items()})
        RendererTests.metrics["palette.closest_pair_deltaE"] = f"{closest[0]:.1f}:{closest[1]}-{closest[2]}"

    def test_face_does_not_touch_audio_application_or_protocols(self):
        for path in self.FACE:
            c = code(path)
            for word in ("audio", "opus", "protocol", "mqtt", "websocket", "wifi", "ScreenUpdates", "Schedule(",
                         "SetDeviceState", "esp_lcd_panel_draw", "esp_lcd_panel_io_tx", "spi_bus", "gpio"):
                self.assertNotIn(word.lower(), c.lower().replace("kdevicestateaudiotesting", ""), f"{path.name}: {word}")
        # The only use of the application is the read of the atomic device state.
        c = code(BOARD / "expression_display.cc")
        self.assertEqual(re.findall(r"Application::\w+\(\)(?:\.\w+)?", c), ["Application::GetInstance().GetDeviceState"])
        for path in (EXPR / "expression_model.cc", EXPR / "expression_model.h", EXPR / "eyes_renderer.cc",
                     EXPR / "eyes_renderer.h", EXPR / "expression_driver.cc", EXPR / "expression_driver.h"):
            self.assertNotIn("application.h", path.read_text(), path.name)

    def test_face_calls_only_run_with_the_display_lock(self):
        text = code(BOARD / "expression_display.cc")
        for method in ("SetEmotion", "SetChatMessage", "ShowNotification", "SetTheme"):
            body = text[text.index(f"ExpressionDisplay::{method}("):]
            body = body[:body.index("\n}\n")]
            if method == "SetEmotion":
                self.assertLess(body.index("if (!eyes_ready_)"), body.index("DisplayLockGuard lock(this)"))
            self.assertIn("DisplayLockGuard lock(this)", body, method)
            self.assertLess(body.index("DisplayLockGuard lock(this)"), body.index("driver_."), method)

    def test_kconfig_wiring_and_variant(self):
        import json
        kconfig = (ROOT / "main/Kconfig.projbuild").read_text()
        block = kconfig[kconfig.index("config SPUC_EXPRESSIONS\n"):]
        block = block[:block.index("config SPUC_EXPRESSIONS_DIAG")]
        self.assertIn("default n", block)
        self.assertIn("SPUC_MAIN_LVGL_UI_CONTENT", block)
        cmake = (ROOT / "main/CMakeLists.txt").read_text()
        guard = cmake[cmake.index("if(CONFIG_SPUC_EXPRESSIONS)"):]
        guard = guard[:guard.index("endif()")]
        for f in ("expression_model.cc", "eyes_renderer.cc", "expression_driver.cc"):
            self.assertIn(f, guard)
        self.assertEqual(cmake.count("display/expression/"), 4)  # nothing outside the guards
        oval = cmake[cmake.index("if(CONFIG_SPUC_EXPRESSIONS_OVAL)"):]
        self.assertIn("display/expression/oval_renderer.cc", oval[:oval.index("endif()")])
        k = kconfig[kconfig.index("config SPUC_EXPRESSIONS_OVAL\n"):]
        k = k[:k.index("\nconfig ")]
        self.assertIn("default n", k)
        self.assertIn("depends on SPUC_EXPRESSIONS", k)
        board = (BOARD / "spuc_s3_board.cc").read_text()
        self.assertIn("#elif CONFIG_SPUC_EXPRESSIONS", board)
        self.assertEqual(len(re.findall(r"#if CONFIG_SPUC_EXPRESSIONS\b", code(BOARD / "expression_display.cc"))), 1)
        builds = {b["name"]: b["sdkconfig_append"] for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        base = builds["spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40"]
        exp = builds["spuc-s3-n16r8-dualmic-st7789-expressions-1"]
        self.assertEqual(exp, base + ["CONFIG_SPUC_EXPRESSIONS=y", "CONFIG_SPUC_EXPRESSIONS_DIAG=y"])
        self.assertEqual(builds["spuc-s3-n16r8-dualmic-st7789-expressions-2"], exp + ["CONFIG_SPUC_EXPRESSIONS_OVAL=y"])
        for name, opts in builds.items():
            self.assertEqual("CONFIG_SPUC_EXPRESSIONS=y" in opts, name.endswith(("-expressions-1", "-expressions-2", "-expressions-2-p4", "-expressions-2-p4-bi")), name)
            self.assertEqual("CONFIG_SPUC_EXPRESSIONS_OVAL=y" in opts, name.endswith(("-expressions-2", "-expressions-2-p4", "-expressions-2-p4-bi")), name)


if __name__ == "__main__":
    unittest.main()
