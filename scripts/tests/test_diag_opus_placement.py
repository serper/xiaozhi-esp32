"""2K.6e-opus-obs (CONFIG_SPUC_DIAG_OPUS_PLACEMENT): opus_codec placement model, adapter and
source contracts.

What can be proved on the host:
  - the first affinity change of opus_codec is captured once, frozen, and attributed to the
    boundary where it is first seen (rate_open / decode / encode / between), with time,
    affinity and core before and after; later changes only bump the counter;
  - the first output-resampler open is bracketed (affinity/core before and after) whether or
    not it pins the task;
  - affinity 0, 1 and unpinned are reported as such, per-window counters reset on read and a
    slow operation with affinity 1 stays visible (evidence against the core-0 hypothesis);
  - the decoder_mutex_ wait is measured separately, with and without contention;
  - one writer (opus_codec) and one reader (D2K2 reporter) are race free under
    ThreadSanitizer, and the report is bounded under ASan/UBSan, also with saturated values;
  - everything is flag-scoped, the probes sit exactly where specified, the producer path has
    no lock, log, allocation, floating point or foreign task-handle query, and nothing changes
    priorities or affinities.
The real adapter (audio/diag_opus_placement.cc) is compiled against fake esp_timer/FreeRTOS
headers whose clock, affinity and core are driven by the test.
"""
import json
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
MODEL = ROOT / "main/audio/diag_opus_placement.h"
ADAPTER = ROOT / "main/audio/diag_opus_placement.cc"
SERVICE = ROOT / "main/audio/audio_service.cc"
REPORT = BOARD / "diag_2k2_report.cc"
VARIANT = "spuc-s3-n16r8-dualmic-st7789-2k6e-opus-obs"
VARIANT_2K6F = "spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1"  # 2K.6e probes + explicit core 1
VARIANT_DISPLAY = "spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40"  # same options as 2K.6f (v1.0.0), new display settings
VARIANT_EXPR = "spuc-s3-n16r8-dualmic-st7789-expressions-1"  # display-rot180-spi40 + the expressive face
VARIANT_EXPR2 = "spuc-s3-n16r8-dualmic-st7789-expressions-2"  # expressions-1 + oval eyes
VARIANT_EXPR2_P4 = "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4"  # expressions-2 + P4 AFE recovery
VARIANT_EXPR2_P4_BI = "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4-bi"  # P4 + barge-in diagnostics
BASE = "spuc-s3-n16r8-dualmic-st7789-2k5-lvgl-content"
FLAG = "CONFIG_SPUC_DIAG_OPUS_PLACEMENT"

FAKE = {
    "sdkconfig.h": "#pragma once\n#define CONFIG_SPUC_DIAG_OPUS_PLACEMENT 1\n#define CONFIG_SPUC_DIAG_2K2 1\n",
    "esp_timer.h": "#pragma once\n#include <cstdint>\nint64_t esp_timer_get_time();\n",
    "freertos/FreeRTOS.h": "#pragma once\n#include <cstdint>\ntypedef int BaseType_t;\ntypedef unsigned UBaseType_t;\n"
                           "#define pdFALSE 0\n",
    "freertos/task.h": """#pragma once
#include <cstdint>
#include "freertos/FreeRTOS.h"
typedef void* TaskHandle_t;
typedef enum { eRunning = 0 } eTaskState;
typedef struct { uint32_t ulRunTimeCounter; } TaskStatus_t;
BaseType_t xTaskGetCoreID(TaskHandle_t task);
BaseType_t xPortGetCoreID();
void vTaskGetInfo(TaskHandle_t, TaskStatus_t*, BaseType_t, eTaskState);
const char* pcTaskGetName(TaskHandle_t);
""",
}

DRIVER = r"""
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "esp_timer.h"
#include "freertos/task.h"
#include "audio/diag_opus_placement.h"

// ---- fake platform -------------------------------------------------------------------------
std::atomic<int64_t> g_now{1000000};
thread_local int32_t t_aff = 0x7FFFFFFF;  // tskNO_AFFINITY
thread_local int32_t t_core = 0;
std::atomic<int> g_handle_queries{0};
int64_t esp_timer_get_time() { return g_now.load(); }
BaseType_t xTaskGetCoreID(TaskHandle_t task) {
    if (task != nullptr) g_handle_queries++;  // only the caller's own TCB may be read
    return t_aff;
}
BaseType_t xPortGetCoreID() { return t_core; }
void vTaskGetInfo(TaskHandle_t, TaskStatus_t* s, BaseType_t, eTaskState) { s->ulRunTimeCounter = 0; }
const char* pcTaskGetName(TaskHandle_t) { return "opus"; }

[[maybe_unused]] static void Advance(int64_t us) { g_now += us; }
[[maybe_unused]] static std::string Line() {
    char line[400];
    diagopus::Report(line, sizeof(line));
    return line;
}
[[maybe_unused]] static void Expect(const std::string& line, const char* part) {
    if (line.find(part) == std::string::npos) {
        fprintf(stderr, "missing '%s' in '%s'\n", part, line.c_str());
        assert(false);
    }
}
[[maybe_unused]] static void Op(diagopus::Op op, int64_t us) {
    auto b = diagopus::Begin(op);
    Advance(us);
    diagopus::End(op, b);
}

#if SCENARIO == 1
// unpinned -> 1 inside the first resampler open; slow decode with affinity 1 kept.
int main() {
    std::string l = Line();
    Expect(l, "opusp oaff=-2 chg=0 dcore=0/0 ecore=0/0 daff=0,0,0/0,0,0/0,0,0 eaff=0,0,0/0,0,0/0,0,0");
    Expect(l, " dlk=- pin=- rate_open=-");
    t_aff = 0x7FFFFFFF; t_core = 0;
    Op(diagopus::kEncode, 5000); Op(diagopus::kEncode, 25000); Op(diagopus::kEncode, 6000);
    l = Line();
    Expect(l, "oaff=-1 chg=0 dcore=0/0 ecore=3/0 daff=0,0,0/0,0,0/0,0,0 eaff=3,1,25000/0,0,0/0,0,0");
    Expect(l, " pin=- rate_open=-");
    l = Line();  // windows reset on read, affinity stays
    Expect(l, "oaff=-1 chg=0 dcore=0/0 ecore=0/0 daff=0,0,0/0,0,0/0,0,0 eaff=0,0,0/0,0,0/0,0,0");
    g_now = 128500000;
    auto b = diagopus::Begin(diagopus::kRateOpen);
    t_aff = 1; t_core = 1;  // _frxt_coproc_exc_hook: xCoreID = current core
    Advance(3000);
    diagopus::End(diagopus::kRateOpen, b);
    Op(diagopus::kDecode, 4000); Op(diagopus::kDecode, 30000);
    l = Line();
    Expect(l, "oaff=1 chg=1 dcore=0/2 ecore=0/0 daff=0,0,0/0,0,0/2,1,30000");
    Expect(l, " pin=rate_open@128503:-1>1/c0>c1 rate_open=128500+3000:-1>1/c0>c1");
    // a second open (rate change) does not replace the first bracket; no new change
    g_now = 200000000;
    Op(diagopus::kRateOpen, 2000);
    for (int i = 0; i < 100; ++i) Op(diagopus::kDecode, 1000);
    l = Line();
    Expect(l, "oaff=1 chg=1 dcore=0/100 ");
    Expect(l, " pin=rate_open@128503:-1>1/c0>c1 rate_open=128500+3000:-1>1/c0>c1");
    assert(g_handle_queries == 0);
    puts("ok");
}
#elif SCENARIO == 2
// pinned to 0 between two operations (outside any measured boundary).
int main() {
    t_aff = 0x7FFFFFFF; t_core = 1;
    Op(diagopus::kEncode, 1000);
    g_now = 5000000;
    t_aff = 0; t_core = 0;
    Op(diagopus::kEncode, 1000);
    Op(diagopus::kDecode, 22000);
    std::string l = Line();
    Expect(l, "oaff=0 chg=1 dcore=1/0 ecore=1/1 daff=0,0,0/1,1,22000/0,0,0 eaff=1,0,1000/1,0,1000/0,0,0");
    Expect(l, " pin=between@5000:-1>0/c1>c0 rate_open=-");
    puts("ok");
}
#elif SCENARIO == 3
// pinned inside a decode; later changes are counted once each, the first stays frozen.
int main() {
    t_aff = 0x7FFFFFFF; t_core = 1;
    Op(diagopus::kDecode, 1000);
    g_now = 7000000;
    auto b = diagopus::Begin(diagopus::kDecode);
    t_aff = 1;
    Advance(500);
    diagopus::End(diagopus::kDecode, b);
    for (int i = 0; i < 10; ++i) Op(diagopus::kDecode, 100);  // nested/steady: no recount
    std::string l = Line();
    Expect(l, "oaff=1 chg=1 dcore=0/12 ");
    Expect(l, " pin=decode@7000:-1>1/c1>c1 ");
    t_aff = 0; t_core = 0;  // not expected on the device; must not replace the first event
    Op(diagopus::kDecode, 100);
    l = Line();
    Expect(l, "oaff=0 chg=2 dcore=1/0 ");
    Expect(l, " pin=decode@7000:-1>1/c1>c1 ");
    puts("ok");
}
#elif SCENARIO == 4
// affinity 0 from the first operation (pinned before any probe): no change, no event;
// a resampler open that does not pin is still bracketed.
int main() {
    t_aff = 0; t_core = 0;
    Op(diagopus::kEncode, 1000);
    std::string l = Line();
    Expect(l, "oaff=0 chg=0 dcore=0/0 ecore=1/0 ");
    Expect(l, " pin=- rate_open=-");
    g_now = 9000000;
    Op(diagopus::kRateOpen, 1500);
    l = Line();
    Expect(l, " pin=- rate_open=9000+1500:0>0/c0>c0");
    puts("ok");
}
#elif SCENARIO == 5
// decoder_mutex_: uncontended and contended wait.
int main() {
    std::mutex m;
    {
        const int64_t start = diagopus::NowUs();
        std::unique_lock<std::mutex> lock(m);
        diagopus::DecoderLockWait(start);
    }
    std::string l = Line();
    Expect(l, " dlk=0@");
    Expect(l, ",0/1 ");
    std::atomic<int> phase{0};
    std::thread holder([&] {
        std::unique_lock<std::mutex> lock(m);  // e.g. ResetDecoder in the main task
        phase = 1;
        while (phase.load() != 2) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        Advance(8000);
    });
    while (phase.load() != 1) std::this_thread::yield();
    g_now = 30000000;
    const int64_t start = diagopus::NowUs();
    phase = 2;
    {
        std::unique_lock<std::mutex> lock(m);
        diagopus::DecoderLockWait(start);
    }
    holder.join();
    l = Line();
    Expect(l, " dlk=8000@30000,1/1 ");
    l = Line();
    Expect(l, " dlk=- ");
    puts("ok");
}
#elif SCENARIO == 6
// single writer (opus_codec) vs reader (D2K2 reporter): no race, no lost operation, one event.
int main() {
    constexpr int kOps = 200000;
    std::atomic<bool> done{false};
    unsigned long long seen_d = 0, seen_e = 0;
    auto parse = [&](const std::string& l) {
        unsigned a, b, c, d;
        const char* p = strstr(l.c_str(), "dcore=");
        assert(p && sscanf(p, "dcore=%u/%u ecore=%u/%u", &a, &b, &c, &d) == 4);
        seen_d += a + b;
        seen_e += c + d;
        assert(l.size() < 399);
    };
    std::thread writer([&] {
        t_aff = 0x7FFFFFFF; t_core = 0;
        for (int i = 0; i < kOps; ++i) {
            if (i == kOps / 2) { t_aff = 1; t_core = 1; }
            if (i % 3 == 0) Op(diagopus::kRateOpen, 1);
            Op(i & 1 ? diagopus::kEncode : diagopus::kDecode, i % 97 == 0 ? 25000 : 10);
            const int64_t s = diagopus::NowUs();
            diagopus::DecoderLockWait(s);
        }
        done = true;
    });
    while (!done.load()) parse(Line());
    writer.join();
    const std::string l = Line();
    parse(l);
    assert(seen_d == kOps / 2 && seen_e == kOps / 2);
    Expect(l, "oaff=1 chg=1 ");
    Expect(l, ":-1>1/c0>c1 ");
    Expect(l, " rate_open=");
    puts("ok");
}
#elif SCENARIO == 7
// saturation: worst-case field widths fit the 400-byte D2K2 line; tiny buffers stay bounded.
int main() {
    t_aff = 0x7FFFFFFF; t_core = 0;
    g_now = INT64_C(4000000000000);
    Op(diagopus::kDecode, INT64_C(9000000000));  // > UINT32_MAX us: clamped
    Op(diagopus::kRateOpen, 0);
    {
        const int64_t s = diagopus::NowUs();
        Advance(INT64_C(9000000000));
        diagopus::DecoderLockWait(s);
    }
    t_aff = 1; t_core = 1;
    Op(diagopus::kEncode, INT64_C(9000000000));
    char big[400];
    diagopus::Report(big, sizeof(big));
    assert(strlen(big) < 300);
    assert(strstr(big, "4294967295"));
    for (size_t n = 1; n < 64; ++n) {
        std::vector<char> small(n, 'x');
        diagopus::Report(small.data(), n);
        assert(strlen(small.data()) <= n - 1);
    }
    puts("ok");
}
#endif
"""

CXX_BASE = ["c++", "-std=c++23", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wformat=2",
            "-Wno-format-nonliteral", "-pthread", "-DESP_PLATFORM"]


def _cxx_ok(flag):
    if not shutil.which("c++"):
        return False
    d = Path(tempfile.mkdtemp())
    try:
        (d / "t.cc").write_text("int main(){}")
        return subprocess.run(["c++", flag, str(d / "t.cc"), "-o", str(d / "t")],
                              capture_output=True).returncode == 0
    finally:
        shutil.rmtree(d, ignore_errors=True)


def strip_comments(text):
    return re.sub(r"//.*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class AdapterTests(unittest.TestCase):
    """Real adapter + model, driven scenario by scenario."""

    def run_scenario(self, scenario, flags):
        d = Path(tempfile.mkdtemp())
        try:
            for rel, text in FAKE.items():
                (d / "fake" / rel).parent.mkdir(parents=True, exist_ok=True)
                (d / "fake" / rel).write_text(text)
            (d / "driver.cc").write_text(DRIVER)
            out_bin = d / "t"
            subprocess.run([*CXX_BASE, *flags, f"-DSCENARIO={scenario}", "-I", str(d / "fake"),
                            "-I", str(ROOT / "main"), str(d / "driver.cc"), str(ADAPTER),
                            "-o", str(out_bin)], check=True)
            out = subprocess.run([str(out_bin)], capture_output=True, text=True, timeout=300,
                                 env={"TSAN_OPTIONS": "halt_on_error=1",
                                      "ASAN_OPTIONS": "detect_leaks=0",
                                      "UBSAN_OPTIONS": "halt_on_error=1"})
            self.assertEqual(out.returncode, 0, out.stderr[-4000:])
            self.assertIn("ok", out.stdout)
            self.assertNotIn("Sanitizer", out.stderr)
        finally:
            shutil.rmtree(d, ignore_errors=True)

    def sanitized(self, scenario):
        flags = ["-fsanitize=undefined", "-fno-sanitize-recover=undefined"]
        if _cxx_ok("-fsanitize=address"):
            flags.append("-fsanitize=address")
        self.run_scenario(scenario, flags)

    def test_unpinned_to_1_at_rate_open_and_slow_affinity_1_kept(self):
        self.sanitized(1)

    def test_pin_to_0_between_operations(self):
        self.sanitized(2)

    def test_pin_inside_decode_counted_once_first_event_frozen(self):
        self.sanitized(3)

    def test_affinity_0_from_start_and_rate_open_without_pin(self):
        self.sanitized(4)

    def test_decoder_mutex_with_and_without_wait(self):
        self.sanitized(5)

    @unittest.skipUnless(_cxx_ok("-fsanitize=thread"), "requires ThreadSanitizer")
    def test_tsan_writer_reader_and_mutex(self):
        self.run_scenario(6, ["-fsanitize=thread"])
        self.run_scenario(5, ["-fsanitize=thread"])

    def test_concurrency_asan_ubsan(self):
        self.sanitized(6)

    def test_saturation_bounded_report(self):
        self.sanitized(7)


class ContractTests(unittest.TestCase):
    def test_kconfig_variant_and_cmake(self):
        text = (ROOT / "main/Kconfig.projbuild").read_text()
        block = text[text.index("config SPUC_DIAG_OPUS_PLACEMENT\n"):]
        block = block[:block.index("\n\n")]  # one-paragraph help: ends at the first blank line
        self.assertIn("default n", block)
        self.assertIn("depends on SPUC_DIAG_2K2 && SPUC_OPUS_AFFINITY_PROBE && !SPUC_DIAG_2K6", block)
        builds = {b["name"]: b["sdkconfig_append"]
                  for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        new, base = set(builds[VARIANT]), set(builds[BASE])
        self.assertEqual(sorted(new - base),
                         ["CONFIG_SPUC_DIAG_OPUS_PLACEMENT=y", "CONFIG_SPUC_OPUS_AFFINITY_PROBE=y"])
        self.assertEqual(base - new, {"CONFIG_SPUC_OPUS_AFFINITY_PROBE=n"})
        self.assertFalse(any(o.startswith("CONFIG_SPUC_DIAG_2K6") for o in new))
        for name, opts in builds.items():
            self.assertEqual(FLAG + "=y" in opts, name in (VARIANT, VARIANT_2K6F, VARIANT_DISPLAY, VARIANT_EXPR, VARIANT_EXPR2, VARIANT_EXPR2_P4, VARIANT_EXPR2_P4_BI), name)
        cmake = (ROOT / "main/CMakeLists.txt").read_text()
        self.assertEqual(cmake.count("diag_opus_placement.cc"), 1)
        i = cmake.index("diag_opus_placement.cc")
        self.assertTrue(cmake[:i].rstrip().endswith(
            "if(CONFIG_SPUC_DIAG_OPUS_PLACEMENT)\n    target_sources(${COMPONENT_LIB} PRIVATE \""
            "audio/"))
        self.assertIn("#if CONFIG_SPUC_DIAG_OPUS_PLACEMENT\n", ADAPTER.read_text().split("namespace")[0])

    def test_flag_scoped(self):
        for path in (SERVICE, REPORT):
            text = path.read_text()
            outside = re.sub(r"#if CONFIG_SPUC_DIAG_OPUS_PLACEMENT\n.*?#endif", "", text, flags=re.S)
            self.assertNotIn("diagopus", outside, path.name)
            self.assertNotIn("diag_opus_placement", outside, path.name)
            for block in re.findall(r"#if CONFIG_SPUC_DIAG_OPUS_PLACEMENT\n(.*?)#endif", text, re.S):
                self.assertNotIn("#if", block)  # never nested; D2K2 blocks stay untouched
            for block in re.findall(r"#(?:el)?if CONFIG_SPUC_DIAG_2K2\n(.*?)#(?:endif|else)", text, re.S):
                self.assertNotIn("diagopus", block)

    def test_probe_placement(self):
        s = SERVICE.read_text()
        self.assertEqual(s.count("diagopus::Begin("), 3)
        self.assertEqual(s.count("diagopus::End("), 3)
        self.assertEqual(s.count("diagopus::DecoderLockWait("), 1)
        self.assertEqual(s.count("diagopus::NowUs()"), 1)
        task = s[s.index("void AudioService::OpusCodecTask()"):s.index("void AudioService::SetDecodeSampleRate")]
        # decode: after SetDecodeSampleRate (RateOpen measured standalone), around diag_decode
        dec = task[task.index("SetDecodeSampleRate(packet->sample_rate"):]
        self.assertLess(dec.index("bool decoded = false;"), dec.index("diagopus::Begin(diagopus::kDecode)"))
        self.assertLess(dec.index("diagopus::Begin(diagopus::kDecode)"), dec.index("diag2k2::Op diag_decode"))
        self.assertLess(dec.index("diag_decode.End();"), dec.index("diagopus::End(diagopus::kDecode, opus_place)"))
        self.assertLess(dec.index("diagopus::End(diagopus::kDecode, opus_place)"), dec.index("lock.lock();"))
        # decoder lock: start right before taking decoder_mutex_, wait recorded right after
        self.assertIn("#if CONFIG_SPUC_DIAG_OPUS_PLACEMENT\n"
                      "                const int64_t opus_lock_start = diagopus::NowUs();\n"
                      "#endif\n"
                      "                std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);\n"
                      "#if CONFIG_SPUC_DIAG_OPUS_PLACEMENT\n"
                      "                diagopus::DecoderLockWait(opus_lock_start);\n"
                      "#endif\n", task)
        # encode: around diag_encode only
        enc = task[task.index("/* Encode the audio to send queue */"):]
        self.assertLess(enc.index("diagopus::Begin(diagopus::kEncode)"), enc.index("diag2k2::Op diag_encode"))
        self.assertLess(enc.index("diag2k2::Op diag_encode"), enc.index("esp_opus_enc_process"))
        self.assertLess(enc.index("diag_encode.End();"), enc.index("diagopus::End(diagopus::kEncode, opus_place)"))
        self.assertLess(enc.index("diagopus::End(diagopus::kEncode, opus_place)"), enc.index("if (ret == ESP_AUDIO_ERR_OK)"))
        # rate open: brackets exactly the (probed or plain) esp_ae_rate_cvt_open, order unchanged
        setup = s[s.index("void AudioService::SetDecodeSampleRate"):s.index("void AudioService::PushTaskToEncodeQueue")]
        self.assertIn("RATE_CVT_CFG(decoder_sample_rate_, codec->output_sample_rate(), ESP_AUDIO_MONO);\n"
                      "#if CONFIG_SPUC_DIAG_OPUS_PLACEMENT\n"
                      "        const auto opus_place = diagopus::Begin(diagopus::kRateOpen);\n"
                      "#endif\n"
                      "#if CONFIG_SPUC_OPUS_AFFINITY_PROBE\n", setup)
        self.assertIn("        auto resampler_ret = esp_ae_rate_cvt_open(&output_resampler_cfg, &output_resampler_);\n"
                      "#endif\n"
                      "#if CONFIG_SPUC_DIAG_OPUS_PLACEMENT\n"
                      "        diagopus::End(diagopus::kRateOpen, opus_place);\n"
                      "#endif\n"
                      "        if (output_resampler_ == nullptr) {", setup)
        self.assertLess(setup.index("esp_opus_dec_open"), setup.index("diagopus::Begin(diagopus::kRateOpen)"))
        self.assertLess(setup.index("esp_ae_rate_cvt_close(output_resampler_)"),
                        setup.index("diagopus::Begin(diagopus::kRateOpen)"))
        # the input resampler (main task) is not probed
        start = s[:s.index("void AudioService::OpusCodecTask()")]
        self.assertNotIn("diagopus", start.replace('#include "audio/diag_opus_placement.h"', ""))
        # reporter: one extra line after the opus line, not merged into it (400-byte limit)
        r = REPORT.read_text()
        self.assertIn('    PutEvents("dnspk", g.decode_not_speaking);\n    Flush();\n'
                      "#if CONFIG_SPUC_DIAG_OPUS_PLACEMENT\n"
                      "    diagopus::Report(line, sizeof(line));\n    Flush();\n#endif\n", r)

    def test_producer_path_has_no_lock_log_allocation_fpu_or_foreign_handle(self):
        raw = MODEL.read_text()
        model = strip_comments(raw)
        adapter = strip_comments(ADAPTER.read_text())
        producer = adapter[adapter.index("int64_t NowUs()"):adapter.index("void Report(")]
        cls = strip_comments(raw[raw.index("class Placement"):raw.index("    // --- reader")])
        observe = model[model.index("    void Observe("):model.index("    Sample last_seen_;")]
        for code in (producer, cls, observe):
            for word in ("mutex", "lock(", "ESP_LOG", "printf", "malloc", "new ", "std::vector",
                         "std::string", "portENTER_CRITICAL", "vTaskGetInfo", "uxTaskGetSystemState",
                         "xTaskGetHandle", "float", "double", "vTaskDelay", "xQueue", "xEventGroup"):
                self.assertNotIn(word, code, word)
        for code in (model, adapter):
            self.assertNotIn("float", code)
            self.assertNotIn("double", code)
            self.assertNotIn("opus_codec_task_handle_", code)
            for word in ("vTaskPrioritySet", "vTaskCoreAffinitySet", "xTaskCreatePinnedToCore",
                         "xTaskCreate", "uxTaskPriorityGet"):
                self.assertNotIn(word, code, word)
        self.assertEqual(re.findall(r"xTaskGetCoreID\(([^)]*)\)", adapter), ["nullptr"])
        self.assertEqual(adapter.count("xPortGetCoreID()"), 1)

    def test_go_probe_untouched(self):
        s = SERVICE.read_text()
        for op in ("DecoderSetup", "DecoderOpen", "RateOpen", "RateProcess", "Encode", "Decode"):
            self.assertEqual(s.count("opus_affinity::Operation::" + op + ","), 1, op)
        self.assertIn('target_sources(${COMPONENT_LIB} PRIVATE "audio/opus_affinity_probe.cc")',
                      (ROOT / "main/CMakeLists.txt").read_text())


if __name__ == "__main__":
    unittest.main()
