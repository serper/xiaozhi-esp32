"""Exercise real row diagnostics with delayed DMA, canaries and allocation failure."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from test_spuc_dualmic import BOARD, ROOT, STUBS

@unittest.skipUnless(shutil.which('c++'), 'requires native C++ compiler')
class RowDiagnosticTests(unittest.TestCase):
    def test_regions_pixels_dma_lifetime_and_full_frame_fallback(self):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)
            stubs={
                'driver/gpio.h':STUBS['driver/gpio.h'],
                'esp_log.h':STUBS['esp_log.h']+'\n#define ESP_LOGW(...) fake_log(__VA_ARGS__)\n',
                'esp_lcd_panel_io.h':'#pragma once\n#include <cstddef>\n#include <cassert>\nusing esp_lcd_panel_io_handle_t=void*;\nconstexpr int ESP_OK=0,ESP_ERR_NO_MEM=1;\n#define ESP_ERROR_CHECK(x) do {assert((x)==ESP_OK);} while(0)\nint esp_lcd_panel_io_tx_param(void*,int,const void*,size_t);\n',
                'esp_lcd_panel_ops.h':'#pragma once\nusing esp_lcd_panel_handle_t=void*;\nint esp_lcd_panel_disp_on_off(void*,bool);\nint esp_lcd_panel_draw_bitmap(void*,int,int,int,int,const void*);\n',
                'esp_heap_caps.h':'#pragma once\n#include <cstddef>\nconstexpr int MALLOC_CAP_DMA=1,MALLOC_CAP_INTERNAL=2;\nvoid* heap_caps_malloc(size_t,int);\nvoid heap_caps_free(void*);\nsize_t heap_caps_get_largest_free_block(int);\n',
                'esp_timer.h':STUBS['esp_timer.h'],
                'freertos/FreeRTOS.h':'#pragma once\n#define pdMS_TO_TICKS(ms) ((ms)/10)\n',
                'freertos/task.h':'#pragma once\nvoid vTaskDelay(unsigned);\n',
            }
            for name,text in stubs.items():
                f=p/name;f.parent.mkdir(parents=True,exist_ok=True);f.write_text(text)
            binary=p/'rows'
            subprocess.run(['c++','-std=c++23','-Wall','-Wextra','-Werror','-fsanitize=undefined','-fno-sanitize-recover=undefined','-DCONFIG_SPUC_ROW_DIAGNOSTIC=1','-DCONFIG_SPUC_LCD_MODE3=1','-DCONFIG_SPUC_LCD_SLOW_SPI=1','-I',str(p),'-I',str(BOARD),str(ROOT/'scripts/tests/fixtures/spuc_rows_driver.cc'),str(BOARD/'row_diagnostic.cc'),'-o',str(binary)],check=True)
            for args in [[],['fail-full']]:
                with self.subTest(args=args):subprocess.run([str(binary),*args],check=True,timeout=10)
