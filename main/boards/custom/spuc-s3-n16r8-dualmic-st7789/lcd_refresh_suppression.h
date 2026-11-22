#pragma once

#include "display/lcd_display.h"

namespace spuc {
// Fixed boot-time experiment for this RGB565, swap-bytes, partial SPI display.
// No runtime toggle: never replace an active flush callback without draining DMA.
class RefreshSuppressedLcdDisplay : public SpiLcdDisplay {
public:
    RefreshSuppressedLcdDisplay(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t panel,
                                int width, int height, int offset_x, int offset_y, bool mirror_x,
                                bool mirror_y, bool swap_xy)
        : SpiLcdDisplay(io, panel, width, height, offset_x, offset_y, mirror_x, mirror_y, swap_xy) {
        ESP_ERROR_CHECK(display_ ? ESP_OK : ESP_ERR_INVALID_STATE);
        {
            DisplayLockGuard lock(this);
            ESP_ERROR_CHECK(lock ? ESP_OK : ESP_ERR_TIMEOUT);
            // SPI IO drains queued transfers before tx_param. -1/null/0 sends
            // neither a command nor parameters. Old real callbacks finish first.
            ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(panel_io_, -1, nullptr, 0));
            lv_display_set_flush_cb(display_, FlushWithoutSpi);
        }
        ESP_LOGI("SpucLCD",
                 "LVGL SPI refresh suppressed; startup transfers drained; render retained");
    }

private:
    static void FlushWithoutSpi(lv_display_t* display, const lv_area_t* area, uint8_t* pixels) {
        // Preserve the existing port's in-place RGB565 conversion, then complete
        // synchronously. No pixel submission means no later DMA completion.
        lv_draw_sw_rgb565_swap(pixels, lv_area_get_size(area));
        lv_display_flush_ready(display);
    }
};
}  // namespace spuc
