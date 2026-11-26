"""Subtitle label of the default message style with real LVGL and the board's real text font.

scripts/tests/fixtures/chat_label_driver.cc rebuilds the bottom bar and label exactly as
LcdDisplay::SetupUI / SetChatMessage do (single line, LV_LABEL_LONG_SCROLL_CIRCULAR, fixed bar
height), with font_noto_sans_basic_16_4 and the firmware's 20-line partial buffer, and optionally the
expressions-1 or expressions-2 face renderer animating behind it.

- matrix: ASCII, accents, Unicode, emoji, 100-2000 characters, with and without line breaks. Without
  breaks the text is one fully visible line; with breaks LcdDisplay's label grows to several lines
  and the bar clips it (the expressions-2 field incident).
- fragments: the pixels left on the bar by a clipped text are exactly pixels of the real letters.
- normalized: spuc::ToSingleLine (single_line_text.h) puts every case on one fully visible line,
  keeps the visible characters in order and leaves texts without breaks pixel-identical.
And a unit test of ToSingleLine (cases, no input change, no allocation once warmed up).
The LVGL build is cached in $SPUC_LVGL_HOST_BUILD/chat when that variable is set.
"""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
FIX = ROOT / "scripts/tests/fixtures"
LVGL = ROOT / "managed_components/lvgl__lvgl"
FONT = ROOT / "managed_components/78__xiaozhi-fonts/src/font_noto_sans_basic_16_4.c"
EXPR = ROOT / "main/display/expression"


@unittest.skipUnless(shutil.which("c++"), "requires native C++")
class SingleLineTextTests(unittest.TestCase):
    def test_to_single_line(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / "slt"
            subprocess.run(["c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-sanitize-recover=undefined", "-I", str(BOARD),
                            str(FIX / "single_line_text_driver.cc"), "-o", str(exe)], check=True)
            p = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
            self.assertIn("all checks passed", p.stdout)


@unittest.skipUnless(shutil.which("c++") and shutil.which("cmake") and shutil.which("ninja") and LVGL.exists()
                     and FONT.exists(), "requires C++/CMake/Ninja, LVGL and the xiaozhi fonts")
class ChatLabelTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = None
        if os.environ.get("SPUC_LVGL_HOST_BUILD"):
            base = Path(os.environ["SPUC_LVGL_HOST_BUILD"]) / "chat"
            base.mkdir(parents=True, exist_ok=True)
        else:
            cls.temporary = tempfile.TemporaryDirectory()
            base = Path(cls.temporary.name)
        # As the firmware's sdkconfig: large font format, default theme, the same break characters.
        conf = ("#ifndef LV_CONF_H\n#define LV_CONF_H\n#define LV_COLOR_DEPTH 16\n#define LV_MEM_SIZE (512U*1024U)\n"
                "#define LV_USE_OS LV_OS_NONE\n#define LV_USE_LOG 0\n#define LV_USE_THORVG_INTERNAL 0\n"
                "#define LV_FONT_FMT_TXT_LARGE 1\n#define LV_USE_THEME_DEFAULT 1\n"
                "#define LV_TXT_BREAK_CHARS \" ,.;:-_)}\"\n#endif\n")
        if not (base / "lv_conf.h").exists() or (base / "lv_conf.h").read_text() != conf:
            (base / "lv_conf.h").write_text(conf)
        sources = " ".join(f'"{s}"' for s in (FIX / "chat_label_driver.cc", EXPR / "eyes_renderer.cc",
                                              EXPR / "oval_renderer.cc", EXPR / "expression_model.cc", FONT))
        cmake = f'''cmake_minimum_required(VERSION 3.20)
project(chat_host C CXX)
set(CONFIG_LV_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_USE_THORVG_INTERNAL OFF CACHE BOOL "" FORCE)
set(LV_BUILD_CONF_PATH "${{CMAKE_CURRENT_SOURCE_DIR}}/lv_conf.h" CACHE STRING "" FORCE)
add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined)
add_link_options(-fsanitize=address,undefined)
add_subdirectory("{LVGL}" lvgl)
add_executable(chat_label {sources})
target_compile_features(chat_label PRIVATE cxx_std_20)
target_compile_options(chat_label PRIVATE -g)
target_include_directories(chat_label PRIVATE "{ROOT / 'main'}" "{BOARD}")
target_link_libraries(chat_label PRIVATE lvgl m)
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
        cls.binary = base / "build/chat_label"

    @classmethod
    def tearDownClass(cls):
        if cls.temporary:
            cls.temporary.cleanup()

    def run_case(self, mode, scenario):
        p = subprocess.run([str(self.binary), mode, scenario], capture_output=True, text=True, timeout=600,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
        self.assertEqual(p.returncode, 0, p.stdout[-3000:] + p.stderr[-3000:])
        self.assertIn(f"scenario {scenario} ok", p.stdout)
        return p.stdout

    def test_matrix_base_classic_oval(self):
        outputs = [self.run_case(m, "matrix") for m in ("base", "classic", "oval")]
        cases = [[l.split("|")[0:3] for l in o.splitlines() if l.startswith("CASE")] for o in outputs]
        self.assertEqual(cases[0], cases[1])  # the face behind the bar changes nothing
        self.assertEqual(cases[0], cases[2])

    def test_clipped_dots_are_pieces_of_the_real_letters(self):
        for m in ("base", "classic", "oval"):
            out = self.run_case(m, "fragments")
            self.assertIn("matching_full_text_px", out)

    def test_normalised_text_is_one_readable_line(self):
        for m in ("base", "oval"):
            self.run_case(m, "normalized")


if __name__ == "__main__":
    unittest.main()
