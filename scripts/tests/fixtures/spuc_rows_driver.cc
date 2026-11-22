#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "config.h"
#include "row_diagnostic.h"

static bool pending = false, fail_full = false;
static uint8_t* allocation = nullptr;
static size_t allocated_bytes = 0;
static const uint16_t* source = nullptr;
static int y0 = 0, y1 = 0, screen = 0, next_y = 0, transfers = 0, holds = 0;
static int64_t clock_us = 0;
static uint64_t hash = 0, comparison_hash = 0;
void* heap_caps_malloc(size_t bytes, int caps) {
    assert(!allocation && !pending && caps == 3);
    assert(bytes == 3840 || bytes == 115200);
    if (bytes == 115200 && fail_full)
        return nullptr;
    allocation = static_cast<uint8_t*>(std::malloc(bytes + 32));
    assert(allocation);
    std::memset(allocation, 0xa5, bytes + 32);
    allocated_bytes = bytes;
    return allocation + 16;
}
void heap_caps_free(void* ptr) {
    assert(!pending && ptr == allocation + 16);
    for (int i = 0; i < 16; ++i)
        assert(allocation[i] == 0xa5 && allocation[16 + allocated_bytes + i] == 0xa5);
    std::free(allocation);
    allocation = nullptr;
}
size_t heap_caps_get_largest_free_block(int) { return 10000; }
int64_t esp_timer_get_time() { return clock_us++; }
int esp_lcd_panel_disp_on_off(void*, bool on) {
    assert(on);
    return 0;
}
int esp_lcd_panel_draw_bitmap(void*, int x, int y, int xe, int ye, const void* data) {
    assert(!pending && allocation && x == 0 && xe == 240 && y == next_y && y >= 0 && ye > y &&
           ye <= 240);
    int expected = screen == 7 ? 1 : screen == 9 ? 240 : 8;
    assert(ye - y == expected && size_t((ye - y) * 240 * 2) <= allocated_bytes);
    pending = true;
    source = static_cast<const uint16_t*>(data);
    y0 = y;
    y1 = ye;
    return 0;
}
int esp_lcd_panel_io_tx_param(void*, int command, const void*, size_t count) {
    assert(pending && command == -1 && count == 0);
    static constexpr uint16_t colors[] = {0xf800, 0x07e0, 0x001f, 0xffff, 0};
    for (int y = y0; y < y1; ++y)
        for (int x = 0; x < 240; ++x) {
            auto wire = source[(y - y0) * 240 + x];
            uint16_t pixel = spuc::RowWirePixel(wire);
            if (screen < 5)
                assert(pixel == colors[screen]);
            else if (screen == 5)
                assert(pixel == ((y / 8) % 2 ? 0x001f : 0xffff));
            else {
                assert(pixel == 0xffff || pixel == 0xf800 || pixel == 0);
                if (y % 8 == 0)
                    assert(pixel == 0xf800);
                if (x > 15 && y % 8 != 0)
                    assert(pixel == 0xffff);
            }
            hash = hash * 131 + pixel;
        }
    ++transfers;
    next_y = y1;
    pending = false;
    return 0;
}
void vTaskDelay(unsigned ticks) {
    assert(!pending && next_y == 240);
    assert(ticks == (screen < 5 ? 200 : screen == 6 ? 1000 : 600));
    if (screen == 6)
        comparison_hash = hash;
    if (screen >= 7)
        assert(hash == comparison_hash);
    next_y = 0;
    hash = 0;
    ++screen;
    ++holds;
}
int main(int argc, char**) {
    fail_full = argc > 1;
    // Independent expected font/ruler checks, no negative shifts or invalid digit indexes.
    assert(spuc::RowPixel(spuc::RowPattern::Labels, 0, 4, 2) == 0);
    assert(spuc::RowPixel(spuc::RowPattern::Labels, 0, 100, 7) == 0xffff);
    assert(spuc::RowPixel(spuc::RowPattern::Labels, 0, 239, 232) == 0xf800);
    for (int y = 0; y < 240; ++y)
        for (int x = 0; x < 240; ++x)
            assert(spuc::RowWirePixel(
                       spuc::RowWirePixel(spuc::RowPixel(spuc::RowPattern::Labels, 0, x, y))) ==
                   spuc::RowPixel(spuc::RowPattern::Labels, 0, x, y));
    spuc::ShowRowDiagnostic(nullptr, nullptr);
    assert(!pending && !allocation && screen == (fail_full ? 9 : 10));
    assert(holds == (fail_full ? 9 : 10) && transfers == (fail_full ? 480 : 481));
}
