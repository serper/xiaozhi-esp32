#pragma once
#include <cstdint>
namespace spuc {
enum class RowPattern { Solid, Bands, Labels };
constexpr uint16_t RowPixel(RowPattern pattern, uint16_t solid, int x, int y) {
    if (pattern == RowPattern::Solid)
        return solid;
    if (pattern == RowPattern::Bands)
        return (y / 8) % 2 ? 0x001f : 0xffff;
    // White field, red marks every eight rows, numeric Y labels (3x5 font).
    if (y % 8 == 0)
        return 0xf800;
    constexpr uint16_t digits[] = {0x7b6f, 0x2492, 0x73e7, 0x73cf, 0x5bc9,
                                   0x79cf, 0x79ef, 0x7249, 0x7bef, 0x7bcf};
    int row = y % 8 - 2;
    if (row >= 0 && row < 5 && x >= 4 && x < 15) {
        int cell = (x - 4) / 4, col = (x - 4) % 4;
        int number = y / 8 * 8;
        int divisor = cell == 0 ? 100 : cell == 1 ? 10 : 1;
        int digit = number / divisor % 10;
        if (col < 3 && (digits[digit] & (1u << (14 - row * 3 - col))))
            return 0;
    }
    return 0xffff;
}
constexpr uint16_t RowWirePixel(uint16_t pixel) { return (pixel << 8) | (pixel >> 8); }
}  // namespace spuc
#if CONFIG_SPUC_ROW_DIAGNOSTIC
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
namespace spuc {
void ShowRowDiagnostic(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t panel);
}
#endif
