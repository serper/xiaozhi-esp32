#include <sdkconfig.h>

#if CONFIG_SPUC_EXPRESSIONS

#include "expression_display.h"

#include <cstring>

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "display/lvgl_display/lvgl_theme.h"
#include "single_line_text.h"

namespace spuc {

namespace {
constexpr const char* TAG = "SpucExpr";

uint64_t NowUs(void*) { return static_cast<uint64_t>(esp_timer_get_time()); }

DeviceState CurrentState(void*) { return Application::GetInstance().GetDeviceState(); }

#if CONFIG_SPUC_EXPRESSIONS_OVAL
// expressions-2: the eye scene is always pure black, whatever the theme, and the colours are
// chosen for contrast on black (WCAG contrast of at least 4.5:1 against #000000, checked by the
// host tests).
expr::EyeColors ColorsFromTheme(Theme*) {
    expr::EyeColors c{};
    c.background = lv_color_black();
    c.pupil = lv_color_black();
    c.palette[static_cast<int>(expr::Palette::kNormal)] = lv_color_hex(0x00E5FF);     // idle: cyan
    c.palette[static_cast<int>(expr::Palette::kListening)] = lv_color_hex(0x2979FF);  // vivid blue
    c.palette[static_cast<int>(expr::Palette::kThinking)] = lv_color_hex(0xB388FF);   // lavender
    c.palette[static_cast<int>(expr::Palette::kSpeaking)] = lv_color_hex(0x00E676);  // bright green
    c.palette[static_cast<int>(expr::Palette::kNotice)] = lv_color_hex(0xFFC400);    // amber
    c.palette[static_cast<int>(expr::Palette::kSystem)] = lv_color_hex(0xB0BEC5);    // blue grey
    c.palette[static_cast<int>(expr::Palette::kError)] = lv_color_hex(0xFF1744);     // red
    c.sad = lv_color_hex(0x7E96C8);  // muted steel blue
    return c;
}
#else
expr::EyeColors ColorsFromTheme(Theme* theme) {
    expr::EyeColors c{};
    const lv_color_t fallback_bg = lv_color_white();
    const lv_color_t fallback_fg = lv_color_black();
    LvglTheme* lvgl_theme = static_cast<LvglTheme*>(theme);
    c.background = lvgl_theme != nullptr ? lvgl_theme->background_color() : fallback_bg;
    c.palette[static_cast<int>(expr::Palette::kNormal)] =
        lvgl_theme != nullptr ? lvgl_theme->text_color() : fallback_fg;
    c.palette[static_cast<int>(expr::Palette::kListening)] = lv_color_hex(0x2D9CDB);
    c.palette[static_cast<int>(expr::Palette::kThinking)] = lv_color_hex(0xF2994A);
    c.palette[static_cast<int>(expr::Palette::kSpeaking)] = lv_color_hex(0x27AE60);
    c.palette[static_cast<int>(expr::Palette::kNotice)] = lv_color_hex(0xF2C94C);
    c.palette[static_cast<int>(expr::Palette::kSystem)] = lv_color_hex(0x9B51E0);
    c.palette[static_cast<int>(expr::Palette::kError)] = lv_color_hex(0xEB5757);
    c.pupil = c.background;
    c.sad = c.palette[static_cast<int>(expr::Palette::kNormal)];
    return c;
}
#endif
}  // namespace

ExpressionDisplay::ExpressionDisplay(esp_lcd_panel_io_handle_t panel_io,
                                     esp_lcd_panel_handle_t panel, int width, int height,
                                     int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                                     bool swap_xy)
    : SpiLcdDisplay(panel_io, panel, width, height, offset_x, offset_y, mirror_x, mirror_y,
                    swap_xy) {
#if CONFIG_SPUC_EXPRESSIONS_DIAG
    config_.report_ms = 10000;
#endif
}

void ExpressionDisplay::SetupUI() {
    SpiLcdDisplay::SetupUI();
    if (eyes_ready_ || display_ == nullptr || emoji_box_ == nullptr)
        return;
    DisplayLockGuard lock(this);
    if (!lock) {
        ESP_LOGE(TAG, "no display lock: the face is not created, the classic emoji stays");
        return;
    }
    expr::Ports ports;
    ports.now_us = NowUs;
    ports.device_state = CurrentState;
    ports.ctx = this;
    const expr::DriverConfig& config = config_;
#if CONFIG_SPUC_EXPRESSIONS_DIAG
    ports.log = [](void*, const char* line) { ESP_LOGI(TAG, "%s", line); };
    ports.on_timer = [](void* ctx) {
        // The timer runs in the LVGL task: remember it so its own lock use is not measured.
        static_cast<ExpressionDisplay*>(ctx)->lvgl_task_ = xTaskGetCurrentTaskHandle();
    };
#endif
    // The face goes right above the background container and below every bar and label.
    if (!driver_.Init(display_, lv_screen_active(), 1, &renderer_, ColorsFromTheme(current_theme_),
                      ports, config)) {
        ESP_LOGE(TAG, "the face could not be created, the classic emoji stays");
        return;
    }
    lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
#if CONFIG_SPUC_EXPRESSIONS_OVAL
    ApplyDarkChrome();
#endif
    eyes_ready_ = true;
    ESP_LOGI(TAG, "face ready: %u LVGL objects, model %u B",
             static_cast<unsigned>(driver_.renderer().object_count()),
             static_cast<unsigned>(sizeof(expr::ExpressionModel)));
}

// Every device state change of the application writes a status line, so this is the prompt
// signal to read the new state; the timer's slow poll only covers states that arrive alone.
void ExpressionDisplay::SetStatus(const char* status) {
    SpiLcdDisplay::SetStatus(status);
    if (!eyes_ready_)
        return;
    DisplayLockGuard lock(this);
    if (lock)
        driver_.Wake();
}

bool ExpressionDisplay::SetEmotion(const char* emotion) {
    if (!eyes_ready_)
        return SpiLcdDisplay::SetEmotion(emotion);
    DisplayLockGuard lock(this);
    if (!lock)
        return false;
    // The classic emoji is hidden: it is neither loaded nor updated.
    return driver_.OnEmotion(emotion);
}

void ExpressionDisplay::SetChatMessage(const char* role, const char* content) {
#if CONFIG_SPUC_EXPRESSIONS_OVAL
    // The lock (recursive, also taken by the base class) protects chat_line_. The caller's text
    // is not modified; only the copy handed to the label loses its line breaks.
    DisplayLockGuard lock(this);
    const char* shown = lock ? ToSingleLine(content, chat_line_) : content;
    SpiLcdDisplay::SetChatMessage(role, shown);
    if (!eyes_ready_ || role == nullptr || !lock)
        return;
    expr::Role who = expr::Role::kSystem;
    if (std::strcmp(role, "user") == 0)
        who = expr::Role::kUser;
    else if (std::strcmp(role, "assistant") == 0)
        who = expr::Role::kAssistant;
    driver_.OnTranscript(who, shown != nullptr && shown[0] != '\0');
#else
    SpiLcdDisplay::SetChatMessage(role, content);
    if (!eyes_ready_ || role == nullptr)
        return;
    expr::Role who = expr::Role::kSystem;
    if (std::strcmp(role, "user") == 0)
        who = expr::Role::kUser;
    else if (std::strcmp(role, "assistant") == 0)
        who = expr::Role::kAssistant;
    DisplayLockGuard lock(this);
    if (lock)
        driver_.OnTranscript(who, content != nullptr && content[0] != '\0');
#endif
}

#if CONFIG_SPUC_EXPRESSIONS_OVAL
// The base class clears the subtitle only if the label shows exactly `content`; the label holds
// the normalised text, so the comparison uses the same normalisation.
void ExpressionDisplay::RemoveChatMessage(const char* role, const char* content) {
    DisplayLockGuard lock(this);
    SpiLcdDisplay::RemoveChatMessage(role, lock ? ToSingleLine(content, chat_line_) : content);
}
#endif

void ExpressionDisplay::ShowNotification(const char* notification, int duration_ms) {
    SpiLcdDisplay::ShowNotification(notification, duration_ms);
    if (!eyes_ready_ || notification == nullptr || notification[0] == '\0' || duration_ms <= 0)
        return;
    DisplayLockGuard lock(this);
    if (lock)
        driver_.OnNotification(static_cast<uint32_t>(duration_ms));
}

void ExpressionDisplay::SetTheme(Theme* theme) {
    SpiLcdDisplay::SetTheme(theme);
    if (!eyes_ready_)
        return;
    DisplayLockGuard lock(this);
    if (!lock)
        return;
    driver_.SetColors(ColorsFromTheme(theme));
#if CONFIG_SPUC_EXPRESSIONS_OVAL
    ApplyDarkChrome();  // the base class has just put the theme colours back
#endif
}

#if CONFIG_SPUC_EXPRESSIONS_OVAL
namespace {
// Near-white text on pure black: WCAG contrast 19.3:1. A slightly warm grey instead of pure
// white glares less at full brightness and still reads at 10 %.
constexpr uint32_t kChromeText = 0xF5F5F5;
}  // namespace

void ExpressionDisplay::ApplyDarkChrome() {
    const lv_color_t black = lv_color_black();
    const lv_color_t text = lv_color_hex(kChromeText);
    // Behind everything (also behind the face's own black scene).
    lv_obj_t* screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, black, 0);
    lv_obj_set_style_text_color(screen, text, 0);
    if (container_ != nullptr) {
        lv_obj_set_style_bg_image_src(container_, nullptr, 0);
        lv_obj_set_style_bg_color(container_, black, 0);
    }
    // Opaque black bars: the theme gives them 50 % of its background, which over black is grey.
    for (lv_obj_t* bar : {top_bar_, bottom_bar_}) {
        if (bar == nullptr)
            continue;
        lv_obj_set_style_bg_color(bar, black, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(bar, text, 0);
    }
    for (lv_obj_t* label : {network_label_, status_label_, notification_label_, mute_label_,
                            battery_label_, chat_message_label_, emoji_label_}) {
        if (label != nullptr)
            lv_obj_set_style_text_color(label, text, 0);
    }
    // The low battery popup keeps its own red background and white text.
}
#endif

bool ExpressionDisplay::Lock(int timeout_ms) {
    const bool ok = SpiLcdDisplay::Lock(timeout_ms);
#if CONFIG_SPUC_EXPRESSIONS_DIAG
    if (ok && eyes_ready_ && lock_depth_++ == 0) {
        lock_measured_ = xTaskGetCurrentTaskHandle() != lvgl_task_;
        if (lock_measured_)
            lock_t0_ = driver_.NowUs();
    }
#endif
    return ok;
}

void ExpressionDisplay::Unlock() {
#if CONFIG_SPUC_EXPRESSIONS_DIAG
    if (eyes_ready_ && lock_depth_ > 0 && --lock_depth_ == 0 && lock_measured_) {
        driver_.mutable_metrics().lock_hold_us.Add(
            static_cast<uint32_t>(driver_.NowUs() - lock_t0_));
        lock_measured_ = false;
    }
#endif
    SpiLcdDisplay::Unlock();
}

}  // namespace spuc

#endif  // CONFIG_SPUC_EXPRESSIONS
