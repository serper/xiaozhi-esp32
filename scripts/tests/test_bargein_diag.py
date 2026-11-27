"""Barge-in diagnostics (CONFIG_SPUC_BARGEIN_DIAG): pure model tests and source contracts.

  * audio/bargein_diag.h compiled for the host (UBSan, threads): RMS/dB of known signals,
    silence, saturation, frame aggregation flags, seqlock rings with wrap-around and loss,
    concurrent multi-producer events, cross-correlation (positive, negative, zero lags,
    polarity, edge, uncorrelated, silent, periodic and two-path ambiguity, bad arguments),
    the delay snapshot producer, 3 s history extraction with missing data, stop context.
  * contracts: off by default, only the diagnostic variant enables it, every hook is behind
    the flag, no logging and no blocking in the producers, reporting only in the 2K.2 task.
"""
import json
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / "main/audio/bargein_diag.h"
DRIVER = ROOT / "scripts/tests/fixtures/bargein_diag_driver.cc"
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
KCONFIG = ROOT / "main/Kconfig.projbuild"
VARIANT = "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4-bi"
BASE = "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4"
HOOKED = [
    ROOT / "main/application.cc", ROOT / "main/application.h", ROOT / "main/audio/audio_service.cc",
    ROOT / "main/audio/audio_service.h", ROOT / "main/audio/engines/afe_audio_engine.cc",
    BOARD / "dual_mic_i2s_audio_codec.cc", BOARD / "dual_mic_i2s_audio_codec.h",
    BOARD / "diag_2k2_report.cc",
]


def strip_flag(text):
    """Remove every #if CONFIG_SPUC_BARGEIN_DIAG ... #else/#endif block (nesting aware)."""
    out, depth, skipping, skip_depth = [], 0, False, 0
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("#if"):
            depth += 1
            if not skipping and "CONFIG_SPUC_BARGEIN_DIAG" in s:
                skipping, skip_depth = True, depth
                continue
        elif s.startswith("#else") and skipping and depth == skip_depth:
            skipping = False  # keep the #else branch (flag off)
            continue
        elif s.startswith("#endif"):
            if skipping and depth == skip_depth:
                skipping = False
                depth -= 1
                continue
            depth -= 1
        if not skipping:
            out.append(line)
    return "\n".join(out)


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class BargeinModelTests(unittest.TestCase):
    def test_model(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / "bi"
            subprocess.run(["c++", "-std=c++23", "-O1", "-Wall", "-Wextra", "-Werror", "-pthread",
                            "-fsanitize=undefined", "-fno-sanitize-recover=undefined",
                            "-I", str(ROOT / "main"), str(DRIVER), "-o", str(exe)], check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=120).stdout
            self.assertIn("bargein diag: all ok", out)


class BargeinContractTests(unittest.TestCase):
    def test_kconfig_off_by_default_and_variant(self):
        k = KCONFIG.read_text()
        block = k[k.index("config SPUC_BARGEIN_DIAG\n"):].split("\nconfig ", 1)[0]
        self.assertIn("default n\n", block)
        self.assertIn("depends on BOARD_TYPE_SPUC_S3_N16R8_DUALMIC_ST7789 && SPUC_ASYNC_CAPTURE && SPUC_DIAG_2K2", block)
        for name, lo, hi, default in (("SPUC_BARGEIN_DIAG_MIN_LAG", -256, 0, -32),
                                      ("SPUC_BARGEIN_DIAG_MAX_LAG", 16, 768, 160)):
            b = k[k.index(f"config {name}\n"):].split("\nconfig ", 1)[0]
            self.assertIn(f"range {lo} {hi}\n", b)
            self.assertIn(f"default {default}\n", b)
        builds = {b["name"]: b["sdkconfig_append"] for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        for name, opts in builds.items():
            self.assertEqual("CONFIG_SPUC_BARGEIN_DIAG=y" in opts, name == VARIANT, name)
        self.assertEqual(builds[VARIANT], builds[BASE] + ["CONFIG_SPUC_BARGEIN_DIAG=y"])

    def test_every_hook_is_behind_the_flag(self):
        for p in HOOKED:
            stripped = strip_flag(p.read_text())
            self.assertNotRegex(stripped, r"bargein|Bargein", p.name)

    def test_producers_never_log_or_block(self):
        header = HEADER.read_text()
        body = header.split("namespace bargein {", 1)[1]
        for bad in (r"ESP_LOG", r"printf", r"vTaskDelay", r"mutex", r"malloc", r"\bnew\s+\w+\s*[({]",
                    r"Semaphore", r"WaitBits"):
            self.assertNotRegex(body, bad, bad)
        for p in HOOKED:
            if p.name.startswith("diag_2k2_report"):
                continue
            text = p.read_text()
            for m in re.finditer(r"#if CONFIG_SPUC_BARGEIN_DIAG\n(.*?)#(?:else|endif)", text, re.S):
                body = m.group(1)
                self.assertNotRegex(body, r"ESP_LOG|vTaskDelay|xSemaphoreTake|\.wait\(|lock_guard|std::unique_lock<std::mutex> lock\(audio_queue_mutex_\);",
                                    f"{p.name}: {body[:80]}")
        service = (ROOT / "main/audio/audio_service.cc").read_text()
        ctx = service[service.index("bool AudioService::BargeinPlaybackContext"):]
        ctx = ctx[:ctx.index("\n}\n")]
        self.assertIn("std::try_to_lock", ctx)
        codec = (BOARD / "dual_mic_i2s_audio_codec.cc").read_text()
        hook = codec[codec.index("void DualMicI2sAudioCodec::BargeinBlock"):]
        hook = hook[:hook.index("\n}\n")]
        self.assertNotRegex(hook, r"ESP_LOG|portENTER_CRITICAL|vTaskDelay|stream_trace")

    def test_reporting_only_in_the_2k2_task_and_correlation_there(self):
        report = (BOARD / "diag_2k2_report.cc").read_text()
        self.assertIn("bi::Report(window_start_us);", report)
        self.assertIn("EstimateDelay(", report)
        self.assertIn("heap_caps_calloc(1, sizeof(bargein::Buffers), MALLOC_CAP_SPIRAM)", report)
        for p in HOOKED:
            if p.name.startswith("diag_2k2_report"):
                continue
            self.assertNotIn("EstimateDelay(", p.read_text(), p.name)
        codec = (BOARD / "dual_mic_i2s_audio_codec.cc").read_text()
        log = codec[codec.index("void DualMicI2sAudioCodec::LogDiagnostics()"):]
        log = log[:log.index("\n}\n")]
        self.assertNotIn("bargein", log)  # nothing on the Tmr Svc reporter

    def test_no_text_or_pcm_is_recorded(self):
        app = (ROOT / "main/application.cc").read_text()
        for m in re.finditer(r"#if CONFIG_SPUC_BARGEIN_DIAG\n(.*?)#endif", app, re.S):
            body = m.group(1)
            # text is only ever measured: every valuestring use is strlen(...) or strcmp(...)
            for use in re.finditer(r"(\w+)\((?:text|state)->valuestring|(\w+)\(state,", body):
                self.assertIn(use.group(1) or use.group(2), ("strlen", "strcmp", "BargeinTtsEvent"), body[:120])
            self.assertNotRegex(body, r"ESP_LOG")
        header = HEADER.read_text()
        self.assertNotIn("std::string", header)


if __name__ == "__main__":
    unittest.main()
