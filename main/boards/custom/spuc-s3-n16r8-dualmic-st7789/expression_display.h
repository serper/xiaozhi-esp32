#pragma once
// CONFIG_SPUC_EXPRESSIONS: the SpiLcdDisplay of the SPuC board with an animated face.
//
// It does not change how text, status or the other labels are drawn: every override calls the
// base class first. What it adds is the face: the emotion, the transcripts and the notifications
// that reach the display feed an expr::ExpressionModel, and an lv_timer inside the LVGL task
// draws the result with nine persistent LVGL objects (expr::EyesRenderer).
//
// Thread and lock contract (unchanged from 2K.3 - 2K.5): ScreenUpdates still draws through the
// virtual methods of the display from the LVGL task, or from the main task holding the display
// lock. The overrides take the (recursive) display lock themselves, so a call from any other
// task is safe. Nobody that writes to the screen model waits for LVGL, and nothing here touches
// audio, the protocol or the network.
#include "display/expression/expression_driver.h"
#if CONFIG_SPUC_EXPRESSIONS_OVAL
#include "display/expression/oval_renderer.h"
#else
#include "display/expression/eyes_renderer.h"
#endif
#include "display/lcd_display.h"

#include <string>

namespace spuc {

class ExpressionDisplay : public SpiLcdDisplay {
public:
    ExpressionDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                      int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                      bool swap_xy);

    using SpiLcdDisplay::ShowNotification;
    void SetupUI() override;
    void SetStatus(const char* status) override;
    bool SetEmotion(const char* emotion) override;
    void SetChatMessage(const char* role, const char* content) override;
#if CONFIG_SPUC_EXPRESSIONS_OVAL
    // expressions-2: line breaks and tabs become spaces in the single-line subtitle (see
    // single_line_text.h); the removal compares against the same normalised text.
    void RemoveChatMessage(const char* role, const char* content) override;
#endif
    void ShowNotification(const char* notification, int duration_ms = 3000) override;
    void SetTheme(Theme* theme) override;

    // Optional, before SetupUI(): timings, seed and governor of the face (host tests, experiments).
    void SetDriverConfig(const expr::DriverConfig& config) { config_ = config; }
    bool eyes_ready() const { return eyes_ready_; }
    expr::ExpressionDriver& driver() { return driver_; }

protected:
    bool Lock(int timeout_ms = 0) override;
    void Unlock() override;
#if CONFIG_SPUC_EXPRESSIONS_OVAL
    // expressions-2: the status bar, the subtitle bar and their labels are drawn light on black,
    // whatever the theme, like the eye scene. Called with the display lock held, after the base
    // class has applied its own (theme) styles.
    void ApplyDarkChrome();
    // Normalised subtitle; only touched with the display lock held. Keeps its capacity.
    std::string chat_line_;
#endif

private:
#if CONFIG_SPUC_EXPRESSIONS_OVAL
    expr::OvalEyesRenderer renderer_;  // expressions-2: ellipses on a black scene
#else
    expr::EyesRenderer renderer_;  // expressions-1: nine objects, theme colours
#endif
    expr::ExpressionDriver driver_;
    expr::DriverConfig config_;
    bool eyes_ready_ = false;
    // Only used with CONFIG_SPUC_EXPRESSIONS_DIAG: how long callers outside the LVGL task hold
    // the display lock. Both are only touched while the lock is held.
    unsigned lock_depth_ = 0;
    uint64_t lock_t0_ = 0;
    bool lock_measured_ = false;
    void* lvgl_task_ = nullptr;
};

}  // namespace spuc
