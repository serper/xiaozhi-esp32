"""Shadow uplink gate (CONFIG_SPUC_SHADOW_GATE): synthetic model tests and source contracts.

  * audio/shadow_gate.h compiled for the host (UBSan; and ThreadSanitizer for the ring),
    driven with synthetic VAD sequences: echo residual without intervention, near voice during
    playback, short commands, soft/intermittent voice, queue head with VAD on while the incoming
    frame is silent, reopenings with a delay pending, rapid Speaking/Listening changes, AFE
    resets and fetch gaps, coverage of the start, and a random mix checked by an independent
    transmitter checker (one frame per slot, order, no duplicate, drops only of VAD-off frames
    with the gate closed, rewinds only over silenced frames); the SPSC event ring and the
    32-bit reference age (none, cap, future, wrap). Synthetic only: not physical evidence.
  * contracts: off by default and enabled by no build variant; every hook is behind the flag;
    shared words are lock-free (static_assert), with loads/stores only (no read-modify-write,
    no 64-bit atomics);
    with the flag removed the hooked sources are byte-identical to the stable base; nothing is
    inserted between the AFE output and the encoder callback; producers never log, lock or
    allocate; the engine is published only by the 2K.2 reporter, which is the only printer.
"""
import json
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / "main/audio/shadow_gate.h"
DRIVER = ROOT / "scripts/tests/fixtures/shadow_gate_driver.cc"
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
KCONFIG = ROOT / "main/Kconfig.projbuild"
FLAG = "CONFIG_SPUC_SHADOW_GATE"
HOOKED = [
    ROOT / "main/application.cc",
    ROOT / "main/audio/engines/afe_audio_engine.cc",
    BOARD / "dual_mic_i2s_audio_codec.cc",
    BOARD / "diag_2k2_report.cc",
]
BASE_COMMIT = "bae533bcf674dfdde6f38995f70eb4f948ba6bb9"  # rel1 source


def strip_flag(text, flag=FLAG):
    """Remove every #if <flag> ... #endif block (nesting aware), keeping any #else branch."""
    out, depth, skipping, skip_depth = [], 0, False, 0
    for line in text.splitlines(keepends=True):
        s = line.strip()
        if s.startswith("#if"):
            depth += 1
            if not skipping and flag in s:
                skipping, skip_depth = True, depth
                continue
        elif s.startswith("#else") and skipping and depth == skip_depth:
            skipping = False
            continue
        elif s.startswith("#endif"):
            if skipping and depth == skip_depth:
                skipping = False
                depth -= 1
                continue
            depth -= 1
        if not skipping:
            out.append(line)
    return "".join(out)


def guarded_blocks(text, flag=FLAG):
    blocks, cur, depth, inside, d0 = [], [], 0, False, 0
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("#if"):
            depth += 1
            if not inside and flag in s:
                inside, d0, cur = True, depth, []
                continue
        elif s.startswith("#endif"):
            if inside and depth == d0:
                inside = False
                blocks.append("\n".join(cur))
                depth -= 1
                continue
            depth -= 1
        if inside:
            cur.append(line)
    return blocks


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class ShadowGateModelTests(unittest.TestCase):
    def test_model(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / "sg"
            subprocess.run(["c++", "-std=c++23", "-O1", "-Wall", "-Wextra", "-Werror", "-pthread",
                            "-fsanitize=undefined", "-fno-sanitize-recover=undefined",
                            "-I", str(ROOT / "main"), str(DRIVER), "-o", str(exe)], check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True,
                                 timeout=120).stdout
            self.assertIn("shadow gate: all ok", out)
            for label in ("echo residual", "near voice", "short commands", "soft/intermittent",
                          "head VAD on, incoming silent", "reopen", "state changes",
                          "discontinuities", "coverage", "cadence", "ring", "reference age"):
                self.assertIn(label + ":", out)


    def test_thread_sanitizer(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / "sg_tsan"
            r = subprocess.run(["c++", "-std=c++23", "-O1", "-pthread", "-fsanitize=thread",
                                "-I", str(ROOT / "main"), str(DRIVER), "-o", str(exe)],
                               capture_output=True, text=True)
            if r.returncode != 0:
                self.skipTest("ThreadSanitizer not available: " + r.stderr[-200:])
            out = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
            self.assertEqual(out.returncode, 0, out.stderr[-2000:])
            self.assertNotIn("ThreadSanitizer", out.stderr)
            self.assertIn("shadow gate: all ok", out.stdout)


class ShadowGateContractTests(unittest.TestCase):
    def test_shared_words_lock_free_without_rmw(self):
        h = HEADER.read_text()
        # target: ">= 1" (sometimes lock-free under the S32C1I SPIRAM workaround) plus size and
        # alignment; host: always lock-free. The load/store-only rule below is the real contract.
        self.assertIn("ATOMIC_INT_LOCK_FREE >= 1 && ATOMIC_BOOL_LOCK_FREE >= 1", h)
        self.assertIn("ATOMIC_POINTER_LOCK_FREE >= 1", h)
        self.assertIn("alignof(std::atomic<uint32_t>) == 4", h)
        host = h[h.index("#if !defined(ESP_PLATFORM)"):]
        self.assertIn("std::atomic<uint32_t>::is_always_lock_free", host)
        self.assertIn("std::atomic<Engine*>::is_always_lock_free", host)
        code = re.sub(r"//[^\n]*", "", h)
        ops = re.findall(r"\.(load|store|exchange|compare_exchange_\w+|fetch_\w+)\(", code)
        self.assertTrue(ops)
        self.assertEqual(set(ops), {"load", "store"}, ops)
        for bad in ("atomic<int64_t>", "atomic<uint64_t>", "atomic<long long>", "fetch_add",
                    "fetch_sub", "exchange(", "compare_exchange", "fetch_or", "fetch_and"):
            self.assertNotIn(bad, h, bad)
        self.assertIn("inline std::atomic<uint32_t> g_ref_last_ms{kRefNone};", h)

    def test_kconfig_off_by_default_and_no_variant(self):
        k = KCONFIG.read_text()
        i = k.index("config SPUC_SHADOW_GATE\n")
        block = k[i:k.index("\nconfig ", i + 1)]
        self.assertIn("default n", block)
        self.assertIn("SPUC_DIAG_2K2", block)
        cfg = json.loads((BOARD / "config.json").read_text())
        for b in cfg["builds"]:
            self.assertNotIn(FLAG + "=y", b["sdkconfig_append"], b["name"])

    def test_flag_off_sources_identical_to_base(self):
        if shutil.which("git") is None:
            self.skipTest("git not available")
        for path in HOOKED:
            rel = path.relative_to(ROOT).as_posix()
            r = subprocess.run(["git", "show", f"{BASE_COMMIT}:{rel}"], cwd=ROOT,
                               capture_output=True, text=True)
            if r.returncode != 0:
                self.skipTest(f"base commit not available: {r.stderr.strip()}")
            # the turn diagnostic (independent flag) is stripped as well
            text = strip_flag(strip_flag(path.read_text()), "CONFIG_SPUC_TURN_DIAG")
            self.assertEqual(text, r.stdout, rel)

    def test_no_hook_between_afe_output_and_encoder(self):
        src = (ROOT / "main/audio/engines/afe_audio_engine.cc").read_text()
        body = src[src.index("void AfeAudioEngine::HandleVoiceResult"):]
        body = body[:body.index("\nvoid AfeAudioEngine::", 10)]
        loop_end = body.rindex("output_buffer_.erase(")
        chunk_hook = body.index("sg->OnChunk(")
        self.assertGreater(chunk_hook, loop_end, "OnChunk must run after the frames were emitted")
        # the only other hook in this function only follows the existing output-buffer reset
        self.assertEqual(body.count("shadowgate::g_engine"), 2)

    def test_producers_never_log_lock_or_allocate(self):
        h = re.sub(r"//[^\n]*", "", HEADER.read_text())  # code only, without comments
        for bad in ("ESP_LOG", "printf", "malloc", "new ", "new(", "mutex", "vTaskDelay",
                    "xSemaphore", "portENTER_CRITICAL", "taskENTER_CRITICAL", "spinlock"):
            self.assertNotIn(bad, h.split("inline const char* KindName")[0], bad)
        for path in HOOKED[:3]:
            for block in guarded_blocks(path.read_text()):
                for bad in ("ESP_LOG", "printf", "malloc", "mutex", "vTaskDelay",
                            "portENTER_CRITICAL", "int64_t> ", "atomic<int64"):
                    self.assertNotIn(bad, block, f"{path.name}: {bad}")

    def test_engine_published_only_by_reporter(self):
        for path in HOOKED:
            text = path.read_text()
            stores = text.count("g_engine.store(")
            self.assertEqual(stores, 1 if path.name == "diag_2k2_report.cc" else 0, path.name)
        rep = (BOARD / "diag_2k2_report.cc").read_text()
        self.assertIn("sg::Start();", rep)
        self.assertIn("sg::Report();", rep)
        self.assertIn("MALLOC_CAP_SPIRAM", "\n".join(guarded_blocks(rep)))

    def test_does_not_touch_audio_controls(self):
        for path in HOOKED[:3]:
            for block in guarded_blocks(path.read_text()):
                for forbidden in ("output_callback_", "PushTaskToEncodeQueue", "SendAudio",
                                  "reset_buffer", "enable_aec", "disable_aec", "set_vad",
                                  "AUDIO_REFERENCE_DELAY_US", "staged_mmr_", "reset_pending_"):
                    self.assertNotIn(forbidden, block, f"{path.name}: {forbidden}")


if __name__ == "__main__":
    unittest.main()
