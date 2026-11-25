#include "config.h"
#include "lcd_diagnostic.h"

#include <cassert>
#include <cstdlib>

static_assert(DISPLAY_MOSI == 8 && DISPLAY_CLK == 9 && DISPLAY_DC == 12);
#ifndef TEST_SPI_HZ
#define TEST_SPI_HZ 40000000
#define TEST_SPI_MODE 3
#endif
static_assert(DISPLAY_RST == 13 && DISPLAY_BLK == 10 && DISPLAY_SPI_HZ == TEST_SPI_HZ);
static_assert(DISPLAY_SPI_MODE == TEST_SPI_MODE);
static_assert(DISPLAY_WIDTH == 240 && DISPLAY_HEIGHT == 240);
static_assert(spuc::DiagnosticPixel(20, 20) == 0xf800);
static_assert(spuc::DiagnosticPixel(100, 20) == 0x07e0);
static_assert(spuc::DiagnosticPixel(200, 20) == 0x001f);
static_assert(spuc::DiagnosticPixel(0, 80) == 0xffff);
static_assert(spuc::DiagnosticPixel(239, 80) == 0xffff);
static_assert(spuc::DiagnosticPixel(80, 239) == 0xffff);
static_assert(spuc::DiagnosticPixel(80, 120) == 0);
static_assert(spuc::DiagnosticWirePixel(20, 20) == 0x00f8);

static bool on = false, pending = false, allocated = false;
static int rows = 0, drained = 0;
static const uint16_t* color;

void* heap_caps_malloc(size_t bytes, int caps) {
    assert(bytes == 480 && caps == 3 && !allocated);
    allocated = true;
    return std::malloc(bytes);
}
void heap_caps_free(void* pointer) {
    assert(!pending && allocated && drained == 240);
    allocated = false;
    std::free(pointer);
}
int esp_lcd_panel_disp_on_off(void*, bool value) {
    on = value;
    return 0;
}
int esp_lcd_panel_draw_bitmap(void*, int x, int y, int x_end, int y_end, const void* data) {
    assert(on && allocated && !pending);
    assert(x == 0 && y == rows && x_end == 240 && y_end == rows + 1);
    pending = true;
    color = static_cast<const uint16_t*>(data);
    ++rows;
    return 0;  // DMA has NOT consumed the memory yet.
}
int esp_lcd_panel_io_tx_param(void*, int command, const void* params, size_t bytes) {
    assert(command == -1 && params == nullptr && bytes == 0 && pending);
    for (int x = 0; x < 240; ++x) {
        assert(color[x] == spuc::DiagnosticWirePixel(x, drained));
    }
    pending = false;
    ++drained;
    return 0;
}
int main() {
    spuc::ShowLcdDiagnostic(nullptr, nullptr);
    assert(on && rows == 240 && drained == 240 && !allocated);
}
