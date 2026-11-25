#pragma once
#include <lvgl.h>

#include "display/lcd_display.h"
class LvglTheme : public Theme {
public:
    LvglTheme(lv_color_t background, lv_color_t text) : background_(background), text_(text) {}
    lv_color_t background_color() const { return background_; }
    lv_color_t text_color() const { return text_; }

private:
    lv_color_t background_, text_;
};
