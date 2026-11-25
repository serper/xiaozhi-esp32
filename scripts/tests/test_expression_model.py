"""ExpressionModel (main/display/expression): host tests, no ESP-IDF, no LVGL, no audio.

The model is compiled natively with sanitizers and exercised by
scripts/tests/fixtures/expression_model_driver.cc. The source checks keep it independent of the
rest of the firmware: integer arithmetic only, no heap, no platform headers.
"""
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
EXPR = ROOT / "main/display/expression"
DRIVER = ROOT / "scripts/tests/fixtures/expression_model_driver.cc"
SOURCES = [EXPR / "expression_model.h", EXPR / "expression_model.cc"]


def code(path):
    text = path.read_text()
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//.*", "", text)


class SourceContractTests(unittest.TestCase):
    def test_integer_arithmetic_only(self):
        for path in SOURCES:
            self.assertIsNone(re.search(r"\b(float|double|long double)\b", code(path)), path.name)
            self.assertIsNone(re.search(r"\b(sinf?|cosf?|sqrtf?|powf?|lroundf?)\s*\(", code(path)), path.name)

    def test_no_heap_no_platform_headers(self):
        for path in SOURCES:
            c = code(path)
            for word in ("new ", "malloc", "calloc", "realloc", "heap_caps", "std::vector", "std::string",
                         "std::function", "std::map", "std::unique_ptr", "std::shared_ptr", "make_unique"):
                self.assertNotIn(word, c, f"{path.name}: {word}")
            includes = re.findall(r'#include\s+[<"]([^>"]+)[>"]', path.read_text())
            self.assertEqual(sorted(set(includes) - {"cstdint", "cstring", "device_state.h",
                                                     "display/expression/expression_model.h"}), [],
                             path.name)

    def test_no_dependency_on_audio_lvgl_or_the_application(self):
        for path in SOURCES:
            for word in ("lvgl", "lv_", "esp_", "freertos", "audio", "opus", "Application", "Board", "protocol",
                         "mutex", "atomic"):
                text = code(path).replace("kDeviceStateAudioTesting", "")  # a DeviceState value, not audio
                self.assertIsNone(re.search(word, text, re.I), f"{path.name}: {word}")

    def test_only_built_with_spuc_expressions(self):
        cmake = (ROOT / "main/CMakeLists.txt").read_text()
        guard = cmake[cmake.index("if(CONFIG_SPUC_EXPRESSIONS)"):]
        guard = guard[:guard.index("endif()")]
        self.assertIn("display/expression/expression_model.cc", guard)
        self.assertEqual(cmake.count("expression_model"), 1)


@unittest.skipUnless(shutil.which("c++"), "requires native C++")
class ModelTests(unittest.TestCase):
    def test_model_driver(self):
        with tempfile.TemporaryDirectory() as d:
            binary = Path(d) / "expression_model"
            subprocess.run(["c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                            "-I", str(ROOT / "main"), str(DRIVER), str(EXPR / "expression_model.cc"),
                            "-o", str(binary)], check=True)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=300)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("all checks passed", result.stdout)

    def test_builds_without_exceptions_or_rtti_like_the_firmware(self):
        with tempfile.TemporaryDirectory() as d:
            subprocess.run(["c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-fno-exceptions", "-fno-rtti",
                            "-Os", "-I", str(ROOT / "main"), "-c", str(EXPR / "expression_model.cc"),
                            "-o", str(Path(d) / "m.o")], check=True)


if __name__ == "__main__":
    unittest.main()
