#include "config.h"
#include "display/lcd_display.h"
#include "dual_mic_i2s_audio_codec.h"
#include "lcd_diagnostic.h"
#include "row_diagnostic.h"
#include "wifi_board.h"
#if CONFIG_SPUC_LCD_SUPPRESS_REFRESH
#include "lcd_refresh_suppression.h"
#endif
#if CONFIG_SPUC_EXPRESSIONS
#include "expression_display.h"
#endif
#if CONFIG_SPUC_BOOT_WIFI_CONFIG
#include "boot_wifi_config_button.h"
#endif

#include <driver/spi_common.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <esp_psram.h>

namespace {
// Orientation implied by the panel flags that SpiLcdDisplay hands to esp_lvgl_port, which applies
// them with esp_lcd_panel_swap_xy()/esp_lcd_panel_mirror(). No manual SPI command is sent here.
constexpr const char* DisplayRotationName() {
    if (DISPLAY_SWAP_XY)
        return "custom";
    if (!DISPLAY_MIRROR_X && !DISPLAY_MIRROR_Y)
        return "0";
    if (DISPLAY_MIRROR_X && DISPLAY_MIRROR_Y)
        return "180";
    return "mirrored";
}
}  // namespace

class SpucS3Board : public WifiBoard {
public:
    SpucS3Board() {
        ESP_LOGI("SpucS3", "PSRAM detected: %u bytes (expected 8 MiB)",
                 static_cast<unsigned>(esp_psram_get_size()));
        spi_bus_config_t bus = {};
        bus.mosi_io_num = DISPLAY_MOSI;
        bus.miso_io_num = GPIO_NUM_NC;
        bus.sclk_io_num = DISPLAY_CLK;
        bus.quadwp_io_num = GPIO_NUM_NC;
        bus.quadhd_io_num = GPIO_NUM_NC;
        bus.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

        esp_lcd_panel_io_spi_config_t io = {};
        io.cs_gpio_num = GPIO_NUM_NC;
        io.dc_gpio_num = DISPLAY_DC;
        io.spi_mode = DISPLAY_SPI_MODE;
        io.pclk_hz = DISPLAY_SPI_HZ;
        io.trans_queue_depth = 2;
        io.lcd_cmd_bits = 8;
        io.lcd_param_bits = 8;
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io, &panel_io));
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        ESP_LOGI("SpucLCD",
                 "SPI2 mode=%d hz=%d CS=NC MOSI=8 CLK=9 DC=12 RST=13 BLK=10; "
                 "RGB565 RGB invert=%d offset=%d,%d mirror_x=%d mirror_y=%d swap_xy=%d rotation=%s",
                 DISPLAY_SPI_MODE, DISPLAY_SPI_HZ, DISPLAY_INVERT_COLOR, DISPLAY_OFFSET_X,
                 DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY,
                 DisplayRotationName());
        esp_lcd_panel_handle_t panel = nullptr;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, DISPLAY_INVERT_COLOR));
#if CONFIG_SPUC_LCD_DIAGNOSTIC
        GetBacklight()->RestoreBrightness();
#if CONFIG_SPUC_ROW_DIAGNOSTIC
        spuc::ShowRowDiagnostic(panel_io, panel);
#else
        spuc::ShowLcdDiagnostic(panel_io, panel);
        // Diagnostic-only boot interval, before AudioService or the event loop
        // starts. The normal variant adds no delay and no diagnostic transfers.
        ESP_LOGI("SpucLCD", "Hold direct pattern for 3s, then start the existing LVGL UI");
        vTaskDelay(pdMS_TO_TICKS(3000));
#endif
#endif
#if CONFIG_SPUC_LCD_SUPPRESS_REFRESH
        display_ = new spuc::RefreshSuppressedLcdDisplay(
            panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y,
            DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
#elif CONFIG_SPUC_EXPRESSIONS
        display_ = new spuc::ExpressionDisplay(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                               DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X,
                                               DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
#else
        display_ = new SpiLcdDisplay(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                     DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X,
                                     DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
#endif
        GetBacklight()->RestoreBrightness();
    }

    AudioCodec* GetAudioCodec() override {
        static DualMicI2sAudioCodec codec;
        return &codec;
    }
    Display* GetDisplay() override { return display_; }
    Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BLK, false);
        return &backlight;
    }

private:
    SpiLcdDisplay* display_ = nullptr;
#if CONFIG_SPUC_BOOT_WIFI_CONFIG_SYNC_CLOSE
    // Runs after the audio session and the protocol were verifiably closed. The state change
    // comes first: if the state machine refuses it, the station and the saved networks are
    // left alone. The result is reported on the main task. No fixed delay anywhere.
    void BeginPortal(std::function<void(bool)> done) {
        struct Request {
            SpucS3Board* board;
            std::function<void(bool)> done;
        };
        auto* request = new Request{this, std::move(done)};
        auto task = [](void* arg) {
            auto* r = static_cast<Request*>(arg);
            auto& app = Application::GetInstance();
            const bool ok = app.SetDeviceState(kDeviceStateWifiConfiguring);
            if (ok) {
                esp_timer_stop(r->board->connect_timer_);
                WifiManager::GetInstance().StopStation();
                r->board->StartWifiConfigMode();
            }
            app.Schedule([r, ok]() {
                r->done(ok);
                delete r;
            });
            vTaskDelete(nullptr);
        };
        if (xTaskCreate(task, "spuc_portal", 4096, request, 2, nullptr) != pdPASS) {
            Application::GetInstance().Schedule([request]() {
                request->done(false);
                delete request;
            });
        }
    }
#endif

#if CONFIG_SPUC_BOOT_WIFI_CONFIG
    spuc::boot_wifi::BootButton boot_wifi_button_{
        *this, BOOT_BUTTON_GPIO
#if CONFIG_SPUC_BOOT_WIFI_CONFIG_SYNC_CLOSE
        ,
        [this](std::function<void(bool)> done) { BeginPortal(std::move(done)); }
#endif
    };
#endif
};

DECLARE_BOARD(SpucS3Board);
