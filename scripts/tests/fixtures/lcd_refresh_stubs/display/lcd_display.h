#pragma once
#include <lvgl.h>
#include <mutex>
#include <stdexcept>
#include <vector>
struct TestIo;
using esp_lcd_panel_io_handle_t = TestIo*;
using esp_lcd_panel_handle_t = void*;
constexpr int ESP_OK = 0, ESP_ERR_INVALID_STATE = 1, ESP_ERR_TIMEOUT = 2;
int esp_lcd_panel_io_tx_param(TestIo*, int, const void*, size_t);
#define ESP_ERROR_CHECK(x)                               \
    do {                                                 \
        if ((x) != ESP_OK)                               \
            throw std::runtime_error("startup failure"); \
    } while (0)
#define ESP_LOGI(...) ((void)0)
class SpiLcdDisplay {
public:
    SpiLcdDisplay(TestIo*, void*, int, int, int, int, bool, bool, bool);
    virtual ~SpiLcdDisplay();
    lv_display_t* Handle() { return display_; }
    std::vector<uint8_t>& Buffer() { return pixels_; }
    bool Lock(int);
    void Unlock();

protected:
    lv_display_t* display_ = nullptr;
    TestIo* panel_io_;
    std::vector<uint8_t> pixels_;
};
class DisplayLockGuard {
public:
    explicit DisplayLockGuard(SpiLcdDisplay* p) : p_(p), locked_(p->Lock(30000)) {}
    ~DisplayLockGuard() {
        if (locked_)
            p_->Unlock();
    }
    explicit operator bool() const { return locked_; }

private:
    SpiLcdDisplay* p_;
    bool locked_;
};
