#include "row_diagnostic.h"
#if CONFIG_SPUC_ROW_DIAGNOSTIC
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <algorithm>
#include "config.h"
namespace spuc {
namespace {
void Paint(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t panel, RowPattern pattern,
           uint16_t solid, uint16_t* buffer, int rows, const char* name, int hold_ms) {
    int64_t start = esp_timer_get_time();
    ESP_LOGI("SpucRows", "BEGIN %s rows_per_transfer=%d hold_ms=%d", name, rows, hold_ms);
    int transfers = 0;
    for (int y = 0; y < DISPLAY_HEIGHT; y += rows) {
        int count = std::min(rows, DISPLAY_HEIGHT - y);
        for (int dy = 0; dy < count; ++dy)
            for (int x = 0; x < DISPLAY_WIDTH; ++x)
                buffer[dy * DISPLAY_WIDTH + x] = RowWirePixel(RowPixel(pattern, solid, x, y + dy));
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel, 0, y, DISPLAY_WIDTH, y + count, buffer));
        // Drain queued color DMA before modifying/freeing the source buffer.
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, -1, nullptr, 0));
        ++transfers;
    }
    ESP_LOGI("SpucRows", "READY %s transfers=%d paint_us=%lld", name, transfers,
             esp_timer_get_time() - start);
    vTaskDelay(pdMS_TO_TICKS(hold_ms));
}
}  // namespace
void ShowRowDiagnostic(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t panel) {
    static_assert(DISPLAY_WIDTH == 240 && DISPLAY_HEIGHT == 240);
    static_assert(DISPLAY_SPI_MODE == 3 && DISPLAY_SPI_HZ == 1000000);
    constexpr size_t caps = MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL;
    auto* strip = static_cast<uint16_t*>(heap_caps_malloc(240 * 8 * sizeof(uint16_t), caps));
    ESP_ERROR_CHECK(strip ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));
    Paint(io, panel, RowPattern::Solid, 0xf800, strip, 8, "A RED", 2000);
    Paint(io, panel, RowPattern::Solid, 0x07e0, strip, 8, "A GREEN", 2000);
    Paint(io, panel, RowPattern::Solid, 0x001f, strip, 8, "A BLUE", 2000);
    Paint(io, panel, RowPattern::Solid, 0xffff, strip, 8, "A WHITE", 2000);
    Paint(io, panel, RowPattern::Solid, 0x0000, strip, 8, "A BLACK", 2000);
    Paint(io, panel, RowPattern::Bands, 0, strip, 8, "B 8-ROW BANDS", 6000);
    Paint(io, panel, RowPattern::Labels, 0, strip, 8, "C Y LABELS", 10000);
    Paint(io, panel, RowPattern::Labels, 0, strip, 1, "D SINGLE ROW", 6000);
    Paint(io, panel, RowPattern::Labels, 0, strip, 8, "D 8 ROWS", 6000);
    heap_caps_free(strip);
    auto* frame = static_cast<uint16_t*>(heap_caps_malloc(240 * 240 * sizeof(uint16_t), caps));
    if (frame) {
        Paint(io, panel, RowPattern::Labels, 0, frame, 240, "D FULL FRAME", 6000);
        heap_caps_free(frame);
    } else {
        ESP_LOGW("SpucRows", "SKIP D FULL FRAME: need=115200 largest_dma=%u",
                 unsigned(heap_caps_get_largest_free_block(caps)));
    }
    ESP_LOGI("SpucRows", "END row diagnostics; hand over to LVGL");
}
}  // namespace spuc
#endif
