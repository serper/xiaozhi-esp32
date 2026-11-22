#pragma once

// Long press of BOOT (GPIO0) opens the existing Wi-Fi provisioning portal.
// Compiled only with CONFIG_SPUC_BOOT_WIFI_CONFIG. Nothing here erases or rewrites Wi-Fi
// credentials, activation data, OTA data or any other NVS content.
//
// Two entry paths:
//  - CONFIG_SPUC_BOOT_WIFI_CONFIG_SYNC_CLOSE=y (2J.1): confirmation-driven sequence
//    (close session -> release protocol -> start portal), see PortalEntry.
//  - otherwise (2J): WifiBoard::EnterWifiConfigMode(), which waits a fixed second.

#include <atomic>
#include <functional>
#include <utility>

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <wifi_manager.h>

#include "application.h"
#include "boot_wifi_config_model.h"
#include "wifi_board.h"

namespace spuc::boot_wifi {

#if CONFIG_SPUC_BOOT_WIFI_CONFIG_SYNC_CLOSE
// Starts the portal (state change, station stop, hotspot) and reports the result on the
// main task. Provided by the board, which owns the protected WifiBoard members.
using PortalStarter = std::function<void(std::function<void(bool)>)>;
#endif

class BootButton {
public:
#if CONFIG_SPUC_BOOT_WIFI_CONFIG_SYNC_CLOSE
    BootButton(WifiBoard& board, gpio_num_t gpio, PortalStarter starter)
        : board_(board), gpio_(gpio), detector_(MakeTiming()), starter_(std::move(starter)) {
        Init();
    }
#else
    BootButton(WifiBoard& board, gpio_num_t gpio)
        : board_(board), gpio_(gpio), detector_(MakeTiming()) {
        Init();
    }
#endif

    BootButton(const BootButton&) = delete;
    BootButton& operator=(const BootButton&) = delete;

private:
    static constexpr const char* kTag = "SpucBootBtn";
    static constexpr int64_t kPollPeriodUs = 20'000;

    static Timing MakeTiming() {
        Timing timing;
        timing.hold_us = static_cast<int64_t>(CONFIG_SPUC_BOOT_WIFI_CONFIG_HOLD_MS) * 1000;
        return timing;
    }

    void Init() {
        gpio_config_t io = {};
        io.pin_bit_mask = 1ULL << gpio_;
        io.mode = GPIO_MODE_INPUT;
        io.pull_up_en = GPIO_PULLUP_ENABLE;  // BOOT pulls the line low
        io.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io.intr_type = GPIO_INTR_DISABLE;
        ESP_ERROR_CHECK(gpio_config(&io));

        // The poll callback only samples a GPIO, debounces and schedules: it never enters
        // the portal procedure and never blocks. It runs on the existing esp_timer task.
        esp_timer_create_args_t poll_args = {};
        poll_args.callback = &BootButton::Poll;
        poll_args.arg = this;
        poll_args.dispatch_method = ESP_TIMER_TASK;
        poll_args.name = "spuc_boot_btn";
        poll_args.skip_unhandled_events = true;
        ESP_ERROR_CHECK(esp_timer_create(&poll_args, &poll_timer_));

        esp_timer_create_args_t timeout_args = {};
        timeout_args.callback = &BootButton::ConfigTimeout;
        timeout_args.arg = this;
        timeout_args.dispatch_method = ESP_TIMER_TASK;
        timeout_args.name = "spuc_boot_cfg_to";
        ESP_ERROR_CHECK(esp_timer_create(&timeout_args, &timeout_timer_));

        ESP_ERROR_CHECK(esp_timer_start_periodic(poll_timer_, kPollPeriodUs));
        ESP_LOGI(kTag, "BOOT (GPIO%d) hold %d ms opens Wi-Fi configuration; portal timeout %d s%s",
                 static_cast<int>(gpio_), CONFIG_SPUC_BOOT_WIFI_CONFIG_HOLD_MS,
                 CONFIG_SPUC_BOOT_WIFI_CONFIG_TIMEOUT_S,
#if CONFIG_SPUC_BOOT_WIFI_CONFIG_SYNC_CLOSE
                 "; confirmation-driven entry");
#else
                 "");
#endif
    }

    static void Poll(void* arg) {
        auto* self = static_cast<BootButton*>(arg);
        const bool pressed = gpio_get_level(self->gpio_) == 0;
        switch (self->detector_.Sample(pressed, esp_timer_get_time())) {
            case Event::Triggered:
                // One request at a time; cleared when the main task has handled it.
                if (!self->request_pending_.exchange(true)) {
                    Application::GetInstance().Schedule([self]() { self->HandleTrigger(); });
                }
                break;
            case Event::Suppressed:
                ESP_LOGW(kTag, "BOOT hold ignored: previous request was less than 10 s ago");
                break;
            default:
                break;
        }
    }

    // Runs on the main application task.
    void HandleTrigger() {
#if CONFIG_SPUC_BOOT_WIFI_CONFIG_SYNC_CLOSE
        entry_.Request();
#else
        auto& app = Application::GetInstance();
        const DeviceState state = app.GetDeviceState();
        const Action action = Decide(state, board_.IsInWifiConfigMode());
        if (action == Action::Enter) {
            ESP_LOGW(kTag,
                     "BOOT held %d ms (device state %d): entering Wi-Fi configuration. "
                     "Saved Wi-Fi credentials, activation and OTA data are kept.",
                     CONFIG_SPUC_BOOT_WIFI_CONFIG_HOLD_MS, static_cast<int>(state));
            // Existing procedure: closes the audio session, waits one second, stops the
            // station and opens the hotspot portal.
            board_.EnterWifiConfigMode();
            ArmConfigTimeout();
        } else {
            ESP_LOGW(kTag, "BOOT hold ignored (%s): device state %d", ActionName(action),
                     static_cast<int>(state));
        }
#endif
        request_pending_ = false;
    }

    void ArmConfigTimeout() {
#if CONFIG_SPUC_BOOT_WIFI_CONFIG_TIMEOUT_S > 0
        esp_timer_stop(timeout_timer_);
        constexpr uint64_t kTimeoutUs =
            static_cast<uint64_t>(CONFIG_SPUC_BOOT_WIFI_CONFIG_TIMEOUT_S) * 1000000;
        ESP_ERROR_CHECK(esp_timer_start_once(timeout_timer_, kTimeoutUs));
#endif
    }

    // Restoration path: close the unattended portal and reconnect with the credentials
    // that are still stored.
    static void ConfigTimeout(void* arg) {
        auto* self = static_cast<BootButton*>(arg);
        Application::GetInstance().Schedule([self]() {
            TimeoutEnv env{*self};
            ClosePortalOnTimeout(env, Application::GetInstance().GetDeviceState());
        });
    }

    void Log(Note note, DeviceState state) {
        const int s = static_cast<int>(state);
        switch (note) {
            case Note::IgnoredBusy:
                ESP_LOGW(kTag, "BOOT hold ignored: portal entry already in progress");
                break;
            case Note::IgnoredState:
                ESP_LOGW(kTag, "BOOT hold ignored (%s): device state %d",
                         ActionName(Decide(state, board_.IsInWifiConfigMode())), s);
                break;
            case Note::CloseFailed:
                ESP_LOGE(kTag, "Audio session could not be closed (state %d): portal NOT opened; "
                               "protocol, credentials and NVS untouched",
                         s);
                break;
            case Note::ReleaseFailed:
                ESP_LOGW(kTag, "Protocol not released (state %d): portal NOT opened; "
                               "protocol intact",
                         s);
                break;
            case Note::PortalStartFailed:
                ESP_LOGE(kTag, "Portal could not start after releasing the protocol (state %d): "
                               "restarting; saved credentials are kept",
                         s);
                break;
            case Note::Started:
                ESP_LOGW(kTag, "Wi-Fi configuration portal opened (state %d); saved credentials, "
                               "activation and OTA data are kept",
                         s);
                break;
            case Note::TimeoutIgnored:
                ESP_LOGI(kTag, "Portal timeout: portal already closed");
                break;
            case Note::TimeoutClosing:
                ESP_LOGW(kTag, "Wi-Fi configuration timed out: closing the portal and reconnecting "
                               "with the saved credentials");
                break;
        }
    }

    struct TimeoutEnv {
        BootButton& button;
        bool config_mode_active() { return button.board_.IsInWifiConfigMode(); }
        void stop_portal() { WifiManager::GetInstance().StopConfigAp(); }
        void note(Note note, DeviceState state) { button.Log(note, state); }
    };

#if CONFIG_SPUC_BOOT_WIFI_CONFIG_SYNC_CLOSE
    struct Env {
        BootButton& button;
        DeviceState state() { return Application::GetInstance().GetDeviceState(); }
        bool config_mode_active() { return button.board_.IsInWifiConfigMode(); }
        void close_session(std::function<void(bool)> done) {
            ESP_LOGW(kTag, "BOOT held %d ms (device state %d): closing the audio session, then "
                           "opening the Wi-Fi configuration portal. Saved credentials, activation "
                           "and OTA data are kept.",
                     CONFIG_SPUC_BOOT_WIFI_CONFIG_HOLD_MS, static_cast<int>(state()));
            Application::GetInstance().CloseAudioSessionThen(std::move(done));
        }
        void release_protocol(std::function<void(bool)> done) {
            Application::GetInstance().ReleaseProtocolThen(std::move(done));
        }
        void start_portal(std::function<void(bool)> done) { button.starter_(std::move(done)); }
        void arm_timeout() { button.ArmConfigTimeout(); }
        void recover() { Application::GetInstance().Reboot(); }
        void note(Note note, DeviceState state) { button.Log(note, state); }
    };
#endif

    WifiBoard& board_;
    gpio_num_t gpio_;
    LongPress detector_;
    std::atomic<bool> request_pending_{false};
    esp_timer_handle_t poll_timer_ = nullptr;
    esp_timer_handle_t timeout_timer_ = nullptr;
#if CONFIG_SPUC_BOOT_WIFI_CONFIG_SYNC_CLOSE
    PortalStarter starter_;
    Env env_{*this};
    PortalEntry<Env> entry_{env_};
#endif
};

}  // namespace spuc::boot_wifi
