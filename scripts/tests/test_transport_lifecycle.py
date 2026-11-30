"""Transport receive-task lifecycle (EspUdp fix in the vendored third_party/esp-ml307).

  * The production EspUdp/EspTcp sources are compiled for the host with their socket calls
    renamed to a fake lwIP-like socket layer (lowest-free descriptor reuse, close() waking a
    pending recv() and reserving the number until it returns, SO_RCVTIMEO) and FreeRTOS stubs
    (tasks = threads, scaled time: 1 target tick = 1 ms here). One scenario per process.
  * Fixed build (vendored, patched sources) under ASan+UBSan and ThreadSanitizer: normal close,
    receive timeout, a callback blocked past the stop wait, no callback after Disconnect(),
    immediate reopen, two receiver generations, descriptor reuse by another service (with and
    without data); a protocol model mirroring MqttProtocol's receive gate (the real
    main/protocols/receive_gate.h): destroyed idle, while a callback is blocked in the sink (no
    wait on it, no fail stop), while a section is briefly inside the gate (waited for), and
    while one stays inside it (the only fail stop left); reopen refused, repeatedly, while the
    previous callback runs; 100 open/close cycles; receiver cap exhaustion (bounded refusal and
    recovery) and rapid reconnects; final release only after the last task.
  * Upstream build (the 3.8.2 sources, kept verbatim under fixtures/upstream) reproduces the
    defects: heap-use-after-free after the 10 s join expires, a datagram read from a reused
    descriptor, use-after-free of the protocol object. EspTcp (WebSocket) is not fixed: the
    same scenario reproduces its use-after-free in both builds.
  * Contracts: override_path in main/idf_component.yml, vendored files identical to the
    registry checksums except the three patched ones (each with an Apache-2.0 modification
    notice, listed in VENDORED.md), no fd close outside ~Receiver, no unbounded wait, receiver
    cap checked before any socket is created, the UDP callback reaches MqttProtocol only
    through the gate and the destructor closes it before releasing anything.
Synthetic, host-only: lwIP and FreeRTOS behaviour is modelled, not run.
"""
import hashlib
import json
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FIX = ROOT / "scripts/tests/fixtures/transport_lifecycle"
VENDOR = ROOT / "third_party/esp-ml307"
PATCHED = {"src/esp/esp_udp.cc", "src/esp/esp_udp.h", "include/udp.h"}
RENAME = ["-D%s=fake_%s" % (n, n) for n in (
    "socket", "recv", "send", "close", "setsockopt", "getsockopt", "connect", "fcntl",
    "select", "shutdown", "getaddrinfo", "freeaddrinfo")]
SCENARIOS_COMMON = ["normal_close", "recv_timeout", "wait_expiry", "reopen_immediately",
                    "two_generations", "fd_reuse", "fd_reuse_block", "protocol_destroy_idle",
                    "protocol_destroy_blocked", "tcp_normal_close", "tcp_blocked_callback"]
SCENARIOS_FIXED_ONLY = ["blocked_callback_quiesce", "protocol_reopen_while_busy",
                        "protocol_destroy_in_section", "protocol_destroy_short_section",
                        "protocol_cycles", "udp_cap_exhaustion", "udp_concurrent_close",
                        "udp_rapid_reopen"]
# protocol_destroy_in_section: a section stuck inside the receive gate past its wait is the
# only remaining fail stop (deadlock-level). tcp_blocked_callback: EspTcp is not fixed.
EXPECTED_DEFECTS_FIXED = {"protocol_destroy_in_section": "failstop",
                          "tcp_blocked_callback": "uaf"}
EXPECTED_DEFECTS_UPSTREAM = {"wait_expiry": "uaf", "fd_reuse": "stolen",
                             "fd_reuse_block": "uaf", "protocol_destroy_blocked": "uaf",
                             "tcp_blocked_callback": "uaf"}


def compiler():
    return shutil.which("c++")


def build(tmp, impl, sanitizer):
    cxx = compiler()
    if impl == "fixed":
        inc = ["-DTRANSPORT_FIXED=1", "-I", str(FIX / "stubs"), "-I", str(VENDOR / "include"),
               "-I", str(VENDOR / "src/esp")]
        udp = VENDOR / "src/esp/esp_udp.cc"
    else:
        inc = ["-DTRANSPORT_FIXED=0", "-I", str(FIX / "stubs"), "-I", str(FIX / "upstream/include"),
               "-I", str(FIX / "upstream/src/esp"), "-I", str(VENDOR / "include"),
               "-I", str(VENDOR / "src/esp")]
        udp = FIX / "upstream/src/esp/esp_udp.cc"
    flags = ["-std=c++23", "-g", "-O1", "-pthread", "-fno-omit-frame-pointer",
             "-U_FORTIFY_SOURCE", "-D_FORTIFY_SOURCE=0"]
    flags += (["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"]
              if sanitizer == "asan" else ["-fsanitize=thread"])
    objs = []
    for name, src, ren in (("udp", udp, True), ("tcp", VENDOR / "src/esp/esp_tcp.cc", True),
                           ("fake", FIX / "fake_net.cc", False), ("driver", FIX / "driver.cc", False)):
        obj = Path(tmp) / f"{impl}-{sanitizer}-{name}.o"
        extra = ["-I", str(ROOT / "main/protocols")] if name == "driver" else []
        cmd = [cxx, *flags, "-Wall", "-Wextra", "-Werror", "-c", *(RENAME if ren else []), *inc,
               *extra, str(src), "-o", str(obj)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise AssertionError(" ".join(cmd) + "\n" + r.stderr[-3000:])
        objs.append(str(obj))
    exe = Path(tmp) / f"tl-{impl}-{sanitizer}"
    r = subprocess.run([cxx, *flags, *objs, "-o", str(exe)], capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError(r.stderr[-3000:])
    return exe


def run(exe, scenario):
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:abort_on_error=0",
               TSAN_OPTIONS="halt_on_error=0")
    return subprocess.run([str(exe), scenario], capture_output=True, text=True, timeout=60,
                          env=env)


def outcome(r, scenario):
    if "heap-use-after-free" in r.stderr:
        return "uaf"
    if "fail-stop" in r.stderr and r.returncode != 0:
        return "failstop"
    m = re.search(r"stolen=(\d+)", r.stdout)
    if m and int(m.group(1)) > 0:
        return "stolen"
    if r.returncode == 0 and f"{scenario}: ok" in r.stdout:
        return "ok"
    return f"rc={r.returncode} out={r.stdout[-300:]!r} err={r.stderr[-1500:]!r}"


@unittest.skipUnless(compiler(), "requires a host C++ compiler")
class TransportLifecycleModelTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.fixed = build(cls.tmp.name, "fixed", "asan")
        cls.upstream = build(cls.tmp.name, "upstream", "asan")

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_fixed_asan_ubsan(self):
        for s in SCENARIOS_COMMON + SCENARIOS_FIXED_ONLY:
            with self.subTest(scenario=s):
                got = outcome(run(self.fixed, s), s)
                self.assertEqual(got, EXPECTED_DEFECTS_FIXED.get(s, "ok"))

    def test_upstream_reproduces_defects(self):
        for s in SCENARIOS_COMMON:
            with self.subTest(scenario=s):
                got = outcome(run(self.upstream, s), s)
                self.assertEqual(got, EXPECTED_DEFECTS_UPSTREAM.get(s, "ok"))

    def test_fixed_thread_sanitizer(self):
        try:
            exe = build(self.tmp.name, "fixed", "tsan")
        except AssertionError as e:
            self.skipTest("ThreadSanitizer not available: " + str(e)[-200:])
        for s in SCENARIOS_COMMON + SCENARIOS_FIXED_ONLY:
            if s in EXPECTED_DEFECTS_FIXED:
                continue
            with self.subTest(scenario=s):
                r = run(exe, s)
                self.assertNotIn("WARNING: ThreadSanitizer", r.stderr, r.stderr[-3000:])
                self.assertEqual(outcome(r, s), "ok")


def code_only(text):
    return re.sub(r"//[^\n]*", "", text)


class TransportLifecycleContractTests(unittest.TestCase):
    def test_component_override(self):
        manifest = (ROOT / "main/idf_component.yml").read_text()
        block = manifest[manifest.index("  78/esp-ml307:"):]
        block = block[:block.index("\n  78/uart-uhci")]
        self.assertIn("version: 3.8.2", block)
        self.assertIn("override_path: ../third_party/esp-ml307", block)
        meta = (VENDOR / "idf_component.yml").read_text()
        self.assertIn("version: 3.8.2", meta)
        self.assertIn("commit_sha: dea6251764e696ca52658c552f95db1ff60b7c07", meta)

    def test_vendored_files_match_registry_except_patch(self):
        sums = json.loads((VENDOR / "UPSTREAM_CHECKSUMS.json").read_text())
        changed = set()
        for f in sums["files"]:
            data = (VENDOR / f["path"]).read_bytes()
            if hashlib.sha256(data).hexdigest() != f["hash"]:
                changed.add(f["path"])
        self.assertEqual(changed, PATCHED)
        listed = {f["path"] for f in sums["files"]} | {"UPSTREAM_CHECKSUMS.json", "VENDORED.md"}
        present = {p.relative_to(VENDOR).as_posix() for p in VENDOR.rglob("*") if p.is_file()}
        self.assertEqual(present, listed)
        # Apache-2.0 4(b): every modified file says so, and VENDORED.md lists exactly them
        vendored = (VENDOR / "VENDORED.md").read_text()
        self.assertIn("commit `dea6251764e696ca52658c552f95db1ff60b7c07`", vendored)
        listed_modified = set(re.findall(r"^\| `([^`]+)` \|", vendored, re.M))
        self.assertEqual(listed_modified, PATCHED)
        for rel in PATCHED:
            self.assertTrue((VENDOR / rel).read_text().startswith(
                "// MODIFIED FILE (Apache License 2.0, section 4(b))"), rel)
        for f in sums["files"]:
            if f["path"] not in PATCHED and f["path"].endswith((".h", ".cc", ".c")):
                self.assertNotIn("MODIFIED FILE", (VENDOR / f["path"]).read_text(), f["path"])
        # the upstream copies used by the host tests are the registry files
        for rel in PATCHED:
            entry = next(f for f in sums["files"] if f["path"] == rel)
            self.assertEqual(hashlib.sha256((FIX / "upstream" / rel).read_bytes()).hexdigest(),
                             entry["hash"], rel)

    def test_espudp_fd_and_waits(self):
        src = code_only((VENDOR / "src/esp/esp_udp.cc").read_text())
        hdr = code_only((VENDOR / "src/esp/esp_udp.h").read_text())
        # the descriptor is closed only by ~Receiver (last owner)
        self.assertEqual(len(re.findall(r"\bclose\(", src)), 1)
        dtor = src[src.index("EspUdp::Receiver::~Receiver()"):]
        dtor = dtor[:dtor.index("\n}\n")]
        self.assertIn("close(fd)", dtor)
        # no unbounded or event-group join on the owner side
        for bad in ("portMAX_DELAY", "xEventGroupWaitBits", "vEventGroupDelete", "udp_fd_"):
            self.assertNotIn(bad, src + hdr, bad)
        disc = src[src.index("void EspUdp::Disconnect()"):]
        disc = disc[:disc.index("\n}\n")]
        self.assertIn("waited < limit", disc)
        self.assertIn("running.store(false, std::memory_order_seq_cst)", disc)
        # the receive loop is static: it cannot touch the EspUdp object
        self.assertIn("static void ReceiveLoop(Receiver& r);", hdr)
        self.assertIn("static void ReceiveTaskEntry(void* arg);", hdr)
        loop = src[src.index("void EspUdp::ReceiveLoop"):]
        for member in ("receiver_", "connected_", "message_callback_", "stopping_", "this"):
            self.assertNotIn(member, loop, member)
        # Dekker pair: in_callback published before re-reading running
        self.assertLess(loop.index("r.in_callback.store(true, std::memory_order_seq_cst)"),
                        loop.index("if (!r.running.load(std::memory_order_seq_cst))"))
        udp_h = (VENDOR / "include/udp.h").read_text()
        self.assertIn("virtual bool CallbacksQuiesced() const { return true; }", udp_h)

    def test_mqtt_protocol_never_frees_itself_under_a_callback(self):
        src = (ROOT / "main/protocols/mqtt_protocol.cc").read_text()
        hdr = (ROOT / "main/protocols/mqtt_protocol.h").read_text()
        # destructor, CloseAudioChannel (diag and plain branches), OpenAudioChannel
        self.assertEqual(src.count("ReleaseUdp(std::move("), 4)
        self.assertNotIn("udp.reset();", src)
        self.assertNotIn("previous_udp.reset();", src)
        # the receive callback reaches the protocol only through the gate
        opener = src[src.index("bool MqttProtocol::OpenAudioChannel()"):]
        opener = opener[:opener.index("\n}\n")]
        self.assertEqual(code_only(src).count("udp->OnMessage(["), 1)
        self.assertEqual(code_only(src).count("udp->OnMessage(nullptr);"), 1)
        cb = opener[opener.index("udp->OnMessage("):opener.index("\n    });\n")]
        self.assertTrue(cb.startswith("udp->OnMessage([rx = rx_gate_, generation, probe]("), cb[:80])
        self.assertNotIn("this", code_only(cb))
        body = cb[cb.index("{"):]
        self.assertLess(body.index("ReceiveGate<MqttProtocol>::Entry entry(*rx);"),
                        body.index("self->HandleUdpMessage("))
        self.assertLess(body.index("if (self == nullptr)"), body.index("self->HandleUdpMessage("))
        # the sink is copied inside the gate and run after the Entry's scope
        self.assertLess(body.index("sink = self->on_incoming_audio_;"),
                        body.index("sink(std::move(packet));"))
        entry_scope_end = body.index("\n        }\n        if (packet != nullptr && sink != nullptr)")
        self.assertLess(entry_scope_end, body.index("sink(std::move(packet));"))
        self.assertLess(opener.index("if (!RetiredUdpQuiesced())"), opener.index("network->CreateUdp(2)"))
        # destructor: gate closed first; abort only if a section stays inside it
        dtor = src[src.index("MqttProtocol::~MqttProtocol()"):]
        dtor = dtor[:dtor.index("\n}\n")]
        self.assertEqual(dtor.count("abort();"), 1)
        self.assertIn("if (!rx_gate_->Close(MQTT_RX_GATE_CLOSE_WAIT_MS)) {", dtor)
        self.assertLess(dtor.index("rx_gate_->Close("), dtor.index("abort();"))
        self.assertLess(dtor.index("abort();"), dtor.index("ReleaseUdp(std::move(udp));"))
        self.assertLess(dtor.index("ReleaseUdp(std::move(udp));"), dtor.index("mqtt_.reset();"))
        self.assertNotIn("RetiredUdpQuiesced", dtor)
        self.assertEqual(src.count("abort();"), 1)
        release = src[src.index("void MqttProtocol::ReleaseUdp"):]
        release = release[:release.index("\n}\n")]
        self.assertLess(release.index("udp->Disconnect();"), release.index("if (!udp->CallbacksQuiesced())"))
        # a retired socket keeps no copy of the callback (gate, probe, key)
        self.assertLess(release.index("udp->OnMessage(nullptr);"),
                        release.index("retired_udp_.push_back(std::move(udp));"))
        self.assertIn("#define MQTT_RX_GATE_CLOSE_WAIT_MS 2000", hdr)
        self.assertIn("std::make_shared<ReceiveGate<MqttProtocol>>(this);", hdr)

    def test_receive_gate(self):
        gate = code_only((ROOT / "main/protocols/receive_gate.h").read_text())
        entry = gate[gate.index("explicit Entry(ReceiveGate& gate)"):gate.index("~Entry()")]
        # Dekker with Close(): the entry is published before the closed flag is read
        self.assertLess(entry.index("active_.fetch_add(1, std::memory_order_seq_cst)"),
                        entry.index("closed_.load(std::memory_order_seq_cst)"))
        close = gate[gate.index("bool Close(int wait_ms)"):]
        self.assertLess(close.index("closed_.store(true, std::memory_order_seq_cst)"),
                        close.index("active_.load(std::memory_order_seq_cst)"))
        self.assertIn("waited < limit", close)
        self.assertNotIn("portMAX_DELAY", gate)

    def test_espudp_resource_bounds(self):
        hdr = (VENDOR / "src/esp/esp_udp.h").read_text()
        src = code_only((VENDOR / "src/esp/esp_udp.cc").read_text())
        self.assertIn("#define ESP_UDP_MAX_RECEIVERS 3", hdr)
        self.assertIn("#define ESP_UDP_CONNECT_WAIT_MS 300", hdr)
        conn = src[src.index("NetworkResult<> EspUdp::Connect("):]
        conn = conn[:conn.index("\n}\n")]
        # the cap is checked (bounded wait) before any socket or task is created
        self.assertLess(conn.index("g_live.load() >= ESP_UDP_MAX_RECEIVERS && waited < limit"),
                        conn.index("socket(AF_INET"))
        self.assertLess(conn.index("return Fail(NetworkError::FromErrno(ENFILE));"),
                        conn.index("std::make_shared<Receiver>()"))
        # every Receiver is counted from construction to destruction
        ctor = src[src.index("EspUdp::Receiver::Receiver()"):]
        self.assertIn("g_live.fetch_add(1)", ctor[:ctor.index("\n}\n")])
        dtor = src[src.index("EspUdp::Receiver::~Receiver()"):]
        self.assertIn("g_live.fetch_sub(1)", dtor[:dtor.index("\n}\n")])


if __name__ == "__main__":
    unittest.main()
