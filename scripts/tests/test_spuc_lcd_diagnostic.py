"""Check fixed board pins and the real pre-LVGL pattern with delayed SPI DMA."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_spuc_dualmic import BOARD, ROOT, STUBS


class SpucLcdConfigurationTests(unittest.TestCase):
    def test_dedicated_spi_without_cs_and_pattern_precedes_lvgl(self):
        source = (BOARD / "spuc_s3_board.cc").read_text()
        self.assertIn("io.cs_gpio_num = GPIO_NUM_NC;", source)
        self.assertIn("io.spi_mode = DISPLAY_SPI_MODE;", source)
        self.assertIn("esp_lcd_new_panel_st7789", source)
        self.assertLess(source.index("esp_lcd_panel_reset"), source.index("esp_lcd_panel_init"))
        self.assertLess(source.index("spuc::ShowLcdDiagnostic"), source.index("new SpiLcdDisplay"))
        self.assertEqual(source.count("DECLARE_BOARD("), 1)


@unittest.skipUnless(shutil.which("c++"), "requires a host C++ compiler")
class SpucLcdDiagnosticTests(unittest.TestCase):
    def test_pattern_wire_order_and_dma_lifetime(self):
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            stubs = {
                "driver/gpio.h": STUBS["driver/gpio.h"],
                "esp_err.h": """#pragma once
#include <cassert>
using esp_err_t=int;
constexpr int ESP_OK=0,ESP_ERR_NO_MEM=1;
#define ESP_ERROR_CHECK(x) do {assert((x)==ESP_OK);} while(0)
""",
                "esp_lcd_panel_io.h": """#pragma once
#include <cstddef>
#include "esp_err.h"
using esp_lcd_panel_io_handle_t=void*;
int esp_lcd_panel_io_tx_param(void*,int,const void*,size_t);
""",
                "esp_lcd_panel_ops.h": """#pragma once
using esp_lcd_panel_handle_t=void*;
int esp_lcd_panel_disp_on_off(void*,bool);
int esp_lcd_panel_draw_bitmap(void*,int,int,int,int,const void*);
""",
                "esp_heap_caps.h": """#pragma once
#include <cstddef>
constexpr int MALLOC_CAP_DMA=1,MALLOC_CAP_INTERNAL=2;
void* heap_caps_malloc(size_t,int);
void heap_caps_free(void*);
""",
                "esp_log.h": STUBS["esp_log.h"],
            }
            for name, text in stubs.items():
                path = directory / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text)
            source = directory / "lcd.cc"
            source.write_text((ROOT / "scripts/tests/fixtures/spuc_lcd_driver.cc").read_text())
            binary = directory / "lcd-test"
            for mode, hz, flags in [(3, 40000000, [])]:
                with self.subTest(mode=mode, hz=hz):
                    subprocess.run([
                        "c++", "-std=c++23", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fno-sanitize-recover=undefined",
                        "-DCONFIG_SPUC_LCD_DIAGNOSTIC=1", f"-DTEST_SPI_MODE={mode}", f"-DTEST_SPI_HZ={hz}", *flags,
                        "-I", str(directory), "-I", str(BOARD),
                        str(source), str(BOARD / "lcd_diagnostic.cc"), "-o", str(binary),
                    ], check=True)
                    subprocess.run([str(binary)], check=True, timeout=10)
