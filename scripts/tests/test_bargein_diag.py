"""Barge-in diagnostics (CONFIG_SPUC_BARGEIN_DIAG): pure model tests and source contracts.

  * audio/bargein_diag.h compiled for the host (UBSan, threads): RMS/dB of known signals,
    silence, saturation, frame aggregation flags, seqlock rings with wrap-around and loss,
    concurrent multi-producer events, cross-correlation (positive, negative, zero lags,
    polarity, edge, uncorrelated, silent, periodic and two-path ambiguity, bad arguments),
    the delay snapshot producer, 3 s history extraction with missing data, stop context;
    revision 2: microphone DC/AC statistics, pre-emphasis, raw-energy gate, armed snapshot,
    VAD aggregation and per-bin VAD history, and the offline delay evaluation (synthetic
    speech, SNRs, multipath, known delays: revision 1 vs each change vs revision 2).
  * contracts: off by default, only the diagnostic variant enables it, every hook is behind
    the flag, no logging and no blocking in the producers, reporting only in the 2K.2 task,
    snapshot requested only while Speaking and never queued behind a late report.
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
EVAL = ROOT / "scripts/tests/fixtures/bargein_delay_eval.cc"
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

    def test_delay_evaluation_revision2(self):
        """Synthetic speech, several SNRs, multipath and known delays: revision 2 (pre-emphasis,
        guard 48) against revision 1 and each change alone (quick mode of the offline tool)."""
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / "eval"
            subprocess.run(["c++", "-std=c++23", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "main"), str(EVAL), "-o", str(exe)], check=True)
            out = subprocess.run([str(exe), "--quick"], check=True, capture_output=True, text=True,
                                 timeout=300).stdout
        m = re.search(r"SUMMARY (.*)", out)
        self.assertIsNotNone(m, out[-2000:])
        s = {k: float(v) for k, v in re.findall(r"(\w+)=([\d.]+)", m.group(1))}
        self.assertGreaterEqual(s["r2_ok"], 2 * s["r1_ok"], s)   # valid and correct
        self.assertLessEqual(s["r2_false"], 2.0, s)               # valid but wrong, in range
        self.assertGreater(s["pre_ok"], s["r1_ok"], s)            # each change measured alone
        self.assertIn("host time r2", out)


class BargeinContractTests(unittest.TestCase):
    def test_kconfig_off_by_default_and_variant(self):
        k = KCONFIG.read_text()
        block = k[k.index("config SPUC_BARGEIN_DIAG\n"):].split("\nconfig ", 1)[0]
        self.assertIn("default n\n", block)
        self.assertIn("depends on BOARD_TYPE_SPUC_S3_N16R8_DUALMIC_ST7789 && SPUC_ASYNC_CAPTURE && SPUC_DIAG_2K2", block)
        for name, lo, hi, default in (("SPUC_BARGEIN_DIAG_MIN_LAG", -256, 0, -32),
                                      ("SPUC_BARGEIN_DIAG_MAX_LAG", 16, 768, 160),
                                      ("SPUC_BARGEIN_DIAG_GUARD", 4, 96, 48)):
            b = k[k.index(f"config {name}\n"):].split("\nconfig ", 1)[0]
            self.assertIn(f"range {lo} {hi}\n", b)
            self.assertIn(f"default {default}\n", b)
        for name, default in (("SPUC_BARGEIN_DIAG_PREEMPHASIS", "y"),
                              ("SPUC_BARGEIN_DIAG_REPORTER_CORE1", "n")):
            b = k[k.index(f"config {name}\n"):].split("\nconfig ", 1)[0]
            self.assertIn("depends on SPUC_BARGEIN_DIAG\n", b)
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

    def test_revision2_reporter_policy(self):
        report = (BOARD / "diag_2k2_report.cc").read_text()
        bi = report[report.index("namespace bi {"):report.index("}  // namespace bi")]
        # snapshot requested only while Speaking, armed on playback, withdrawn otherwise
        self.assertIn("if (last_state == kDeviceStateSpeaking) {", bi)
        self.assertIn("b->snapshot.Request(arm_mean_square)", bi)
        self.assertIn("b->snapshot.Cancel()", bi)
        # a late report skips the estimate instead of queueing it
        self.assertIn("if (late_ms > kLateSkipMs) {", bi)
        # VAD transitions aggregated per window, detail only in the snapshots
        self.assertIn("if (e.kind == bargein::kVad) {", bi)
        self.assertIn("ExtractVad(b.events", bi)
        # window length and microphone DC / AC statistics are reported
        self.assertIn("win=%lu late=%lu", bi)
        self.assertIn("ExtractMicStats(b->frames", bi)
        # pre-emphasis works on the reporter's own copy, never on the snapshot or the PCM
        self.assertIn("b->work.data(), b->work.size()", bi)
        header = HEADER.read_text()
        est = header[header.index("inline DelayEstimate EstimateDelay("):]
        est = est[:est.index("\n}\n")]
        self.assertIn("const int16_t* ref, const int16_t* mic", est)
        codec = (BOARD / "dual_mic_i2s_audio_codec.cc").read_text()
        hook = codec[codec.index("void DualMicI2sAudioCodec::BargeinBlock"):]
        hook = hook[:hook.index("\n}\n")]
        self.assertNotIn("PreEmphasis", hook)
        self.assertIn("LastBlockRefMeanSquare()", hook)
        # pinning is an opt-in evaluation option
        self.assertIn("#if CONFIG_SPUC_BARGEIN_DIAG_REPORTER_CORE1", report)

    def test_revision3_onset_instrumentation_is_read_only_and_bounded(self):
        engine = (ROOT / "main/audio/engines/afe_audio_engine.cc").read_text()
        hv = engine[engine.index("void AfeAudioEngine::HandleVoiceResult"):]
        hv = hv[:hv.index("\n}\n")]
        start = hv.index("#if CONFIG_SPUC_BARGEIN_DIAG")
        block = hv[start:hv.index("#endif", start)]
        self.assertIn("bargein::OnFetch(", block)
        # raw_data is only tested for presence, never dereferenced or passed on
        self.assertIn("result->raw_data != nullptr", block)
        self.assertNotRegex(block, r"result->raw_data\s*\[|\*\s*result->raw_data|result->raw_data\s*,")
        self.assertNotRegex(block, r"result->\w+\s*=[^=]")  # the fetch result is never written
        self.assertIn("void AfeAudioEngine::HandleVoiceResult(const afe_fetch_result_t* result)", engine)
        # the AFE creation mark follows a successful create and geometry check
        create = engine[engine.index("create_from_config(afe_config)"):engine.index("AFE geometry feed=")]
        self.assertIn("bargein::OnAfeCreated(esp_timer_get_time());", create)
        self.assertLess(create.index("AFE feed/fetch geometry differs"), create.index("OnAfeCreated"))
        header = HEADER.read_text()
        self.assertIn("inline void OnFetch(int64_t t_us, const int16_t* out", header)
        codec = (BOARD / "dual_mic_i2s_audio_codec.cc").read_text()
        hook = codec[codec.index("void DualMicI2sAudioCodec::BargeinBlock"):]
        hook = hook[:hook.index("\n}\n")]
        self.assertIn("bargein_onsets_.Update(", hook)
        self.assertIn("bargein::kPlayOnset", hook)
        report = (BOARD / "diag_2k2_report.cc").read_text()
        bi = report[report.index("namespace bi {"):report.index("}  // namespace bi")]
        self.assertIn("i < kMaxOnsetDumpsPerReport && pending_onsets.PopDue(now, o)", bi)
        self.assertIn("pending_onsets.Add(onset_classifier.Classify(e))", bi)
        self.assertIn("kCapacity = 4", header)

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
