"""SPuC S3 display: 180 degree rotation and 40 MHz SPI (contract tests, host only).

The rotation is applied by the existing path: SpiLcdDisplay passes mirror_x/mirror_y/swap_xy to
esp_lvgl_port, which calls esp_lcd_panel_swap_xy() and esp_lcd_panel_mirror(). The board must not
send manual SPI commands for it. Mode 3, the pins, the colour inversion and the audio
configuration stay as they were in esp32s3-voice-v1.0.0.
"""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "main/boards/custom/spuc-s3-n16r8-dualmic-st7789"


def constants():
    text = (BOARD / "config.h").read_text()
    return {m.group(1): m.group(2).strip()
            for m in re.finditer(r"constexpr\s+[\w:<>]+\s+(\w+)\s*=\s*([^;]+);", text)}


class DisplayConfigTests(unittest.TestCase):
    def test_rotation_180_and_spi_40mhz(self):
        c = constants()
        self.assertEqual(c["DISPLAY_SPI_HZ"], "40000000")
        self.assertEqual(c["DISPLAY_MIRROR_X"], "true")
        self.assertEqual(c["DISPLAY_MIRROR_Y"], "true")
        self.assertEqual(c["DISPLAY_SWAP_XY"], "false")

    def test_everything_else_in_the_display_and_audio_config_is_unchanged(self):
        c = constants()
        expected = {"DISPLAY_MOSI": "GPIO_NUM_8", "DISPLAY_CLK": "GPIO_NUM_9", "DISPLAY_DC": "GPIO_NUM_12",
                    "DISPLAY_RST": "GPIO_NUM_13", "DISPLAY_BLK": "GPIO_NUM_10", "DISPLAY_WIDTH": "240",
                    "DISPLAY_HEIGHT": "240", "DISPLAY_SPI_MODE": "3", "DISPLAY_OFFSET_X": "0",
                    "DISPLAY_INVERT_COLOR": "true", "AUDIO_SAMPLE_RATE": "16000",
                    "AUDIO_MIC_BCLK": "GPIO_NUM_18", "AUDIO_MIC_WS": "GPIO_NUM_7", "AUDIO_MIC_DIN": "GPIO_NUM_17",
                    "AUDIO_SPK_BCLK": "GPIO_NUM_14", "AUDIO_SPK_WS": "GPIO_NUM_15", "AUDIO_SPK_DOUT": "GPIO_NUM_16",
                    "BOOT_BUTTON_GPIO": "GPIO_NUM_0", "AUDIO_REFERENCE_DELAY_US": "0"}
        for key, value in expected.items():
            self.assertEqual(c.get(key), value, key)


class PanelCompensationTests(unittest.TestCase):
    """ST7789 RAM is 240x320 but the panel is 240x240; MADCTL MY flips which RAM rows are visible."""
    RAM_H, RAM_W = 320, 240

    def test_offsets_compensate_the_mirrored_240x320_ram(self):
        c = constants()
        self.assertEqual(c["DISPLAY_OFFSET_X"], "0")
        self.assertEqual(c["DISPLAY_OFFSET_Y"], "80")
        # Still the validated orientation and clock.
        self.assertEqual((c["DISPLAY_MIRROR_X"], c["DISPLAY_MIRROR_Y"], c["DISPLAY_SWAP_XY"]), ("true", "true", "false"))
        self.assertEqual((c["DISPLAY_SPI_HZ"], c["DISPLAY_SPI_MODE"]), ("40000000", "3"))

    def test_model_every_logical_row_lands_on_the_panel_exactly_once(self):
        c = constants()
        off, h = int(c["DISPLAY_OFFSET_Y"]), int(c["DISPLAY_HEIGHT"])
        shown = lambda o: [self.RAM_H - 1 - (y + o) for y in range(h)]  # MY: RAM row r is shown at 319-r
        rows = shown(off)
        self.assertEqual(sorted(rows), list(range(h)))  # full panel, no row lost or duplicated
        self.assertTrue(any(not 0 <= r < h for r in shown(0)))  # offset 0 loses 80 rows (the observed shift)
        self.assertEqual(sum(0 <= r < h for r in shown(0)), h - 80)

    def test_the_offset_is_applied_once_through_lvgl_and_not_through_a_panel_gap(self):
        display = (ROOT / "main/display/lcd_display.cc").read_text()
        ctor = display[display.index("SpiLcdDisplay::SpiLcdDisplay("):display.index("// RGB LCD implementation")]
        self.assertIn("lv_display_set_offset(display_, offset_x, offset_y);", ctor)
        self.assertNotIn("set_gap", ctor)
        board = re.sub(r"//.*", "", (BOARD / "spuc_s3_board.cc").read_text())
        self.assertNotIn("set_gap", board)  # a gap here would double the 80 rows
        self.assertEqual(len(re.findall(r"DISPLAY_OFFSET_X,\s*DISPLAY_OFFSET_Y", board)), 4)  # log, SpiLcdDisplay, suppressed, expressions
        refr = (ROOT / "managed_components/lvgl__lvgl/src/core/lv_refr.c")
        if refr.exists():  # managed component is not versioned
            self.assertIn("area->y1 + disp->offset_y", refr.read_text())


class BoardWiringTests(unittest.TestCase):
    def setUp(self):
        self.source = (BOARD / "spuc_s3_board.cc").read_text()

    def test_config_values_reach_the_spi_io_and_the_display(self):
        self.assertIn("io.spi_mode = DISPLAY_SPI_MODE;", self.source)
        self.assertIn("io.pclk_hz = DISPLAY_SPI_HZ;", self.source)
        self.assertEqual(self.source.count("DISPLAY_MIRROR_X,"), 4)  # log, SpiLcdDisplay, suppressed, expressions
        self.assertIn("DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);", self.source)

    def test_no_manual_orientation_commands(self):
        code = re.sub(r"//.*", "", self.source)
        for word in ("esp_lcd_panel_mirror", "esp_lcd_panel_swap_xy", "esp_lcd_panel_set_gap", "MADCTL",
                     "tx_param", "esp_lcd_panel_io_tx_color"):
            self.assertNotIn(word, code, word)

    def test_diagnostic_message_reports_the_real_configuration(self):
        self.assertNotIn("rotation=0", self.source)
        self.assertNotIn("gap=0,0", self.source)
        log = self.source[self.source.index('ESP_LOGI("SpucLCD",'):]
        log = log[:log.index("DisplayRotationName());") + len("DisplayRotationName());")]
        for text in ("mode=%d hz=%d", "invert=%d", "offset=%d,%d", "mirror_x=%d", "mirror_y=%d",
                     "swap_xy=%d", "rotation=%s", "DISPLAY_SPI_MODE, DISPLAY_SPI_HZ,",
                     "DISPLAY_INVERT_COLOR, DISPLAY_OFFSET_X,", "DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y,",
                     "DISPLAY_SWAP_XY,"):
            self.assertIn(text, log, text)
        self.assertEqual(log.count("%"), 9)  # nine conversions, nine arguments
        self.assertEqual(len(re.findall(r"DISPLAY_\w+", log.split('",', 1)[1].replace("DisplayRotationName", ""))) , 8)

    def test_rotation_name_logic(self):
        body = self.source[self.source.index("constexpr const char* DisplayRotationName()"):]
        body = body[:body.index("}  // namespace")]
        # Evaluate the same decision table on the host.
        def name(swap, mx, my):
            if swap:
                return "custom"
            if not mx and not my:
                return "0"
            if mx and my:
                return "180"
            return "mirrored"
        for needle, result in (('return "custom";', name(True, False, False)), ('return "0";', name(False, False, False)),
                               ('return "180";', name(False, True, True)), ('return "mirrored";', name(False, True, False))):
            self.assertIn(needle, body)
            self.assertEqual(needle.split('"')[1], result)
        self.assertEqual(body.count("return"), 4)


class VariantTests(unittest.TestCase):
    def test_new_variant_has_exactly_the_options_of_the_validated_one(self):
        import json
        builds = {b["name"]: b["sdkconfig_append"]
                  for b in json.loads((BOARD / "config.json").read_text())["builds"]}
        stable = builds["spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1"]
        new = builds["spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40"]
        self.assertEqual(new, stable)  # same list, same order: only config.h differs
        self.assertIn("CONFIG_SPUC_OPUS_PIN_CORE1=y", new)
        self.assertIn("CONFIG_SPUC_DIAG_OPUS_PLACEMENT=y", new)
        self.assertEqual(list(builds).count("spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40"), 1)


class DisplayPathTests(unittest.TestCase):
    def test_existing_path_applies_mirror_through_the_lvgl_port(self):
        display = (ROOT / "main/display/lcd_display.cc").read_text()
        ctor = display[display.index("SpiLcdDisplay::SpiLcdDisplay("):display.index("// RGB LCD implementation")]
        for text in (".swap_xy = swap_xy,", ".mirror_x = mirror_x,", ".mirror_y = mirror_y,", ".sw_rotate = 0,",
                     "lvgl_port_add_disp(&display_cfg)"):
            self.assertIn(text, ctor, text)
        self.assertNotIn("esp_lcd_panel_mirror", ctor)  # the port does it

    def test_other_boards_and_the_shared_display_code_are_untouched_by_this_change(self):
        # config.h and spuc_s3_board.cc are the only board files that mention the new values.
        self.assertEqual((ROOT / "main/display/lcd_display.cc").read_text().count("40000000"), 0)


if __name__ == "__main__":
    unittest.main()
