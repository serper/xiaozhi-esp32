#pragma once

#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>

#include <cstdint>

namespace spuc {

// RGB565 in panel coordinates. The white outline exposes clipping/offsets;
// the black center line distinguishes a uniform illuminated panel from pixels.
constexpr uint16_t DiagnosticPixel(int x, int y) {
    if (x < 2 || y < 2 || x >= 238 || y >= 238) {
        return 0xffff;
    }
    if (y == 119 || y == 120) {
        return 0;
    }
    return x < 80 ? 0xf800 : (x < 160 ? 0x07e0 : 0x001f);
}

constexpr uint16_t DiagnosticWirePixel(int x, int y) {
    uint16_t rgb = DiagnosticPixel(x, y);
    // Native S3 is little-endian; the ST7789's configured wire format is big-endian.
    return static_cast<uint16_t>((rgb << 8) | (rgb >> 8));
}

#if CONFIG_SPUC_LCD_DIAGNOSTIC
void ShowLcdDiagnostic(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t panel);
#endif

}  // namespace spuc
