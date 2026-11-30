"""Turn diagnostic (CONFIG_SPUC_TURN_DIAG): synthetic model tests and source contracts.

  * audio/turn_diag.h compiled for the host (UBSan; and ThreadSanitizer for the rings and the
    concurrent producers), driven with synthetic timelines: energies per bin against an exact
    computation (full scale .. -80 dBFS), AFE energy/VAD/resets, rx/up counts and gaps across
    bins, seqlock consistency under a concurrent writer, SPSC drop, a Speaking turn cut after
    the downlink stopped (stop merged with the end of Speaking, rx age, window of 41 bins per
    series), an STT, control windows during uninterrupted Speaking, anchor queue/merge/late,
    close marks and the merged time order of the two event rings, repeated updates of the same
    bin under a concurrent reader (no mixed record accepted), rx producer changes (handover,
    overlap marked suspect, metrics invalidated, two really concurrent producers). Synthetic
    only: not physical
    evidence. ThreadSanitizer does not model atomic_thread_fence; the seqlock consistency check
    runs under it, but its memory-order argument rests on the C++ model, not on TSan.
  * contracts: off by default and enabled by no build variant; every hook is behind the flag;
    with the flag removed the hooked sources are byte-identical to the shadow-gate base
    (79225b98) except for non-turn-diag changes pinned one by one (exact diff sha256, owner test)
    in fixtures/authorized_base_changes.json, and the guarded turn-diag blocks are exactly those
    of the consolidated commit (699c1280); audio/shadow_gate.h is unchanged; shared words use
    loads/stores only (no
    read-modify-write, no 64-bit atomics); nothing is inserted between the AFE output and the
    encoder callback; producers never log, lock or allocate; no text, PCM or encoded payload is
    stored (lengths and sizes only); the buffers are published only by the 2K.2 reporter.
"""
import difflib
import hashlib
import json
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / "main/audio/turn_diag.h"
DRIVER = ROOT / "scripts/tests/fixtures/turn_diag_driver.cc"
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
KCONFIG = ROOT / "main/Kconfig.projbuild"
FLAG = "CONFIG_SPUC_TURN_DIAG"
PRODUCERS = [
    ROOT / "main/application.cc",
    ROOT / "main/audio/engines/afe_audio_engine.cc",
    BOARD / "dual_mic_i2s_audio_codec.cc",
    ROOT / "main/protocols/mqtt_protocol.cc",
    ROOT / "main/protocols/websocket_protocol.cc",
]
REPORTER = BOARD / "diag_2k2_report.cc"
HOOKED = PRODUCERS + [REPORTER]
BASE_COMMIT = "79225b98b26a873c1a612f319d47fa3a51c9368d"  # shadow gate (installed candidate)
TURN_DIAG_COMMIT = "699c1280077b08deb57bd77aae4c7518eea234e1"  # turn diagnostic (consolidated)
# Non-turn-diag changes to hooked sources, each pinned to its exact diff against BASE_COMMIT.
AUTHORIZED = ROOT / "scripts/tests/fixtures/authorized_base_changes.json"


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


def code_only(text):
    return re.sub(r"//[^\n]*", "", text)


def producer_part(header):
    """The header up to the reporter: everything a producer can execute."""
    return code_only(header.split("// Anchor reasons")[0])


def git_show(rel, commit=BASE_COMMIT):
    r = subprocess.run(["git", "show", f"{commit}:{rel}"], cwd=ROOT, capture_output=True,
                       text=True)
    return r


def base_diff(rel, base, text):
    """Unified diff (3 lines of context) from the base file to the flag-stripped source."""
    return "".join(difflib.unified_diff(base.splitlines(keepends=True),
                                        text.splitlines(keepends=True),
                                        fromfile=f"a/{rel}", tofile=f"b/{rel}"))


def authorized_base_changes():
    """{path: {"change", "diff_sha256"}} from AUTHORIZED; the file is optional (no changes)."""
    if not AUTHORIZED.exists():
        return {}
    data = json.loads(AUTHORIZED.read_text())
    if data.get("base_commit") != BASE_COMMIT:
        raise AssertionError(f"{AUTHORIZED.name}: base_commit is not {BASE_COMMIT}")
    files = {}
    for change in data["changes"]:
        for key in ("name", "owner_test", "doc", "files"):
            if not change.get(key):
                raise AssertionError(f"{AUTHORIZED.name}: change without {key}")
        for key in ("owner_test", "doc"):
            if not (ROOT / change[key]).is_file():
                raise AssertionError(f"{AUTHORIZED.name}: {change[key]} does not exist")
        for rel, entry in change["files"].items():
            if rel in files:
                raise AssertionError(f"{AUTHORIZED.name}: {rel} authorized twice")
            if not re.fullmatch(r"[0-9a-f]{64}", entry.get("diff_sha256", "")):
                raise AssertionError(f"{AUTHORIZED.name}: {rel} without diff_sha256")
            files[rel] = {"change": change["name"], "diff_sha256": entry["diff_sha256"]}
    return files


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class TurnDiagModelTests(unittest.TestCase):
    LABELS = ("energy", "afe", "net", "ring", "seqlock", "concurrency", "scenario", "anchors",
              "marks", "seqlock same bin", "rx overlap", "unpublished")

    def test_model(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / "td"
            subprocess.run(["c++", "-std=c++23", "-O1", "-Wall", "-Wextra", "-Werror", "-pthread",
                            "-fsanitize=undefined", "-fno-sanitize-recover=undefined",
                            "-I", str(ROOT / "main"), str(DRIVER), "-o", str(exe)], check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True,
                                 timeout=120).stdout
            self.assertIn("turn diag: all ok", out)
            for label in self.LABELS:
                self.assertIn(label + ": ok", out)

    def test_thread_sanitizer(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / "td_tsan"
            r = subprocess.run(["c++", "-std=c++23", "-O1", "-pthread", "-fsanitize=thread",
                                "-Wno-tsan", "-I", str(ROOT / "main"), str(DRIVER), "-o",
                                str(exe)], capture_output=True, text=True)
            if r.returncode != 0:
                self.skipTest("ThreadSanitizer not available: " + r.stderr[-200:])
            out = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
            self.assertEqual(out.returncode, 0, out.stderr[-2000:])
            self.assertNotIn("ThreadSanitizer", out.stderr)
            self.assertIn("turn diag: all ok", out.stdout)


class TurnDiagContractTests(unittest.TestCase):
    def test_shared_words_lock_free_without_rmw(self):
        h = HEADER.read_text()
        self.assertIn("ATOMIC_INT_LOCK_FREE >= 1 && ATOMIC_POINTER_LOCK_FREE >= 1", h)
        self.assertIn("alignof(std::atomic<uint32_t>) == 4", h)
        host = h[h.index("#if !defined(ESP_PLATFORM)"):]
        self.assertIn("std::atomic<uint32_t>::is_always_lock_free", host)
        self.assertIn("std::atomic<State*>::is_always_lock_free", h)
        code = code_only(h)
        ops = re.findall(r"\.(load|store|exchange|compare_exchange_\w+|fetch_\w+)\(", code)
        self.assertTrue(ops)
        self.assertEqual(set(ops), {"load", "store"}, ops)
        for bad in ("atomic<int64_t>", "atomic<uint64_t>", "atomic<long long>", "atomic<int64",
                    "fetch_add", "fetch_sub", "exchange(", "compare_exchange", "fetch_or",
                    "fetch_and", "++g_", "--g_", "atomic<bool>"):
            self.assertNotIn(bad, code, bad)
        # every atomic is a 4-byte word or a pointer
        for decl in re.findall(r"std::atomic<([^>]+)>", code):
            self.assertIn(decl.strip(), {"uint32_t", "const void*", "State*"}, decl)

    def test_kconfig_off_by_default_and_no_variant(self):
        k = KCONFIG.read_text()
        i = k.index("config SPUC_TURN_DIAG\n")
        block = k[i:k.index("\nconfig ", i + 1)]
        self.assertIn("default n", block)
        self.assertIn("SPUC_DIAG_2K2", block)
        self.assertNotIn("SPUC_SHADOW_GATE", block.split("help")[0])  # independent of the gate
        cfg = json.loads((BOARD / "config.json").read_text())
        for b in cfg["builds"]:
            self.assertNotIn(FLAG + "=y", b["sdkconfig_append"], b["name"])
        rel = ROOT / "docs/esp32s3-voice-v1.0/build-options.json"
        if rel.exists():
            self.assertNotIn(FLAG, rel.read_text())

    def test_flag_off_sources_identical_to_base(self):
        """With the flag removed every hooked source equals the shadow-gate base, except for
        changes outside turn-diag that are authorized one by one in AUTHORIZED: each is pinned
        to the exact unified diff (sha256) against the base and names its owner test. Any
        other difference, an altered authorized diff or a stale entry fails."""
        if shutil.which("git") is None:
            self.skipTest("git not available")
        authorized = authorized_base_changes()
        seen = set()
        for path in HOOKED + [KCONFIG]:
            rel = path.relative_to(ROOT).as_posix()
            r = git_show(rel)
            if r.returncode != 0:
                self.skipTest(f"base commit not available: {r.stderr.strip()}")
            text = path.read_text()
            if path == KCONFIG:
                i = text.index("config SPUC_TURN_DIAG\n")
                text = text[:i] + text[text.index("\nconfig ", i + 1) + 1:]
            else:
                text = strip_flag(text)
            if text == r.stdout:
                self.assertNotIn(rel, authorized, f"stale authorized change: {rel}")
                continue
            diff = base_diff(rel, r.stdout, text)
            digest = hashlib.sha256(diff.encode()).hexdigest()
            self.assertIn(rel, authorized, f"unauthorized change against the base:\n{diff}")
            self.assertEqual(digest, authorized[rel]["diff_sha256"],
                             f"{rel}: differs from the authorized change "
                             f"({authorized[rel]['change']}):\n{diff}")
            seen.add(rel)
        self.assertEqual(seen, set(authorized), "authorized change for a file not checked here")

    def test_turn_diag_blocks_identical_to_commit(self):
        """The guarded turn-diag code itself is exactly the consolidated commit's."""
        if shutil.which("git") is None:
            self.skipTest("git not available")
        for path in HOOKED:
            rel = path.relative_to(ROOT).as_posix()
            r = git_show(rel, TURN_DIAG_COMMIT)
            if r.returncode != 0:
                self.skipTest(f"turn-diag commit not available: {r.stderr.strip()}")
            self.assertEqual(guarded_blocks(path.read_text()), guarded_blocks(r.stdout), rel)
        r = git_show(HEADER.relative_to(ROOT).as_posix(), TURN_DIAG_COMMIT)
        self.assertEqual(HEADER.read_text(), r.stdout)

    def test_shadow_gate_untouched(self):
        if shutil.which("git") is None:
            self.skipTest("git not available")
        r = git_show("main/audio/shadow_gate.h")
        if r.returncode != 0:
            self.skipTest("base commit not available")
        self.assertEqual((ROOT / "main/audio/shadow_gate.h").read_text(), r.stdout)
        for path in HOOKED:
            for block in guarded_blocks(path.read_text()):
                self.assertNotIn("shadowgate", block, path.name)
        self.assertNotIn("shadow_gate", HEADER.read_text())

    def test_no_hook_between_afe_output_and_encoder(self):
        src = (ROOT / "main/audio/engines/afe_audio_engine.cc").read_text()
        body = src[src.index("void AfeAudioEngine::HandleVoiceResult"):]
        body = body[:body.index("\nvoid AfeAudioEngine::", 10)]
        loop_end = body.rindex("output_buffer_.erase(")
        hook = body.index("td->OnAfeOutput(")
        self.assertGreater(hook, loop_end, "OnAfeOutput must run after the frames were emitted")
        self.assertGreater(hook, body.index("sg->OnChunk("), "after the shadow gate")
        self.assertEqual(body.count("turndiag::"), 1)
        reset = src[src.index("void AfeAudioEngine::ApplyPendingReset"):]
        reset = reset[:reset.index("\nvoid AfeAudioEngine::", 10)]
        self.assertGreater(reset.index("td->OnAfeReset("), reset.index("reset_buffer(afe_data_)"))

    def test_send_loop_unchanged_with_hooks(self):
        src = (ROOT / "main/application.cc").read_text()
        loop = src[src.index("if (bits & MAIN_EVENT_SEND_AUDIO)"):]
        loop = loop[:loop.index("if (bits & MAIN_EVENT_WAKE_WORD_DETECTED)")]
        for block in guarded_blocks(loop):
            self.assertNotIn("SendAudio", block)
            self.assertNotIn("std::move", block)
            self.assertNotIn("PopPacket", block)
        # the size is read before the packet is moved into SendAudio
        self.assertLess(loop.index("td_bytes = packet->payload.size()"),
                        loop.index("protocol_->SendAudio(std::move(packet))"))

    def test_producers_never_log_lock_or_allocate(self):
        h = producer_part(HEADER.read_text())
        for bad in ("ESP_LOG", "printf", "malloc", "new ", "new(", "mutex", "vTaskDelay",
                    "xSemaphore", "portENTER_CRITICAL", "taskENTER_CRITICAL", "spinlock",
                    "std::string", "std::vector"):
            self.assertNotIn(bad, h, bad)
        for path in PRODUCERS:
            for block in guarded_blocks(path.read_text()):
                for bad in ("ESP_LOG", "printf", "malloc", "mutex", "vTaskDelay", "lock_guard",
                            "portENTER_CRITICAL", "std::string", "Schedule(", "atomic<int64"):
                    self.assertNotIn(bad, block, f"{path.name}: {bad}")

    def test_no_text_or_audio_payload_recorded(self):
        h = producer_part(HEADER.read_text())
        ev = h[h.index("struct Event {"):]
        ev = ev[:ev.index("};")]
        self.assertNotIn("char", ev)
        self.assertNotIn("*", ev)
        state = h[h.index("struct State {"):h.index("inline std::atomic<State*> g_td")]
        self.assertNotIn("int16_t>", state)  # no sample buffer: only sums
        self.assertNotIn("char", state)
        app = (ROOT / "main/application.cc").read_text()
        blocks = "\n".join(guarded_blocks(app))
        # text is only ever measured (strlen) or compared (strcmp), never copied or printed
        for m in re.finditer(r"valuestring", blocks):
            ctx = blocks[max(0, m.start() - 40):m.end() + 5]
            self.assertTrue("strlen(" in ctx or "strcmp(" in ctx or "? s->valuestring" in ctx
                            or "TurnDiagJson(type->valuestring" in ctx, ctx)
        self.assertNotIn("payload.data()", blocks)
        mqtt = "\n".join(guarded_blocks((ROOT / "main/protocols/mqtt_protocol.cc").read_text()))
        self.assertNotIn("session_id->valuestring)", mqtt.replace(
            "session_id_ == session_id->valuestring", ""))

    def test_published_only_by_reporter(self):
        for path in HOOKED:
            text = path.read_text()
            stores = text.count("g_td.store(")
            self.assertEqual(stores, 1 if path == REPORTER else 0, path.name)
        rep = "\n".join(guarded_blocks(REPORTER.read_text()))
        self.assertIn("td::Start();", REPORTER.read_text())
        self.assertIn("td::Report();", REPORTER.read_text())
        self.assertIn("MALLOC_CAP_SPIRAM", rep)

    def test_local_owner_registered_by_initialize(self):
        src = (ROOT / "main/application.cc").read_text()
        self.assertEqual(src.count("turndiag::SetLocalOwner("), 1)
        init = src[src.index("void Application::Initialize()"):]
        init = init[:init.index("\nvoid Application::", 10)]
        self.assertIn("turndiag::SetLocalOwner(xTaskGetCurrentTaskHandle())", init)
        self.assertLess(init.index("turndiag::SetLocalOwner("),
                        init.index("AddStateChangeListener"))
        # Initialize() and Run() run in the same task
        main = (ROOT / "main/main.cc").read_text()
        self.assertLess(main.index("app.Initialize();"), main.index("app.Run();"))
        h = code_only(HEADER.read_text())
        self.assertIn("return owner != nullptr && owner == task;", h)
        for path in HOOKED:
            if path.name != "application.cc":
                self.assertNotIn("SetLocalOwner", path.read_text(), path.name)

    @staticmethod
    def _body(text, signature):
        i = text.index(signature)
        j = text.index("\n    }\n", i)
        return text[i:j]

    def test_p1_seqlock_protocol(self):
        h = code_only(HEADER.read_text())
        ring = h[h.index("class BinRing"):h.index("class SpscRing")]
        pub = self._body(ring, "void Publish(")
        # writer: odd (strictly increasing, own previous value, no RMW), release fence, bin and
        # words, then the even value with release
        steps = ["const uint32_t writing = (s.seq.load(std::memory_order_relaxed) + 1u) | 1u;",
                 "s.seq.store(writing, std::memory_order_relaxed);",
                 "std::atomic_thread_fence(std::memory_order_release);",
                 "s.bin.store(bin, std::memory_order_relaxed);",
                 "s.w[i].store(v[i], std::memory_order_relaxed);",
                 "s.seq.store(writing + 1u, std::memory_order_release);"]
        at = [pub.index(x) for x in steps]
        self.assertEqual(at, sorted(at), "writer order")
        self.assertEqual(pub.count(".store("), 4)
        rd = self._body(ring, "Result Read(")
        steps = ["const uint32_t s1 = s.seq.load(std::memory_order_acquire);",
                 "if ((s1 & 1u) != 0)", "continue;", "if (s1 == 0)",
                 "const uint32_t b = s.bin.load(std::memory_order_relaxed);",
                 "v[i] = s.w[i].load(std::memory_order_relaxed);",
                 "std::atomic_thread_fence(std::memory_order_acquire);",
                 "const uint32_t s2 = s.seq.load(std::memory_order_relaxed);",
                 "if (s1 != s2)", "if (b == bin)"]
        at = [rd.index(x) for x in steps]
        self.assertEqual(at, sorted(at), "reader order")
        self.assertNotIn(".store(", rd)  # the reader never writes the slot
        self.assertNotIn("2 * bin", ring)  # the sequence is not derived from the bin
        self.assertIn("std::atomic<uint32_t> seq{0};", ring)
        self.assertIn("std::atomic<uint32_t> bin{0};", ring)

    def test_p2_rx_accumulators_atomic_and_overlap_marked(self):
        h = code_only(HEADER.read_text())
        acc = h[h.index("struct RxAcc {"):]
        acc = acc[:acc.index("\n    };")]
        for field in ("bin{kNone}", "count{0}", "bytes{0}", "max_gap{0}", "first_off{0}",
                      "last_off{0}", "last_ms{0}"):
            self.assertIn(field, acc)
        self.assertTrue(acc.strip().startswith("struct RxAcc {"))
        self.assertIn("std::atomic<uint32_t>", acc)
        self.assertIn("RxAcc rx_;", h)
        self.assertIn("std::atomic<const void*> rx_task_{nullptr};", h)
        self.assertNotIn("Net(rx_", h)
        onrx = self._body(h, "void OnRx(const void* task, int64_t t_us, size_t bytes, uint32_t prev_rx_ms)")
        # pre-check (producer change while the previous one was active) and post-check
        self.assertLess(onrx.index("rx_task_.load("), onrx.index("rx.Publish("))
        self.assertIn("AgeMs(now_ms, prev_rx_ms) < kRxHandoverMs", onrx)
        self.assertEqual(onrx.count("MarkRxSuspect(bin);"), 2)
        self.assertGreater(onrx.rindex("rx_task_.load("), onrx.index("rx.Publish("))
        self.assertIn("constexpr uint32_t kRxHandoverMs = 1000;", h)
        # every member access of the rx accumulator is an atomic load/store
        plain = [m.group(0) for m in re.finditer(r"\ba\.\w+\b(?!\.(?:load|store)\()", onrx)
                 if not re.search(r"(?:Add|Ld)\($", onrx[:m.start()])]
        self.assertEqual(plain, [])
        self.assertGreater(len(re.findall(r"\ba\.\w+\.(?:load|store)\(", onrx)), 8)
        # reporter: suspect bins are printed as "c" and rx metrics over them as -1
        rep = h[h.index("class Reporter"):]
        self.assertIn('snprintf(v, sizeof(v), "c");', rep)
        for m in ("sus_1s ? -1L", "sus_2s ? -1L", "sus_2s || rx_age == kNone ? -1L",
                  "since_ok && !sus_since"):
            self.assertIn(m, rep)
        self.assertIn("rxc=%lu", rep)
        self.assertIn("rxsw=%lu/%lu", rep)
        app = (ROOT / "main/application.cc").read_text()
        self.assertIn("turndiag::OnRx(xTaskGetCurrentTaskHandle(), esp_timer_get_time(),", app)

    def test_p3_stack_line_uses_existing_snapshot(self):
        blocks = "\n".join(guarded_blocks(REPORTER.read_text()))
        self.assertIn('"td-hwm udp=%ld/%ld n=%u mqtt=%ld"', blocks)
        self.assertIn("statuses[i].usStackHighWaterMark", blocks)
        self.assertIn('"udp_receive"', blocks)
        self.assertIn('"mqtt_task"', blocks)
        for bad in ("uxTaskGetSystemState", "uxTaskGetStackHighWaterMark", "vTaskGetInfo",
                    "heap_caps_malloc"):
            self.assertNotIn(bad, blocks, bad)  # no extra scan, no new allocation
        text = REPORTER.read_text()
        td = text[text.index("namespace td {"):text.index("}  // namespace td")]
        self.assertIn("#if CONFIG_SPUC_AFE_RECOVERY_EPISODE", td)  # status_count exists there
        self.assertLess(text.index("void PutCpu()"), text.index("namespace td {"))

    def test_p4_listening_mode_read_only_by_owner(self):
        src = (ROOT / "main/application.cc").read_text()
        blocks = [b for b in guarded_blocks(src) if "turndiag::OnState(" in b]
        self.assertEqual(len(blocks), 1)
        self.assertIn("turndiag::LocalOwner(td_task) ? uint8_t(listening_mode_) : 0", blocks[0])
        self.assertEqual(blocks[0].count("listening_mode_"), 2)  # the comment and the guarded read
        self.assertEqual("\n".join(guarded_blocks(src)).count("listening_mode_"), 2)

    def test_p5_goodbye_does_not_read_session_id(self):
        mqtt = "\n".join(guarded_blocks((ROOT / "main/protocols/mqtt_protocol.cc").read_text()))
        self.assertIn("turndiag::kGoodbye, 0,", mqtt)
        self.assertNotIn("session_id_ ==", mqtt)
        self.assertNotIn("session_id->valuestring", mqtt)
        h = HEADER.read_text()
        self.assertNotIn("a = 1 if the session id matched", h)

    def test_does_not_touch_audio_controls(self):
        for path in PRODUCERS:
            for block in guarded_blocks(path.read_text()):
                for forbidden in ("output_callback_", "PushTaskToEncodeQueue", "PushPacketTo",
                                  "reset_buffer", "enable_aec", "disable_aec", "set_vad",
                                  "AUDIO_REFERENCE_DELAY_US", "staged_mmr_", "reset_pending_",
                                  "SetDeviceState", "CloseAudioChannel", "SendText"):
                    self.assertNotIn(forbidden, block, f"{path.name}: {forbidden}")


if __name__ == "__main__":
    unittest.main()
