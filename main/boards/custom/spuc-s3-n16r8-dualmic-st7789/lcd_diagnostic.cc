#include "lcd_diagnostic.h"

#if CONFIG_SPUC_LCD_DIAGNOSTIC

#include "config.h"

#include <esp_heap_caps.h>
#include <esp_log.h>

namespace spuc {

void ShowLcdDiagnostic(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t panel) {
    static_assert(DISPLAY_WIDTH == 240 && DISPLAY_HEIGHT == 240);
    auto* row = static_cast<uint16_t*>(
        heap_caps_malloc(DISPLAY_WIDTH * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    ESP_ERROR_CHECK(row ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));
    ESP_LOGI("SpucLCD", "Direct RGB565 pattern: 240x240, white outline, RGB bars, before LVGL");
    for (int y = 0; y < DISPLAY_HEIGHT; ++y) {
        for (int x = 0; x < DISPLAY_WIDTH; ++x) {
            row[x] = DiagnosticWirePixel(x, y);
        }
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, y, DISPLAY_WIDTH, y + 1, row));
        // IDF documents tx_param as a drain of previously queued color transfers.
        // -1 sends no command. Wait before reusing/freeing DMA memory; no LVGL
        // task or competing completion callback exists at this point in boot.
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, -1, nullptr, 0));
    }
    heap_caps_free(row);
    ESP_LOGI("SpucLCD", "Direct pattern transfers completed");
}

}  // namespace spuc

#endif
