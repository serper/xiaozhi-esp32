"""2K.6f (CONFIG_SPUC_OPUS_PIN_CORE1): opus_codec created with explicit affinity to core 1.

Host-provable:
  - the helper calls xTaskCreatePinnedToCore exactly once with the original name, stack size,
    priority, entry and argument, and core 1 (fake FreeRTOS, ASan/UBSan);
  - on a creation failure it returns false, leaves the handle null and does not retry (the
    original call ignored its result: no task, no abort); the caller only logs;
  - OFF keeps the original xTaskCreate() text byte for byte; ON only swaps that call;
  - nothing else changes affinity or priority; the 2K.6e probes are untouched;
  - with affinity 1 from creation, the unchanged 2K.6e model reports oaff=1, chg=0, pin=- and
    rate_open 1>1 on core 1 (it measures, it is not told).
"""
import json
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import test_diag_opus_placement as k6e

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
HELPER = ROOT / "main/audio/opus_task_affinity.h"
SERVICE = ROOT / "main/audio/audio_service.cc"
VARIANT = "spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1"
VARIANT_DISPLAY = "spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40"  # same options as 2K.6f, new display settings
VARIANT_EXPR = "spuc-s3-n16r8-dualmic-st7789-expressions-1"  # display-rot180-spi40 + the expressive face
VARIANT_EXPR2 = "spuc-s3-n16r8-dualmic-st7789-expressions-2"  # expressions-1 + oval eyes
VARIANT_EXPR2_P4 = "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4"  # expressions-2 + P4 AFE recovery
VARIANT_EXPR2_P4_BI = "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4-bi"  # P4 + barge-in diagnostics
BASE = "spuc-s3-n16r8-dualmic-st7789-2k6e-opus-obs"
FLAG = "CONFIG_SPUC_OPUS_PIN_CORE1"

ORIGINAL = """    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->OpusCodecTask();
            vTaskDelete(NULL);
        },
        "opus_codec", 2048 * 12, this, 2, &opus_codec_task_handle_);
"""

FAKE_TASK = """#pragma once
#include <cstdint>
typedef int BaseType_t;
typedef unsigned UBaseType_t;
typedef void* TaskHandle_t;
typedef void (*TaskFunction_t)(void*);
#define pdPASS 1
#define errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY (-1)
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t, const char*, uint32_t, void*, UBaseType_t,
                                   TaskHandle_t*, BaseType_t);
"""

HELPER_DRIVER = r"""
#include <cassert>
#include <cstdio>
#include <cstring>
#include "audio/opus_task_affinity.h"

static int calls = 0, fail = 0;
static TaskFunction_t got_entry; static const char* got_name; static uint32_t got_stack;
static void* got_arg; static UBaseType_t got_prio; static BaseType_t got_core;
static int task_object;
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t e, const char* n, uint32_t s, void* a,
                                   UBaseType_t p, TaskHandle_t* h, BaseType_t c) {
    ++calls; got_entry = e; got_name = n; got_stack = s; got_arg = a; got_prio = p; got_core = c;
    if (fail) return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;  // FreeRTOS leaves *h untouched
    *h = &task_object;
    return pdPASS;
}
static void Entry(void*) {}

int main() {
    int self = 0;
    TaskHandle_t handle = nullptr;
    assert(opus_task::CreatePinned(Entry, &self, &handle));
    assert(calls == 1 && handle == &task_object && got_entry == Entry && got_arg == &self);
    assert(strcmp(got_name, "opus_codec") == 0 && got_stack == 2048 * 12 && got_prio == 2 && got_core == 1);
    fail = 1; calls = 0;
    TaskHandle_t h2 = reinterpret_cast<TaskHandle_t>(0x1);  // stale value must not survive
    assert(!opus_task::CreatePinned(Entry, &self, &h2));
    assert(calls == 1 && h2 == nullptr);  // one attempt, no retry, null handle
    puts("ok");
}
"""

# Same driver as 2K.6e, plus the expected picture of a task pinned to core 1 at creation.
SCENARIO_PINNED = r"""
#elif SCENARIO == 8
int main() {
    t_aff = 1; t_core = 1;                          // xTaskCreatePinnedToCore(..., 1)
    std::string l = Line();
    Expect(l, "oaff=-2 chg=0 ");                    // nothing observed yet
    Op(diagopus::kDecode, 3000);                     // startup sound, no resampler
    l = Line();
    Expect(l, "oaff=1 chg=0 dcore=0/1 ");
    g_now = 60000000;
    Op(diagopus::kRateOpen, 1200);                   // FPU exception: xCoreID = current = 1
    Op(diagopus::kDecode, 11000); Op(diagopus::kEncode, 10000);
    l = Line();
    Expect(l, "oaff=1 chg=0 dcore=0/1 ecore=0/1 daff=0,0,0/0,0,0/1,0,11000 eaff=0,0,0/0,0,0/1,0,10000");
    Expect(l, " pin=- rate_open=60000+1200:1>1/c1>c1");
    t_aff = 0; t_core = 0;                           // anything unexpected is still reported
    Op(diagopus::kDecode, 30000);
    l = Line();
    Expect(l, "oaff=0 chg=1 dcore=1/0 ");
    Expect(l, " pin=between@");
    puts("ok");
}
#endif
"""


def _driver_with_pinned():
    head, sep, tail = k6e.DRIVER.rpartition("#endif")
    assert sep and tail.strip() == ""
    return head + SCENARIO_PINNED


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class HostTests(unittest.TestCase):
    def build_run(self, sources, fake, extra=()):
        d = Path(tempfile.mkdtemp())
        try:
            for rel, text in fake.items():
                (d / "fake" / rel).parent.mkdir(parents=True, exist_ok=True)
                (d / "fake" / rel).write_text(text)
            files = []
            for i, text in enumerate(sources):
                if isinstance(text, Path):
                    files.append(str(text))
                else:
                    (d / f"s{i}.cc").write_text(text)
                    files.append(str(d / f"s{i}.cc"))
            flags = ["-fsanitize=undefined", "-fno-sanitize-recover=undefined"]
            if k6e._cxx_ok("-fsanitize=address"):
                flags.append("-fsanitize=address")
            subprocess.run([*k6e.CXX_BASE, *flags, *extra, "-I", str(d / "fake"), "-I", str(ROOT / "main"),
                            *files, "-o", str(d / "t")], check=True)
            out = subprocess.run([str(d / "t")], capture_output=True, text=True, timeout=120,
                                 env={"ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})
            self.assertEqual(out.returncode, 0, out.stderr[-3000:])
            self.assertIn("ok", out.stdout)
        finally:
            shutil.rmtree(d, ignore_errors=True)

    def test_helper_success_failure_no_retry(self):
        self.build_run([HELPER_DRIVER], {"freertos/FreeRTOS.h": "#pragma once\n#include \"freertos/task.h\"\n",
                                         "freertos/task.h": FAKE_TASK})

    def test_opusp_reports_affinity_1_from_creation(self):
        self.build_run([_driver_with_pinned(), k6e.ADAPTER], k6e.FAKE, ["-DSCENARIO=8"])


class ContractTests(unittest.TestCase):
    def test_kconfig_and_variant(self):
        text = (ROOT / "main/Kconfig.projbuild").read_text()
        block = text[text.index("config SPUC_OPUS_PIN_CORE1\n"):]
        block = block[:block.index("\n\n")]
        self.assertIn("default n", block)
        self.assertIn("depends on BOARD_TYPE_SPUC_S3_N16R8_DUALMIC_ST7789 && !FREERTOS_UNICORE", block)
        builds = {b["name"]: b["sdkconfig_append"]
                  for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        self.assertEqual(builds[VARIANT], builds[BASE] + [FLAG + "=y"])
        for name, opts in builds.items():
            self.assertEqual(FLAG + "=y" in opts, name in (VARIANT, VARIANT_DISPLAY, VARIANT_EXPR, VARIANT_EXPR2, VARIANT_EXPR2_P4, VARIANT_EXPR2_P4_BI), name)

    def test_off_keeps_original_on_only_swaps_the_call(self):
        s = SERVICE.read_text()
        start = s[s.index("void AudioService::Start()"):s.index("void AudioService::Stop()")]
        block = start[start.index("    /* Start the opus codec task */\n"):]
        on, rest = block.split("#if CONFIG_SPUC_OPUS_PIN_CORE1\n", 1)[1].split("#else\n", 1)
        off = rest.split("#endif\n", 1)[0]
        self.assertEqual(off, ORIGINAL)  # OFF: the 2K.6e text, unchanged
        self.assertEqual(len(re.findall(r"opus_task::CreatePinned\(", on)), 1)
        self.assertIn("audio_service->OpusCodecTask();", on)
        self.assertIn("this, &opus_codec_task_handle_)", on)
        self.assertIn('ESP_LOGE(TAG, "Failed to create opus_codec task on core %d"', on)
        for word in ("vTaskPrioritySet", "vTaskCoreAffinitySet", "xTaskCreate(", "abort", "while", "for ("):
            self.assertNotIn(word, on, word)
        # opus_codec stays the last task created in Start(); no other creation changed
        self.assertTrue(rest.split("#endif\n", 1)[1].strip() == "}")
        self.assertEqual(start.count('xTaskCreatePinnedToCore('), 1)  # audio_input (core 0), unchanged
        self.assertIn('"audio_input", 2048 * 3, this, 8, &audio_input_task_handle_, 0);', start)
        self.assertIn('"audio_output", 2048 * 2, this, 4, &audio_output_task_handle_);', start)
        head = s[:s.index("#define RATE_CVT_CFG")]
        self.assertIn('#if CONFIG_SPUC_OPUS_PIN_CORE1\n#include "audio/opus_task_affinity.h"\n#endif\n', head)
        self.assertEqual(s.count("opus_task::"), 2)  # the call and the log

    def test_helper_keeps_name_stack_priority(self):
        h = HELPER.read_text()
        self.assertIn('inline constexpr char kName[] = "opus_codec";', h)
        self.assertIn("inline constexpr uint32_t kStackBytes = 2048 * 12;", h)
        self.assertIn("inline constexpr UBaseType_t kPriority = 2;", h)
        self.assertIn("inline constexpr BaseType_t kCore = 1;", h)
        code = re.sub(r"//.*", "", h)
        self.assertEqual(code.count("xTaskCreatePinnedToCore("), 1)
        for word in ("WithCaps", "Static", "vTaskPrioritySet", "vTaskCoreAffinitySet", "heap_caps", "while", "for ("):
            self.assertNotIn(word, code, word)

    def test_2k6e_probes_untouched(self):
        s = SERVICE.read_text()
        self.assertEqual(s.count("diagopus::Begin("), 3)
        self.assertEqual(s.count("diagopus::End("), 3)
        self.assertEqual(s.count("diagopus::DecoderLockWait("), 1)
        for op in ("DecoderSetup", "DecoderOpen", "RateOpen", "RateProcess", "Encode", "Decode"):
            self.assertEqual(s.count("opus_affinity::Operation::" + op + ","), 1, op)


if __name__ == "__main__":
    unittest.main()
