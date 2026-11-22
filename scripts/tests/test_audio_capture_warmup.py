"""Compile the production input task: warm-up must consume PCM, not pause DMA."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_audio_output_cancel import method

ROOT = Path(__file__).resolve().parents[2]


def render_driver(source):
    template = (ROOT / "scripts/tests/fixtures/audio_input_warmup_driver.cc").read_text()
    return template.replace("// @METHOD@", method(source, "void AudioService::AudioInputTask()"))


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class AudioCaptureWarmupTest(unittest.TestCase):
    def test_warmup_drains_120ms_for_mono_and_mmr_without_stopping_rx(self):
        driver = render_driver((ROOT / "main/audio/audio_service.cc").read_text())
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "input.cc"
            binary = Path(directory) / "input-test"
            source.write_text(driver)
            for asynchronous in (0,1):
                self.compile_and_run(source,binary,asynchronous)

    def compile_and_run(self, source, binary, asynchronous):
            subprocess.run([
                "c++", f"-DCONFIG_SPUC_ASYNC_CAPTURE={asynchronous}", "-std=c++23", "-Wall", "-Wextra", "-Werror", "-pthread",
                "-fsanitize=undefined", "-fno-sanitize-recover=undefined",
                str(source), "-o", str(binary),
            ], check=True)
            for channels in (1, 3):
                with self.subTest(channels=channels):
                    subprocess.run([str(binary), str(channels)], check=True, timeout=10)
