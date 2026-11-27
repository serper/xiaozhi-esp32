"""Host tests for the BOOT long-press Wi-Fi configuration entry (SPuC S3)."""

import json
import pathlib
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"
MODEL = BOARD / "boot_wifi_config_model.h"
GLUE = BOARD / "boot_wifi_config_button.h"
VARIANT = "spuc-s3-n16r8-dualmic-st7789-wifi-boot"
K2 = "spuc-s3-n16r8-dualmic-st7789-2k-fetch-credits"
K2D = "spuc-s3-n16r8-dualmic-st7789-2k2-diag"
K3 = "spuc-s3-n16r8-dualmic-st7789-2k3-lvgl"
K4 = "spuc-s3-n16r8-dualmic-st7789-2k4-lvgl-ui"
K5 = "spuc-s3-n16r8-dualmic-st7789-2k5-lvgl-content"
K6 = "spuc-s3-n16r8-dualmic-st7789-2k6d-diag"
K6S = "spuc-s3-n16r8-dualmic-st7789-2k6d-sched-diag"
K6E = "spuc-s3-n16r8-dualmic-st7789-2k6e-opus-obs"
K6F = "spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1"
KDISP = "spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40"
KEXPR = "spuc-s3-n16r8-dualmic-st7789-expressions-1"
KEXPR2 = "spuc-s3-n16r8-dualmic-st7789-expressions-2"
KEXPR2P4 = "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4"
KEXPR2P4BI = "spuc-s3-n16r8-dualmic-st7789-expressions-2-p4-bi"

PROGRAM = r"""
#include "boot_wifi_config_model.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

using namespace spuc::boot_wifi;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

constexpr int64_t kMs = 1000, kS = 1000000, kPoll = 20 * kMs;

// Drives a pattern: level(t) -> pressed, sampled every 20 ms from `from` to `to`.
struct Run { int triggers = 0, suppressed = 0; int64_t first_trigger = -1; };
static Run Drive(LongPress& d, int64_t from, int64_t to, const std::function<bool(int64_t)>& level) {
    Run r;
    for (int64_t t = from; t <= to; t += kPoll) {
        auto e = d.Sample(level(t), t);
        if (e == Event::Triggered) { if (r.first_trigger < 0) r.first_trigger = t; ++r.triggers; }
        if (e == Event::Suppressed) ++r.suppressed;
    }
    return r;
}
static bool Held(int64_t t, int64_t a, int64_t b) { return t >= a && t < b; }

static void ShortPress() {
    for (int64_t press : {10 * kMs, 100 * kMs, 1 * kS, 3 * kS, 4900 * kMs, 4960 * kMs}) {
        LongPress d;
        auto r = Drive(d, 0, 20 * kS, [&](int64_t t) { return Held(t, 1 * kS, 1 * kS + press); });
        CHECK(r.triggers == 0 && r.suppressed == 0);
    }
}
static void LongPressTriggersOnceAtFiveSeconds() {
    LongPress d;
    auto r = Drive(d, 0, 60 * kS, [](int64_t t) { return t >= 1 * kS; });  // never released
    CHECK(r.triggers == 1);
    CHECK(r.first_trigger >= 6 * kS && r.first_trigger <= 6 * kS + kPoll);  // edge 1 s + 5 s
    // Released and held again past the interval: a second, distinct trigger.
    LongPress e;
    r = Drive(e, 0, 40 * kS, [](int64_t t) { return Held(t, 1 * kS, 8 * kS) || Held(t, 20 * kS, 28 * kS); });
    CHECK(r.triggers == 2);
}
static void NoRepeatWhileHeldAndMinimumInterval() {
    LongPress d;
    auto r = Drive(d, 0, 30 * kS, [](int64_t t) { return Held(t, 1 * kS, 25 * kS); });
    CHECK(r.triggers == 1 && r.suppressed == 0);
    // Second long press 3 s after the first one's release: inside the 10 s interval.
    LongPress e;
    r = Drive(e, 0, 40 * kS, [](int64_t t) { return Held(t, 1 * kS, 7 * kS) || Held(t, 10 * kS, 16 * kS); });
    CHECK(r.triggers == 1 && r.suppressed == 1);
}
static void DebounceOnPress() {
    LongPress d;
    // Contact chatter for 30 ms (< 50 ms debounce) and a spurious 40 ms pulse: no press.
    auto chatter = [](int64_t t) {
        if (t >= 1 * kS && t < 1 * kS + 30 * kMs) return (t / kPoll) % 2 == 0;
        return t >= 3 * kS && t < 3 * kS + 40 * kMs;
    };
    auto r = Drive(d, 0, 20 * kS, chatter);
    CHECK(r.triggers == 0 && !d.pressed());
    // Bouncing at the start of a real press still triggers once, 5 s after the last bounce.
    LongPress e;
    auto bouncing = [](int64_t t) {
        if (t < 1 * kS) return false;
        if (t < 1 * kS + 40 * kMs) return (t / kPoll) % 2 == 0;
        return true;
    };
    r = Drive(e, 0, 20 * kS, bouncing);
    CHECK(r.triggers == 1);
    CHECK(r.first_trigger >= 6 * kS && r.first_trigger <= 6 * kS + 100 * kMs);
}
static void DebounceDuringHoldAndOnRelease() {
    LongPress d;
    // A 40 ms dropout in the middle of the hold must not reset it.
    auto dropout = [](int64_t t) { return t >= 1 * kS && !Held(t, 3 * kS, 3 * kS + 40 * kMs); };
    auto r = Drive(d, 0, 20 * kS, dropout);
    CHECK(r.triggers == 1);
    CHECK(r.first_trigger <= 6 * kS + kPoll);
    // A real release (longer than the debounce) restarts the measurement.
    LongPress e;
    auto restart = [](int64_t t) { return Held(t, 1 * kS, 3 * kS) || Held(t, 3 * kS + 100 * kMs, 6 * kS); };
    r = Drive(e, 0, 20 * kS, restart);
    CHECK(r.triggers == 0);
    // Release bounce after a trigger must not produce a second one.
    LongPress f;
    auto release_bounce = [](int64_t t) {
        if (Held(t, 1 * kS, 8 * kS)) return true;
        return t >= 8 * kS && t < 8 * kS + 60 * kMs && (t / kPoll) % 2 == 0;
    };
    r = Drive(f, 0, 30 * kS, release_bounce);
    CHECK(r.triggers == 1 && r.suppressed == 0);
}
static void HeldAtStartIsIgnoredUntilRelease() {
    LongPress d;
    auto r = Drive(d, 0, 30 * kS, [](int64_t t) { return t < 20 * kS; });
    CHECK(r.triggers == 0);
    CHECK(!d.ignoring_initial_hold());
    // After the release a normal long press works.
    LongPress e;
    r = Drive(e, 0, 60 * kS, [](int64_t t) { return t < 10 * kS || Held(t, 20 * kS, 30 * kS); });
    CHECK(r.triggers == 1 && r.first_trigger >= 25 * kS);
}
static void SamplingGapBreaksContinuity() {
    LongPress d;
    int triggers = 0;
    int64_t t = 0;
    for (; t <= 2 * kS; t += kPoll) d.Sample(t >= 1 * kS, t);
    // The sampler is starved for 7 s; the button could have been released and pressed.
    t += 7 * kS;
    CHECK(d.Sample(true, t) == Event::None);
    CHECK(d.Sample(true, t + kPoll) == Event::None);
    for (int64_t u = t + 2 * kPoll; u <= t + 4900 * kMs; u += kPoll) triggers += d.Sample(true, u) == Event::Triggered;
    CHECK(triggers == 0);
    for (int64_t u = t + 4900 * kMs; u <= t + 5200 * kMs; u += kPoll) triggers += d.Sample(true, u) == Event::Triggered;
    CHECK(triggers == 1);
}
static void ConfigurableHold() {
    Timing timing; timing.hold_us = 3 * kS;
    LongPress d(timing);
    auto r = Drive(d, 0, 10 * kS, [](int64_t t) { return t >= 1 * kS; });
    CHECK(r.triggers == 1 && r.first_trigger >= 4 * kS && r.first_trigger <= 4 * kS + kPoll);
}
static void StatePolicy() {
    CHECK(Decide(kDeviceStateIdle, false) == Action::Enter);
    CHECK(Decide(kDeviceStateListening, false) == Action::Enter);
    CHECK(Decide(kDeviceStateSpeaking, false) == Action::Enter);
    CHECK(Decide(kDeviceStateNotifying, false) == Action::Enter);
    CHECK(Decide(kDeviceStateStarting, false) == Action::Enter);
    CHECK(Decide(kDeviceStateUpgrading, false) == Action::Busy);  // never interrupt an OTA
    CHECK(Decide(kDeviceStateActivating, false) == Action::Busy);
    CHECK(Decide(kDeviceStateConnecting, false) == Action::Busy);
    CHECK(Decide(kDeviceStateWifiConfiguring, false) == Action::AlreadyInConfig);
    CHECK(Decide(kDeviceStateAudioTesting, false) == Action::AlreadyInConfig);
    CHECK(Decide(kDeviceStateIdle, true) == Action::AlreadyInConfig);
    CHECK(Decide(kDeviceStateFatalError, false) == Action::Invalid);
    CHECK(Decide(kDeviceStateUnknown, false) == Action::Invalid);
}

int main(int argc, char** argv) {
    struct { const char* name; void (*fn)(); } cases[] = {
        {"short", ShortPress}, {"long", LongPressTriggersOnceAtFiveSeconds},
        {"repeat", NoRepeatWhileHeldAndMinimumInterval}, {"debounce_press", DebounceOnPress},
        {"debounce_hold", DebounceDuringHoldAndOnRelease}, {"held_at_start", HeldAtStartIsIgnoredUntilRelease},
        {"gap", SamplingGapBreaksContinuity}, {"hold_config", ConfigurableHold}, {"policy", StatePolicy},
    };
    for (auto& c : cases) if (argc == 2 && !std::strcmp(argv[1], c.name)) { c.fn(); return 0; }
    return 2;
}
"""

CASES = ["short", "long", "repeat", "debounce_press", "debounce_hold", "held_at_start",
         "gap", "hold_config", "policy"]


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class BootLongPressModelTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        src = pathlib.Path(cls.tmp.name) / "boot_wifi_test.cc"
        src.write_text(PROGRAM)
        cls.binary = pathlib.Path(cls.tmp.name) / "boot_wifi_test"
        subprocess.run([
            "c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "main"),
            "-I", str(BOARD), str(src), "-o", str(cls.binary)], check=True, timeout=120)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, name):
        subprocess.run([str(self.binary), name], check=True, timeout=10)

    def test_short_press_never_triggers(self):
        self.run_case("short")

    def test_long_press_triggers_once_after_hold(self):
        self.run_case("long")

    def test_no_repeat_while_held_and_minimum_interval(self):
        self.run_case("repeat")

    def test_debounce_on_press(self):
        self.run_case("debounce_press")

    def test_debounce_during_hold_and_on_release(self):
        self.run_case("debounce_hold")

    def test_press_held_at_start_is_ignored_until_release(self):
        self.run_case("held_at_start")

    def test_sampling_gap_restarts_the_hold(self):
        self.run_case("gap")

    def test_hold_time_is_configurable(self):
        self.run_case("hold_config")

    def test_state_policy_never_interrupts_ota_or_activation(self):
        self.run_case("policy")

    def test_every_case_is_registered(self):
        self.assertEqual(set(CASES), set(re.findall(r'\{"(\w+)", ', PROGRAM)))


class PreservedDataContractTests(unittest.TestCase):
    """The long press only delegates to the existing portal; it never erases data."""

    DESTRUCTIVE = re.compile(
        r"nvs_flash_erase|nvs_erase|esp_wifi_restore|SsidManager|RemoveSsid|\bClear\s*\(|"
        r"SystemReset|FactoryReset|esp_partition_erase|Settings\s*[\w]*\(|EraseAll|esp_restart")

    def test_glue_and_model_contain_no_destructive_or_nvs_calls(self):
        for path in (MODEL, GLUE):
            text = re.sub(r"//.*", "", path.read_text())
            self.assertIsNone(self.DESTRUCTIVE.search(text), path.name)

    def test_glue_delegates_to_existing_portal_procedure(self):
        text = re.sub(r"//.*", "", GLUE.read_text())
        self.assertEqual(text.count("EnterWifiConfigMode()"), 1)
        self.assertEqual(text.count("StopConfigAp()"), 1)  # restoration path only

    def _body(self, source, signature):
        start = source.index(signature)
        depth, i = 0, source.index("{", start)
        begin = i
        while True:
            depth += source[i] == "{"
            depth -= source[i] == "}"
            i += 1
            if depth == 0:
                return source[begin:i]

    def test_existing_portal_procedure_is_non_destructive(self):
        source = (ROOT / "main/boards/common/wifi_board.cc").read_text()
        for signature in ("void WifiBoard::EnterWifiConfigMode()", "void WifiBoard::StartWifiConfigMode()",
                          "void WifiBoard::OnWifiConnectTimeout("):
            self.assertIsNone(self.DESTRUCTIVE.search(self._body(source, signature)), signature)
        manager = (ROOT / "managed_components/78__esp-wifi-connect/wifi_manager.cc").read_text()
        for signature in ("void WifiManager::StartConfigAp()", "void WifiManager::StopConfigAp()"):
            self.assertIsNone(self.DESTRUCTIVE.search(self._body(manager, signature)), signature)
        ssid = (ROOT / "managed_components/78__esp-wifi-connect/ssid_manager.cc").read_text()
        # The credential list is loaded read-only and written back only by explicit edits.
        self.assertIn("nvs_open(NVS_NAMESPACE, NVS_READONLY", self._body(ssid, "void SsidManager::LoadFromNvs()"))
        writers = sorted(m.group(1) for m in re.finditer(r"void SsidManager::(\w+)\([^)]*\) \{", ssid)
                         if "SaveToNvs();" in self._body(ssid, m.group(0)))
        self.assertEqual(writers, ["AddSsid", "Clear", "RemoveSsid", "SetDefaultSsid", "UpdateSsidChannel"])

    def test_credentials_only_change_through_explicit_portal_actions(self):
        ap = (ROOT / "managed_components/78__esp-wifi-connect/wifi_configuration_ap.cc").read_text()
        callers = re.findall(r"SsidManager::GetInstance\(\)\.(\w+)\(", ap)
        self.assertEqual(sorted(set(callers)), ["AddSsid", "GetSsidList", "RemoveSsid", "SetDefaultSsid"])
        start = self._body(ap, "void WifiConfigurationAp::Start()")
        self.assertNotIn("SsidManager", start)


class BuildChainTests(unittest.TestCase):
    def test_variant_is_b_plus_only_the_boot_option(self):
        builds = {b["name"]: b["sdkconfig_append"]
                  for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        b, new = dict(x.split("=") for x in builds["spuc-s3-n16r8-dualmic-st7789-2e-b-trace"]), \
            dict(x.split("=") for x in builds[VARIANT])
        self.assertEqual(new.pop("CONFIG_SPUC_BOOT_WIFI_CONFIG"), "y")
        for key, value in new.items():
            self.assertEqual(b.get(key, "n"), value, key)
        for key, value in b.items():
            self.assertEqual(new.get(key), value, key)

    def test_other_variants_do_not_enable_the_option(self):
        for build in json.loads((BOARD / "config.json").read_text())["builds"]:
            enabled = "CONFIG_SPUC_BOOT_WIFI_CONFIG=y" in build["sdkconfig_append"]
            self.assertEqual(enabled, build["name"] in (VARIANT, VARIANT + "-2j1", K2, K2D, K3, K4, K5, K6, K6S, K6E, K6F, KDISP, KEXPR, KEXPR2, KEXPR2P4, KEXPR2P4BI), build["name"])
            sync = "CONFIG_SPUC_BOOT_WIFI_CONFIG_SYNC_CLOSE=y" in build["sdkconfig_append"]
            self.assertEqual(sync, build["name"] in (VARIANT + "-2j1", K2, K2D, K3, K4, K5, K6, K6S, K6E, K6F, KDISP, KEXPR, KEXPR2, KEXPR2P4, KEXPR2P4BI), build["name"])

    def test_kconfig_default_off_and_board_scoped(self):
        text = (ROOT / "main/Kconfig.projbuild").read_text()
        block = text[text.index("config SPUC_BOOT_WIFI_CONFIG\n"):]
        block = block[:block.index("config SPUC_BOOT_WIFI_CONFIG_HOLD_MS")]
        self.assertIn("depends on BOARD_TYPE_SPUC_S3_N16R8_DUALMIC_ST7789", block)
        self.assertIn("USE_HOTSPOT_WIFI_PROVISIONING", block)
        self.assertIn("default n", block)
        self.assertIn("range 3000 15000", text)
        self.assertIn("default 5000", text)

    def test_board_wiring_is_guarded_and_single(self):
        board = (BOARD / "spuc_s3_board.cc").read_text()
        self.assertEqual(board.count("DECLARE_BOARD("), 1)
        self.assertEqual(board.count("boot_wifi_config_button.h"), 1)
        self.assertEqual(board.count("BootButton boot_wifi_button_"), 1)
        for needle in ("#if CONFIG_SPUC_BOOT_WIFI_CONFIG",):
            self.assertGreaterEqual(board.count(needle), 2)
        self.assertIn("constexpr gpio_num_t BOOT_BUTTON_GPIO = GPIO_NUM_0;", (BOARD / "config.h").read_text())

    def test_boot_gpio_is_not_used_by_another_board_function(self):
        config = (BOARD / "config.h").read_text()
        used = re.findall(r"gpio_num_t (\w+) = GPIO_NUM_(\d+);", config)
        boot = [name for name, num in used if num == "0"]
        self.assertEqual(boot, ["BOOT_BUTTON_GPIO"])
        cc = "".join(p.read_text() for p in BOARD.glob("*.cc"))
        self.assertNotRegex(cc, r"GPIO_NUM_0\b")

    def test_no_audio_scheduling_or_display_files_were_touched_by_the_glue(self):
        text = re.sub(r"//.*", "", GLUE.read_text())
        for forbidden in ("xTaskCreate", "vTaskPrioritySet", "PinnedToCore", "spi_", "heap_caps",
                          "audio_service", "AudioService", "Display"):
            self.assertNotIn(forbidden, text)


if __name__ == "__main__":
    unittest.main()
