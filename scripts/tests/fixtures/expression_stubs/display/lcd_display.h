#pragma once
// Host stand-in for the SpiLcdDisplay of the firmware: the same virtual interface that
// ScreenUpdates drives and ExpressionDisplay overrides, with the pieces of the base class that
// the face depends on (the screen children created by SetupUI, the display lock, the theme).
#include <lvgl.h>

#include <cstdint>
#include <string>
#include <vector>

class Theme {
public:
    virtual ~Theme() = default;
};
using esp_lcd_panel_io_handle_t = void*;
using esp_lcd_panel_handle_t = void*;
struct TestGlyph {
    int v = 0;
};

class DisplayLockGuard;
class SpiLcdDisplay {
public:
    SpiLcdDisplay(void* io, void* panel, int width, int height, int offset_x, int offset_y,
                  bool mirror_x, bool mirror_y, bool swap_xy);
    virtual ~SpiLcdDisplay();
    virtual void SetupUI();
    virtual void SetStatus(const char* status);
    virtual bool SetEmotion(const char* emotion);
    virtual void SetChatMessage(const char* role, const char* content);
    virtual void RemoveChatMessage(const char* role, const char* content);
    virtual void ClearChatMessages();
    virtual void ShowNotification(const char* notification, int duration_ms = 3000);
    virtual void ShowNotification(const std::string& notification, int duration_ms = 3000);
    virtual void SetTheme(Theme* theme);
    virtual bool AddTextGlyphs(const std::vector<TestGlyph>& glyphs, uint8_t bpp);

    lv_display_t* Handle() { return display_; }
    lv_obj_t* top_bar() { return top_bar_; }
    lv_obj_t* bottom_bar() { return bottom_bar_; }
    lv_obj_t* chat_label() { return chat_message_label_; }
    lv_obj_t* emoji_box() { return emoji_box_; }
    lv_obj_t* container() { return container_; }
    Theme* theme() { return current_theme_; }
    // What the base class was asked to do.
    int base_remove_hits = 0;
    int base_status_calls = 0, base_chat_calls = 0, base_notification_calls = 0, base_emotion_calls = 0;
    std::string last_chat_role, last_chat_content;

protected:
    virtual bool Lock(int timeout_ms = 0);
    virtual void Unlock();
    friend class DisplayLockGuard;
    lv_display_t* display_ = nullptr;
    lv_obj_t* container_ = nullptr;
    lv_obj_t* emoji_box_ = nullptr;
    lv_obj_t* top_bar_ = nullptr;
    lv_obj_t* status_bar_ = nullptr;
    lv_obj_t* bottom_bar_ = nullptr;
    // The labels of the real LvglDisplay / LcdDisplay, with the same names.
    lv_obj_t* network_label_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* notification_label_ = nullptr;
    lv_obj_t* mute_label_ = nullptr;
    lv_obj_t* battery_label_ = nullptr;
    lv_obj_t* chat_message_label_ = nullptr;
    lv_obj_t* emoji_label_ = nullptr;
    lv_obj_t* low_battery_popup_ = nullptr;
    Theme* current_theme_ = nullptr;
    bool setup_ui_called_ = false;
};

class DisplayLockGuard {
public:
    explicit DisplayLockGuard(SpiLcdDisplay* d) : d_(d), locked_(d->Lock(30000)) {}
    ~DisplayLockGuard() {
        if (locked_)
            d_->Unlock();
    }
    explicit operator bool() const { return locked_; }

private:
    SpiLcdDisplay* d_;
    bool locked_;
};
