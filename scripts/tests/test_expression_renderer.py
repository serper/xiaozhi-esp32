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
        wraps = " ".join(f"-Wl,--wrap={w}" for w in WRAPS)
        cmake = f'''cmake_minimum_required(VERSION 3.20)
project(expression_host C CXX)
set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_USE_THORVG_INTERNAL OFF CACHE BOOL "" FORCE)
set(LV_BUILD_CONF_PATH "${{CMAKE_CURRENT_SOURCE_DIR}}/lv_conf.h" CACHE STRING "" FORCE)
add_compile_options(-fsanitize=undefined -fno-sanitize-recover=undefined)
add_link_options(-fsanitize=undefined -fno-sanitize-recover=undefined)
add_subdirectory("{LVGL}" lvgl)
add_executable(face
    {srcs})
target_compile_features(face PRIVATE cxx_std_20)
target_compile_options(face PRIVATE -Wall -Wextra -Werror -g)
target_compile_definitions(face PRIVATE CONFIG_SPUC_EXPRESSIONS=1 CONFIG_SPUC_EXPRESSIONS_DIAG=1)
target_include_directories(face PRIVATE "{FIX / 'expression_stubs'}" "{ROOT / 'main'}" "{BOARD}")
target_link_libraries(face PRIVATE lvgl pthread m)
target_link_options(face PRIVATE {wraps})
'''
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
        cls.binary = base / "build/face"

    @classmethod
    def tearDownClass(cls):
        if cls.temporary:
            cls.temporary.cleanup()
        if cls.metrics and os.environ.get("EXPRESSION_METRICS_OUT"):
            Path(os.environ["EXPRESSION_METRICS_OUT"]).write_text(
                "".join(f"{k} {v}\n" for k, v in sorted(cls.metrics.items())))

    def run_case(self, name):
        p = subprocess.run([str(self.binary), name], text=True, capture_output=True, timeout=120)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn(f"scenario {name} ok", p.stdout)
        for line in p.stdout.splitlines():
            if line.startswith("METRIC "):
                _, key, value = line.split()
                RendererTests.metrics[f"{name}.{key}"] = value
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


class SourceContractTests(unittest.TestCase):
    FACE = [EXPR / "eyes_renderer.cc", EXPR / "eyes_renderer.h", EXPR / "expression_driver.cc",
            EXPR / "expression_driver.h", BOARD / "expression_display.cc", BOARD / "expression_display.h"]

    def test_no_png_canvas_animation_float_or_per_frame_allocation(self):
        for path in self.FACE:
            c = code(path)
            for word in ("lv_anim", "lv_canvas", "lv_image", "lv_img", "lv_gif", "png", "lodepng", "lv_malloc",
                         "lv_free", "malloc(", "calloc(", "realloc(", "new ", "std::vector", "std::string",
                         "std::function", "std::make_unique", "lv_snapshot", "lv_draw_buf", "opa_layer",
                         "transform_", "lv_obj_set_style_opa", "bg_grad", "shadow"):
                self.assertNotIn(word, c, f"{path.name}: {word}")
            self.assertIsNone(re.search(r"\b(float|double)\b", c), path.name)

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
        self.assertEqual(cmake.count("display/expression/"), 3)  # nothing outside the guard
        board = (BOARD / "spuc_s3_board.cc").read_text()
        self.assertIn("#elif CONFIG_SPUC_EXPRESSIONS", board)
        self.assertEqual(len(re.findall(r"#if CONFIG_SPUC_EXPRESSIONS\b", code(BOARD / "expression_display.cc"))), 1)
        builds = {b["name"]: b["sdkconfig_append"] for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        base = builds["spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40"]
        exp = builds["spuc-s3-n16r8-dualmic-st7789-expressions-1"]
        self.assertEqual(exp, base + ["CONFIG_SPUC_EXPRESSIONS=y", "CONFIG_SPUC_EXPRESSIONS_DIAG=y"])
        for name, opts in builds.items():
            self.assertEqual("CONFIG_SPUC_EXPRESSIONS=y" in opts, name.endswith("-expressions-1"), name)


if __name__ == "__main__":
    unittest.main()
