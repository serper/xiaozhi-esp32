#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "audio/latency_trace.h"
#include "audio/scheduling_trace.h"
#include "audio/stream_trace.h"
#include "audio_codec.h"
#include "board.h"
#include "cjson_utils.h"
#include "display.h"
#include "mcp_server.h"
#include "mqtt_protocol.h"
#include "session_close.h"
#include "settings.h"
#include "system_info.h"
#include "text_glyph_payload.h"
#include "websocket_protocol.h"
#if CONFIG_SPUC_DIAG_2K2
#include "audio/diag_2k2.h"
#endif
#if CONFIG_SPUC_BARGEIN_DIAG
#include "audio/bargein_diag.h"
#endif
#if CONFIG_SPUC_SHADOW_GATE
#include "audio/shadow_gate.h"
#endif
#if CONFIG_SPUC_DIAG_2K6
#include "audio/diag_2k6.h"
#endif
#if CONFIG_SPUC_TURN_DIAG
#include "audio/turn_diag.h"
#endif

#include <driver/gpio.h>
#include <esp_log.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <algorithm>
#include <cstring>
#include <limits>

#define TAG "Application"
#if CONFIG_SPUC_TURN_DIAG

namespace {
// Control-message task (OnIncomingJson): classify one server message for the turn diagnostic.
// Only the type, the tts state and text LENGTHS are recorded, never the text.
void TurnDiagJson(const char* type, const cJSON* root, DeviceState state) {
    const int64_t now = esp_timer_get_time();
    const uint8_t st = uint8_t(state);
    auto text_len = [root]() -> uint16_t {
        auto text = cJSON_GetObjectItem(root, "text");
        return cJSON_IsString(text) ? uint16_t(std::min<size_t>(strlen(text->valuestring), 0xFFFF))
                                    : 0;
    };
    if (strcmp(type, "tts") == 0) {
        auto s = cJSON_GetObjectItem(root, "state");
        const char* v = cJSON_IsString(s) ? s->valuestring : "";
        if (strcmp(v, "start") == 0)
            turndiag::OnCtrl(now, turndiag::kTtsStart, 0, st);
        else if (strcmp(v, "stop") == 0)
            turndiag::OnCtrl(now, turndiag::kTtsStop, 0, st);
        else if (strcmp(v, "sentence_start") == 0)
            turndiag::OnCtrl(now, turndiag::kSentence, text_len(), st);
        else
            turndiag::OnCtrl(now, turndiag::kTtsOther, 0, st);
    } else if (strcmp(type, "stt") == 0) {
        turndiag::OnCtrl(now, turndiag::kStt, text_len(), st);
    } else if (strcmp(type, "llm") == 0) {
        turndiag::OnCtrl(now, turndiag::kLlm, 0, st);
    } else if (strcmp(type, "mcp") == 0) {
        turndiag::OnCtrl(now, turndiag::kMcp, 0, st);
    } else {
        const uint16_t code = strcmp(type, "notify") == 0   ? 1
                              : strcmp(type, "system") == 0 ? 2
                              : strcmp(type, "alert") == 0  ? 3
                              : strcmp(type, "custom") == 0 ? 4
                                                            : 0;
        turndiag::OnCtrl(now, turndiag::kJsonOther, code, st);
    }
}
}  // namespace
#endif

#if CONFIG_SPUC_MAIN_LVGL_UI_CONTENT
// 2K.5: session screen writes go to the screen model (never the LVGL lock), followed by a
// non-blocking draw attempt; the model keeps the order, so the 2K.4 guard is not needed.
// SPUC_UI_SESSION captures, in the protocol callback, the session the content belongs to.
#define SPUC_VISUAL_ORDER() ((void)0)
#define SPUC_UI(display) ((void)(display), &Application::GetInstance().screen_)
#define SPUC_UI_FLUSH() Application::GetInstance().FlushScreen()
#define SPUC_UI_SESSION , spuc_session = Application::GetInstance().visual_session_.load()
#define SPUC_UI_SESSION_CHECK()                                         \
    if (!Application::GetInstance().VisualSessionCurrent(spuc_session)) \
    return
#elif CONFIG_SPUC_MAIN_LVGL_UI_APPLY
#include <optional>
// 2K.4: keeps the original order of screen writes. If state visuals are still pending when the
// main task writes newer content (subtitles, emotions, alerts), they are drawn first, under the
// same lock as that write, so a late "neutral" or ClearChatMessages() can never overwrite it.
// Waits for the lock exactly as the following write would; with nothing pending it does
// nothing at all.
class Application::VisualOrderGuard {
public:
    explicit VisualOrderGuard(Application& app) {
        if (app.VisualsPending()) {
            lock_.emplace(Board::GetInstance().GetDisplay());
            app.ApplyPendingVisuals();
        }
    }

private:
    std::optional<DisplayLockGuard> lock_;
};
#define SPUC_VISUAL_ORDER() \
    Application::VisualOrderGuard spuc_visual_order(Application::GetInstance())
#else
#define SPUC_VISUAL_ORDER() ((void)0)
#endif
#if !CONFIG_SPUC_MAIN_LVGL_UI_CONTENT
#define SPUC_UI(display) (display)
#define SPUC_UI_FLUSH() ((void)0)
#define SPUC_UI_SESSION
#define SPUC_UI_SESSION_CHECK() ((void)0)
#endif

Application::Application() : notify_player_(audio_service_) {
    event_group_ = xEventGroupCreate();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {.callback =
                                                    [](void* arg) {
                                                        Application* app = (Application*)arg;
                                                        xEventGroupSetBits(app->event_group_,
                                                                           MAIN_EVENT_CLOCK_TICK);
                                                    },
                                                .arg = this,
                                                .dispatch_method = ESP_TIMER_TASK,
                                                .name = "clock_timer",
                                                .skip_unhandled_events = true};
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);
}

Application::~Application() {
    notify_player_.Stop();
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    if (startup_wake_word_hint_timer_ != nullptr) {
        esp_timer_stop(startup_wake_word_hint_timer_);
        esp_timer_delete(startup_wake_word_hint_timer_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) {
    bool ok = state_machine_.TransitionTo(state);
#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
    if (ok)
        audio_trace::State(static_cast<unsigned>(state));
#endif

#if CONFIG_SPUC_TX_TRACE
    if (ok)
        stream_trace::StateChanged(static_cast<unsigned>(state));
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    if (ok)
        scheduling_trace::SetState(static_cast<unsigned>(state));
#endif
    return ok;
}

void Application::Initialize() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // Setup the display
    auto display = board.GetDisplay();
    display->SetupUI();
#if CONFIG_SPUC_MAIN_LVGL_UI_APPLY
    display->SetUiTaskHook([this]() { ApplyPendingVisuals(); });
#endif
    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();
    ESP_LOGI(TAG, "After board/audio init");
    SystemInfo::PrintHeapStats();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    callbacks.on_playback_drained = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_PLAYBACK_DRAINED);
    };
    callbacks.on_playback_progress = [this](uint32_t playback_id, uint32_t media_position_ms) {
        notify_player_.OnPlaybackProgress(playback_id, media_position_ms);
    };
    audio_service_.SetCallbacks(callbacks);

    // Load local fonts, images and speech models before starting the network. A pending
    // update must finish first: these resources can reference the partition being rewritten.
    {
        Settings settings("assets", false);
        if (settings.GetString("download_url").empty()) {
            CheckAssetsVersion();
        }
    }

#if CONFIG_SPUC_TURN_DIAG
    // The local event ring of the turn diagnostic belongs to this task: Initialize() and Run()
    // execute in the same task (main.cc). Other tasks that change the state (activation, Wi-Fi
    // portal) are created later and are only recorded as "foreign".
    turndiag::SetLocalOwner(xTaskGetCurrentTaskHandle());
#endif
    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
#if CONFIG_SPUC_DIAG_2K6
        // Reset-origin context for the 2K.6b capture trigger (diagnostic only). Runs inside
        // TransitionTo(), before any reset request of the new state can be made.
        diag2k6::OnDeviceState(static_cast<int>(old_state), static_cast<int>(new_state));
#endif
#if CONFIG_SPUC_SHADOW_GATE
        shadowgate::SetSpeaking(new_state == kDeviceStateSpeaking);
#endif
#if CONFIG_SPUC_TURN_DIAG
        {
            // listening_mode_ belongs to the main task: read it only there (a transition made by
            // another task, e.g. activation, must not read it concurrently).
            const void* td_task = xTaskGetCurrentTaskHandle();
            turndiag::OnState(td_task, esp_timer_get_time(), uint8_t(old_state), uint8_t(new_state),
                              turndiag::LocalOwner(td_task) ? uint8_t(listening_mode_) : 0);
        }
#endif
#if CONFIG_SPUC_BARGEIN_DIAG
        {
            const int64_t now = esp_timer_get_time();
            bargein::RecordEvent(now, bargein::kState, uint16_t(new_state));
            if (new_state == kDeviceStateSpeaking) {
                auto* codec = Board::GetInstance().GetAudioCodec();
                bargein::RecordEvent(now, bargein::kVolume, uint16_t(codec->output_volume()), 1);
            }
        }
#endif
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();
    // Registration is complete here, so this is the only place the whole inventory exists.
    // It is logged because a server that accepts a bounded number of tools drops the rest
    // quietly: the only sign on this device was an alert at boot and a sad face, which is
    // easy to see and hard to connect to a tool list.
    mcp_server.LogToolInventory();

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        auto display = Board::GetInstance().GetDisplay();

        switch (event) {
            case NetworkEvent::Scanning:
                display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting: {
                if (data.empty()) {
                    // Cellular network - registering without carrier info yet
                    display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                } else {
                    // WiFi or cellular with carrier info
                    std::string msg = Lang::Strings::CONNECT_TO;
                    msg += data;
                    msg += "...";
                    display->ShowNotification(msg.c_str(), 30000);
                }
                break;
            }
            case NetworkEvent::Connected: {
                std::string msg = Lang::Strings::CONNECTED_TO;
                msg += data;
                display->ShowNotification(msg.c_str(), 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
                // WiFi config mode enter is handled by WifiBoard internally
                break;
            case NetworkEvent::WifiConfigModeExit:
                // WiFi config mode exit is handled by WifiBoard internally
                break;
            // Cellular modem specific events
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_PIN);
                break;
            case NetworkEvent::ModemErrorRegDenied:
                Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_REG);
                break;
            case NetworkEvent::ModemErrorInitFailed:
                Alert(Lang::Strings::ERROR, Lang::Strings::MODEM_INIT_ERROR, "warning",
                      Lang::Sounds::OGG_EXCLAMATION);
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                break;
        }
    });

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

void Application::Run() {
    // Set the priority of the main task to 10
    vTaskPrioritySet(nullptr, 10);

    const EventBits_t ALL_EVENTS =
        MAIN_EVENT_SCHEDULE | MAIN_EVENT_SEND_AUDIO | MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE | MAIN_EVENT_CLOCK_TICK | MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED | MAIN_EVENT_NETWORK_DISCONNECTED | MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING | MAIN_EVENT_STOP_LISTENING | MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED | MAIN_EVENT_PLAYBACK_DRAINED | MAIN_EVENT_STARTUP_HINT_TIMEOUT |
        MAIN_EVENT_PROTOCOL_PENDING;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
#if CONFIG_SPUC_TURN_DIAG
            turndiag::OnLocal(xTaskGetCurrentTaskHandle(), esp_timer_get_time(),
                              turndiag::kNetError);
#endif
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
            }
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
#if CONFIG_SPUC_DIAG_2K2
            diag2k2::Op diag_state(diag2k2::g.state_event, false, uint32_t(GetDeviceState()));
#endif
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_PLAYBACK_DRAINED) {
            if (audio_service_.IsPlaybackIdle()) {
                notify_player_.OnPlaybackDrained();
            }
            // Deferred listening start (auto mode): the playback queue has
            // drained, so it is now safe to enable voice processing.
            if (pending_listening_start_ && GetDeviceState() == kDeviceStateListening &&
                audio_service_.IsPlaybackIdle()) {
                pending_listening_start_ = false;
                StartListeningAudio();
            }
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if ((bits & MAIN_EVENT_PROTOCOL_PENDING) && protocol_) {
            protocol_->ProcessPending();
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
#if CONFIG_SPUC_TURN_DIAG
                const size_t td_bytes = packet->payload.size();
                const bool td_proto = protocol_ != nullptr;
#endif
                if (protocol_ && !protocol_->SendAudio(std::move(packet))) {
#if CONFIG_SPUC_TURN_DIAG
                    if (auto* td = turndiag::Get())
                        td->OnSend(esp_timer_get_time(), td_bytes, false);
#endif
                    // Drop the remaining packets. Leaving them in the queue would
                    // stall the Opus codec task (it waits for queue space), which in
                    // turn deadlocks the whole audio input pipeline, as no new
                    // MAIN_EVENT_SEND_AUDIO event would ever be triggered again.
                    while (audio_service_.PopPacketFromSendQueue())
                        ;
                    break;
                }
#if CONFIG_SPUC_TURN_DIAG
                if (auto* td = turndiag::Get())
                    td->OnSend(esp_timer_get_time(), td_bytes, td_proto);
#endif
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
#if CONFIG_SPUC_DIAG_2K2
            diag2k2::Op diag_batch(diag2k2::g.schedule_batch, false, uint32_t(tasks.size()));
#endif
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
#if CONFIG_SPUC_DIAG_2K2
            diag2k2::Op diag_tick(diag2k2::g.clock_tick, false);
#endif
#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING
            HandleClockTick();
#else
            clock_ticks_++;
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();

            // Print debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
                // SystemInfo::PrintTaskList();
                // SystemInfo::PrintTaskCpuUsage(pdMS_TO_TICKS(1000));
            }
#endif
        }
        if (bits & MAIN_EVENT_STARTUP_HINT_TIMEOUT) {
            HideStartupWakeWordHint();
        }
        ShowStartupWakeWordHint();
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    auto state = GetDeviceState();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        // Network is ready, start activation
        SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }

        xTaskCreate(
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                app->ActivationTask();
                app->activation_task_handle_ = nullptr;
                vTaskDelete(NULL);
            },
            "activation", 4096 * 2, this, 2, &activation_task_handle_);
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleNetworkDisconnectedEvent() {
    // Close current conversation when network disconnected
    auto state = GetDeviceState();
    if (state == kDeviceStateNotifying) {
        StopNotification();
    }
    switch (session_close::OnNetworkDisconnected(state, protocol_ != nullptr)) {
        case session_close::DisconnectAction::CloseChannel:
#if CONFIG_SPUC_TURN_DIAG
            turndiag::OnLocal(xTaskGetCurrentTaskHandle(), esp_timer_get_time(),
                              turndiag::kNetDown);
#endif
            ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
            protocol_->CloseAudioChannel();
            break;
        case session_close::DisconnectAction::RecoverIdle:
            // The protocol was released while a session state was still shown. Report it and
            // repair the state; never dereference the missing protocol.
            ESP_LOGW(TAG, "Network disconnected in state %d without a protocol: back to idle",
                     static_cast<int>(state));
            SetDeviceState(kDeviceStateIdle);
            break;
        default:
            break;
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota_->HasServerTime();

    // Protocol start may have already raised MAIN_EVENT_ERROR. Do not replace
    // that alert with the "ready" UI/sound — the main loop can process both
    // events back-to-back because the activation task is lower priority.
    const bool has_error = !last_error_message_.empty();
    if (!startup_completed_) {
        startup_completed_ = true;
        pending_startup_wake_word_hint_ = !has_error;
    }
    if (!has_error) {
        auto display = Board::GetInstance().GetDisplay();
        std::string message = std::string(Lang::Strings::VERSION) + ota_->GetCurrentVersion();
        SPUC_VISUAL_ORDER();
        SPUC_UI(display)->ShowNotification(message.c_str());
        SPUC_UI(display)->SetChatMessage("system", "");
        SPUC_UI_FLUSH();
    }

    // Release OTA object after activation is complete
    ota_.reset();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    if (!has_error) {
        Schedule([this]() {
            // Play the success sound to indicate the device is ready
            audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
        });
    }
}

void Application::ActivationTask() {
    // Create OTA object for activation process
    ota_ = std::make_unique<Ota>();

    // Check for new assets version
    CheckAssetsVersion();

    // Check for new firmware version
    CheckNewVersion();

    // Initialize the protocol
    InitializeProtocol();

    // Signal completion to main loop
    xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }

    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_download", Lang::Sounds::OGG_UPGRADE);

        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success =
            assets.Download(download_url, [this, display](int progress, size_t speed) -> void {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                Schedule([display, message = std::string(buffer)]() {
                    display->SetChatMessage("system", message.c_str());
                });
            });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    // "robot_2" is declared only by a board shipping its own pack: esp-vocat maps it to
    // neutral.eaf, and the rgb-matrix display special-cases the string. None of the shared
    // esp_emote_assets packs (320_240, 360_360, 1024_600) declares it, so on every board that
    // uses one this call fails, logs two errors and leaves whatever face was already up.
    // Fall back to an emotion all three packs do declare.
    if (!display->SetEmotion("robot_2")) {
        display->SetEmotion("neutral");
    }
}

void Application::CheckNewVersion() {
    const int MAX_RETRY = 10;
    int retry_count = 0;
    int retry_delay = 10;  // Initial retry delay in seconds

    auto& board = Board::GetInstance();
    while (true) {
        auto display = board.GetDisplay();
        display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

        auto check = ota_->CheckVersion();
        if (!check) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            const auto& err = check.error();
            char error_message[160];
            int error_message_length =
                snprintf(error_message, sizeof(error_message), "%s", err.ToString().c_str());
            if (error_message_length < 0 ||
                error_message_length >= static_cast<int>(sizeof(error_message))) {
                snprintf(error_message, sizeof(error_message), "%s", err.Message());
            }

            char buffer[320];
            int alert_message_length =
                snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED,
                         retry_delay, error_message);
            if (alert_message_length < 0 ||
                alert_message_length >= static_cast<int>(sizeof(buffer))) {
                snprintf(buffer, sizeof(buffer), "%s", err.Message());
            }
            Alert(Lang::Strings::ERROR, buffer, "cloud_off", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay,
                     retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (GetDeviceState() == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2;  // Double the retry delay
            continue;
        }
        retry_count = 0;
        retry_delay = 10;  // Reset retry delay

        if (ota_->HasNewVersion()) {
            if (UpgradeFirmware(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return;  // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation
        }

        // No new version, mark the current version as valid
        ota_->MarkCurrentVersionValid();
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            // Exit the loop if done checking new version
            break;
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        // Activation code is shown to the user and waiting for the user to input
        if (ota_->HasActivationCode()) {
            ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

    if (ota_->HasMqttConfig()) {
        protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota_->HasWebsocketConfig()) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }

    protocol_->OnConnected([this]() { DismissAlert(); });

    protocol_->OnNetworkError([this](const std::string& message) {
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });

    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
#if CONFIG_SPUC_TURN_DIAG
        turndiag::OnRx(xTaskGetCurrentTaskHandle(), esp_timer_get_time(), packet->payload.size());
#endif
        if (GetDeviceState() == kDeviceStateSpeaking) {
            audio_service_.PushPacketToDecodeQueue(std::move(packet));
        }
#if CONFIG_SPUC_DIAG_2K2
        else {
            diag2k2::g.decode_not_speaking.Hit(diag2k2::NowUs());
        }
#endif
    });

    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG,
                     "Server sample rate %d does not match device output sample rate %d, "
                     "resampling may cause distortion",
                     protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });

#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING
    // 2K.3: same steps; the idle state is set first and the screen work never blocks.
    protocol_->OnAudioChannelClosed([this, &board]() {
#if CONFIG_SPUC_DIAG_2K2
        const int64_t diag_close_start = diag2k2::NowUs();
#endif
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
#if CONFIG_SPUC_DIAG_2K2
        const int64_t diag_scheduled = diag2k2::NowUs();
        Schedule([this, diag_close_start, diag_scheduled]() {
            diag2k2::g.close_schedule.Record(diag2k2::Clamp(diag2k2::NowUs() - diag_scheduled),
                                             diag_scheduled);
            FinishAudioChannelClosed();
            diag2k2::g.close_total.Record(diag2k2::Clamp(diag2k2::NowUs() - diag_close_start),
                                          diag_close_start);
        });
#else
        Schedule([this]() { FinishAudioChannelClosed(); });
#endif
    });
#elif CONFIG_SPUC_DIAG_2K2
    // 2K.2-diag: identical steps, timed (callback -> lambda start -> chat cleared -> idle set).
    protocol_->OnAudioChannelClosed([this, &board]() {
        const int64_t diag_close_start = diag2k2::NowUs();
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        const int64_t diag_scheduled = diag2k2::NowUs();
        Schedule([this, diag_close_start, diag_scheduled]() {
            const int64_t diag_lambda = diag2k2::NowUs();
            diag2k2::g.close_schedule.Record(diag2k2::Clamp(diag_lambda - diag_scheduled),
                                             diag_scheduled);
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
            const int64_t diag_chat = diag2k2::NowUs();
            diag2k2::g.close_chat.Record(diag2k2::Clamp(diag_chat - diag_lambda), diag_lambda);
            SetDeviceState(kDeviceStateIdle);
            diag2k2::g.close_total.Record(diag2k2::Clamp(diag2k2::NowUs() - diag_close_start),
                                          diag_close_start);
        });
    });
#else
    protocol_->OnAudioChannelClosed([this, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        Schedule([this]() {
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
            SetDeviceState(kDeviceStateIdle);
        });
    });
#endif

    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGW(TAG, "Incoming JSON message has no type");
            return;
        }
#if CONFIG_SPUC_TURN_DIAG
        TurnDiagJson(type->valuestring, root, GetDeviceState());
#endif
        if (strcmp(type->valuestring, "notify") == 0) {
            auto audio_url = cJSON_GetObjectItem(root, "audio_url");
            if (!cJSON_IsString(audio_url) || audio_url->valuestring[0] == '\0') {
                ESP_LOGW(TAG, "Notify message requires audio_url");
                return;
            }

            std::vector<NotifySubtitle> subtitles;
            auto subtitles_json = cJSON_GetObjectItem(root, "subtitles");
            if (subtitles_json != nullptr && !cJSON_IsArray(subtitles_json)) {
                ESP_LOGW(TAG, "Notify subtitles must be an array");
                return;
            }
            if (cJSON_IsArray(subtitles_json)) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach (item, subtitles_json) {
                    auto start_ms = cJSON_GetObjectItem(item, "start_ms");
                    auto text = cJSON_GetObjectItem(item, "text");
                    if (!cJSON_IsNumber(start_ms) || start_ms->valuedouble < 0 ||
                        start_ms->valuedouble > std::numeric_limits<uint32_t>::max() ||
                        !cJSON_IsString(text)) {
                        ESP_LOGW(TAG, "Ignoring invalid notify subtitle");
                        continue;
                    }
                    subtitles.push_back({.start_ms = static_cast<uint32_t>(start_ms->valuedouble),
                                         .text = text->valuestring});
                }
            }

            Schedule([this, url = std::string(audio_url->valuestring),
                      subtitles = std::move(subtitles)]() mutable {
                StartNotification(std::move(url), std::move(subtitles));
            });
        } else if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (!cJSON_IsString(state)) {
                return;
            }
#if CONFIG_SPUC_BARGEIN_DIAG
            BargeinTtsEvent(state->valuestring, root);
#endif
            if (strcmp(state->valuestring, "start") == 0) {
                Schedule([this]() {
                    aborted_ = false;
                    SetDeviceState(kDeviceStateSpeaking);
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                Schedule([this]() {
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        if (listening_mode_ == kListeningModeManualStop) {
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            SetDeviceState(kDeviceStateListening);
                        }
                    }
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    std::vector<TextGlyph> glyphs;
                    uint8_t bpp = 0;
                    if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                        glyphs.clear();
                    }
                    ESP_LOGI(TAG, "<< %s", text->valuestring);
                    Schedule([display, message = std::string(text->valuestring),
                              glyphs = std::move(glyphs), bpp SPUC_UI_SESSION]() {
                        SPUC_UI_SESSION_CHECK();
                        SPUC_VISUAL_ORDER();
                        SPUC_UI(display)->AddTextGlyphs(glyphs, bpp);
                        SPUC_UI(display)->SetChatMessage("assistant", message.c_str());
                        SPUC_UI_FLUSH();
                    });
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
#if CONFIG_SPUC_BARGEIN_DIAG
            // Length only, never the text.
            bargein::RecordEvent(
                esp_timer_get_time(), bargein::kStt,
                uint16_t(cJSON_IsString(text) ? std::min<size_t>(strlen(text->valuestring), 0xFFFF)
                                              : 0),
                uint32_t(GetDeviceState()));
#endif
            if (cJSON_IsString(text)) {
                std::vector<TextGlyph> glyphs;
                uint8_t bpp = 0;
                if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                    glyphs.clear();
                }
                ESP_LOGI(TAG, ">> %s", text->valuestring);
                Schedule([display, message = std::string(text->valuestring),
                          glyphs = std::move(glyphs), bpp SPUC_UI_SESSION]() {
                    SPUC_UI_SESSION_CHECK();
                    SPUC_VISUAL_ORDER();
                    SPUC_UI(display)->AddTextGlyphs(glyphs, bpp);
                    SPUC_UI(display)->SetChatMessage("user", message.c_str());
                    SPUC_UI_FLUSH();
                });
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                Schedule(
                    [display, emotion_str = std::string(emotion->valuestring) SPUC_UI_SESSION]() {
                        SPUC_UI_SESSION_CHECK();
                        SPUC_VISUAL_ORDER();
                        SPUC_UI(display)->SetEmotion(emotion_str.c_str());
                        SPUC_UI_FLUSH();
                    });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() { Reboot(); });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring,
                      Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            CJsonStringUniquePtr root_json(cJSON_PrintUnformatted(root));
            ESP_LOGI(TAG, "Received custom message: %s", root_json ? root_json.get() : "");
            if (cJSON_IsObject(payload)) {
                CJsonStringUniquePtr payload_json(cJSON_PrintUnformatted(payload));
                if (payload_json) {
                    Schedule([this, display,
                              payload_str = std::string(payload_json.get()) SPUC_UI_SESSION]() {
                        SPUC_UI_SESSION_CHECK();
                        SPUC_VISUAL_ORDER();
                        SPUC_UI(display)->SetChatMessage("system", payload_str.c_str());
                        SPUC_UI_FLUSH();
                    });
                }
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });

    protocol_->Start();
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{
        {digit_sound{'0', Lang::Sounds::OGG_0}, digit_sound{'1', Lang::Sounds::OGG_1},
         digit_sound{'2', Lang::Sounds::OGG_2}, digit_sound{'3', Lang::Sounds::OGG_3},
         digit_sound{'4', Lang::Sounds::OGG_4}, digit_sound{'5', Lang::Sounds::OGG_5},
         digit_sound{'6', Lang::Sounds::OGG_6}, digit_sound{'7', Lang::Sounds::OGG_7},
         digit_sound{'8', Lang::Sounds::OGG_8}, digit_sound{'9', Lang::Sounds::OGG_9}}};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
                               [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion,
                        const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    SPUC_VISUAL_ORDER();
    SPUC_UI(display)->SetStatus(status);
    SPUC_UI(display)->SetEmotion(emotion);
    SPUC_UI(display)->SetChatMessage("system", message);
#if CONFIG_SPUC_MAIN_LVGL_UI_CONTENT
    screen_.Barrier();  // the alert stays on screen at least one frame
#endif
    SPUC_UI_FLUSH();
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    last_error_message_.clear();
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        SPUC_VISUAL_ORDER();
        SPUC_UI(display)->SetStatus(Lang::Strings::STANDBY);
        SPUC_UI(display)->SetEmotion("neutral");
        SPUC_UI(display)->SetChatMessage("system", "");
        SPUC_UI_FLUSH();
    }
}

void Application::ToggleChatState() { xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT); }

void Application::StartListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING); }

void Application::StopListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING); }

void Application::HandleToggleChatEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        ListeningMode mode = GetDefaultListeningMode();
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (state == kDeviceStateListening) {
        protocol_->CloseAudioChannel();
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }
    if (!protocol_) {
        ESP_LOGW(TAG, "Cannot open the audio channel: protocol was released");
        SetDeviceState(kDeviceStateIdle);
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error)
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this]() { ContinueOpenAudioChannel(kListeningModeManualStop); });
            return;
        }
        SetListeningMode(kListeningModeManualStop);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(kListeningModeManualStop);
    }
}

void Application::HandleStopListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        if (protocol_) {
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();
    auto wake_word = audio_service_.GetLastWakeWord();
    ESP_LOGI(TAG, "Wake word detected: %s (state: %d)", wake_word.c_str(), (int)state);

    if (state == kDeviceStateIdle) {
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateNotifying) {
        StopNotification();
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        // Clear send queue to avoid sending residues to server
        while (audio_service_.PopPacketFromSendQueue())
            ;

        if (state == kDeviceStateListening) {
            protocol_->SendStartListening(GetDefaultListeningMode());
            audio_service_.ResetDecoder();
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            // Re-enable wake word detection as it was stopped by the detection itself
            audio_service_.EnableWakeWordDetection(true);
        } else {
            // Play popup sound and start listening again
            play_popup_on_listening_ = true;
            SetListeningMode(GetDefaultListeningMode());
        }
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::BeginWakeWordInvoke(const std::string& wake_word) {
    // Must run in the main task with the device in idle state
    if (!protocol_) {
        ESP_LOGW(TAG, "Wake word ignored: protocol was released");
        return;
    }
    audio_service_.EncodeWakeWord();

    // Always pass through the connecting state, even if the audio channel is
    // already opened. ContinueWakeWordInvoke() rejects any other state, so
    // skipping this transition would silently drop the wake word invocation.
    if (!SetDeviceState(kDeviceStateConnecting)) {
        // Wake word detection was stopped by the detection itself; restore it
        // so the device does not become unresponsive to wake words.
        audio_service_.EnableWakeWordDetection(true);
        return;
    }

    if (!protocol_->IsAudioChannelOpened()) {
        // Schedule to let the state change be processed first (UI update),
        // then continue with OpenAudioChannel which may block for ~1 second
        Schedule([this, wake_word]() { ContinueWakeWordInvoke(wake_word); });
        return;
    }
    // Channel already opened, continue directly
    ContinueWakeWordInvoke(wake_word);
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }
    if (!protocol_) {
        ESP_LOGW(TAG, "Cannot open the audio channel: protocol was released");
        SetDeviceState(kDeviceStateIdle);
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error), and
            // wake word detection is re-enabled by the idle state handler.
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    // Encode and send the wake word data to the server
    while (auto packet = audio_service_.PopWakeWordPacket()) {
        protocol_->SendAudio(std::move(packet));
    }
    // Set the chat state to wake word detected
    protocol_->SendWakeWordDetected(wake_word);
    SetListeningMode(GetDefaultListeningMode());
#else
    // Set flag to play popup sound after state changes to listening
    // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing)
    play_popup_on_listening_ = true;
    SetListeningMode(GetDefaultListeningMode());
#endif
}

#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING
// 2K.3: identical audio work, in the same relative order, but before any screen update; the
// screen update takes the LVGL lock with a bounded timeout and is otherwise postponed
// (coalesced) to the next clock tick. See ApplyStateVisuals() for the screen part.
void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    clock_ticks_ = 0;
    // Any state change invalidates a pending deferred listening start;
    // the Listening case below re-arms it when needed.
    pending_listening_start_ = false;

    auto& board = Board::GetInstance();
    auto led = board.GetLed();
    led->OnStateChanged();

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            break;
        case kDeviceStateListening:
            // Make sure the audio processor is running
            if (play_popup_on_listening_ || !audio_service_.IsAudioProcessorRunning()) {
                // For auto mode, wait for the playback queue to drain before enabling
                // voice processing (deferred until MAIN_EVENT_PLAYBACK_DRAINED).
                if (listening_mode_ == kListeningModeAutoStop && !audio_service_.IsPlaybackIdle()) {
                    pending_listening_start_ = true;
                } else {
                    StartListeningAudio();
                }
            } else {
                ConfigureWakeWordForListening();
            }
            break;
        case kDeviceStateSpeaking:
            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.EnableVoiceProcessing(false);
                // Only AFE wake word can be detected in speaking mode
                audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            }
            audio_service_.ResetDecoder();
            break;
        case kDeviceStateNotifying:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            break;
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            // Do nothing
            break;
    }

#if CONFIG_SPUC_MAIN_LVGL_UI_APPLY
    RequestStateVisuals();
#else
    state_visual_pending_ = true;
    TryApplyStateVisuals(CONFIG_SPUC_MAIN_LVGL_TRANSITION_TIMEOUT_MS);
#endif
}

#if CONFIG_SPUC_MAIN_LVGL_UI_APPLY
#if CONFIG_SPUC_MAIN_LVGL_UI_CONTENT
// 2K.5. The state visuals are written into the screen model now, in program order with every
// other screen write (so nothing older can land after them), then drawn as in 2K.4. Idle and
// Connecting start a new visual session: content of the ended one is dropped from then on.
void Application::RequestStateVisuals() {
    const DeviceState state = GetDeviceState();
    if (state == kDeviceStateIdle || state == kDeviceStateConnecting) {
        visual_session_.fetch_add(1, std::memory_order_acq_rel);
    }
    const uint32_t idle_allowed = last_error_message_.empty() ? kVisualIdleAllowed : 0;
    DrawStateVisuals(idle_allowed | uint32_t(state));  // into screen_ (SPUC_UI)
    TryApplyStateVisuals(CONFIG_SPUC_MAIN_LVGL_TRANSITION_TIMEOUT_MS);
}

bool Application::VisualsPending() const { return screen_.Pending(); }

// Display lock held (recursive), any task: the LVGL task through its timer, the main task
// through TryApplyStateVisuals / HandleClockTick. Draws the oldest batch of the model.
void Application::ApplyPendingVisuals() {
    if (!VisualsPending()) {
        return;
    }
    const int64_t first = screen_.ApplyTo(Board::GetInstance().GetDisplay());
    const int64_t since = visual_deferred_since_us_.exchange(0, std::memory_order_acq_rel);
#if CONFIG_SPUC_DIAG_2K2
    const int64_t now = esp_timer_get_time();
    if (first != 0) {  // every drawn batch: first write -> drawn
        diag2k2::g.visual_recovery.Record(diag2k2::Clamp(now - first), first);
    }
    const uint32_t coalesced = screen_.coalesced();
    if (coalesced != visual_coalesced_seen_) {
        diag2k2::g.visual_coalesced.Hit(now, coalesced - visual_coalesced_seen_);
        visual_coalesced_seen_ = coalesced;
    }
#else
    (void)first;
#endif
    (void)since;
}

// Main task, after a screen write: draw now if the lock happens to be free, never wait.
void Application::FlushScreen() { TryApplyStateVisuals(1); }

// Protocol content is dropped if its session ended before it reached the main task.
bool Application::VisualSessionCurrent(uint32_t session) {
    if (session == visual_session_.load(std::memory_order_acquire)) {
        return true;
    }
#if CONFIG_SPUC_DIAG_2K2
    diag2k2::g.visual_stale.Hit(diag2k2::NowUs());
#endif
    return false;
}
#else
// 2K.4. Records the latest state visuals (with the error check of the original handler taken
// now, when the original drew them) and draws them at once if the lock is free within the
// transition timeout; otherwise the LVGL task draws them between frames (SetUiTaskHook).
void Application::RequestStateVisuals() {
    uint32_t seq = ++visual_seq_ & 0xFFFFFF;
    if (seq == 0) {  // 0 is "never requested"
        seq = visual_seq_ = 1;
    }
    const uint32_t idle_allowed = last_error_message_.empty() ? kVisualIdleAllowed : 0;
    visual_request_.store(seq << 8 | idle_allowed | uint32_t(GetDeviceState()),
                          std::memory_order_release);
    TryApplyStateVisuals(CONFIG_SPUC_MAIN_LVGL_TRANSITION_TIMEOUT_MS);
}

bool Application::VisualsPending() const {
    return clear_system_chat_request_.load(std::memory_order_acquire) ||
           (visual_request_.load(std::memory_order_acquire) >> 8) !=
               visual_applied_seq_.load(std::memory_order_acquire);
}

// Display lock held (recursive), any task: the LVGL task through its timer, the main task
// through TryApplyStateVisuals / HandleClockTick / VisualOrderGuard. The lock serialises the
// appliers; only the latest request is drawn and each request at most once.
void Application::ApplyPendingVisuals() {
    if (!VisualsPending()) {
        return;
    }
    auto display = Board::GetInstance().GetDisplay();
    if (clear_system_chat_request_.exchange(false, std::memory_order_acq_rel)) {
        display->SetChatMessage("system", "");
    }
    const uint32_t request = visual_request_.load(std::memory_order_acquire);
    if ((request >> 8) != visual_applied_seq_.load(std::memory_order_relaxed)) {
        visual_applied_seq_.store(request >> 8, std::memory_order_release);
        DrawStateVisuals(request);
    }
    const int64_t since = visual_deferred_since_us_.exchange(0, std::memory_order_acq_rel);
    if (since != 0) {
#if CONFIG_SPUC_DIAG_2K2
        diag2k2::g.visual_recovery.Record(diag2k2::Clamp(esp_timer_get_time() - since), since);
#endif
    }
}
#endif  // CONFIG_SPUC_MAIN_LVGL_UI_CONTENT

// Screen part of a state change, exactly the calls the original handler made per state.
// 2K.5: written into the screen model instead of the display (SPUC_UI).
void Application::DrawStateVisuals(uint32_t request) {
    auto display = SPUC_UI(Board::GetInstance().GetDisplay());
    switch (DeviceState(request & 0x3F)) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            // Keep a just-raised network error visible (see the original handler).
            if (request & kVisualIdleAllowed) {
                display->SetStatus(Lang::Strings::STANDBY);
                display->ClearChatMessages();  // Clear messages first
                display->SetEmotion("neutral");
            }
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");
            break;
        case kDeviceStateSpeaking:
        case kDeviceStateNotifying:
            display->SetStatus(Lang::Strings::SPEAKING);
            break;
        default:
            break;
    }
}

// Main task. Draws the pending visuals if the lock is free within timeout_ms; otherwise they
// stay pending for the LVGL task, which is the one rendering while the lock is busy.
bool Application::TryApplyStateVisuals(int timeout_ms) {
    if (!VisualsPending()) {
        return true;
    }
    auto display = Board::GetInstance().GetDisplay();
    DisplayTryLockGuard lock(display, timeout_ms);
    if (!lock.locked()) {
        const int64_t now = esp_timer_get_time();
        int64_t none = 0;
        visual_deferred_since_us_.compare_exchange_strong(none, now, std::memory_order_acq_rel);
        if (!VisualsPending()) {  // drawn by the LVGL task meanwhile: nothing was postponed
            int64_t mine = now;
            visual_deferred_since_us_.compare_exchange_strong(mine, 0, std::memory_order_acq_rel);
        }
#if CONFIG_SPUC_DIAG_2K2
        diag2k2::g.visual_deferred.Hit(now);
#endif
        return false;
    }
    ApplyPendingVisuals();
    return true;
}

// One second tick, one non-blocking try: still-pending visuals, then the status bar, in that
// order. A busy lock skips this second; the next tick redraws the current values.
void Application::HandleClockTick() {
    clock_ticks_++;
    auto display = Board::GetInstance().GetDisplay();
    {
        DisplayTryLockGuard lock(display, 1);
        if (lock.locked()) {
            ApplyPendingVisuals();
            display->UpdateStatusBar();
        }
#if CONFIG_SPUC_DIAG_2K2
        else {
            diag2k2::g.tick_skipped.Hit(diag2k2::NowUs());
        }
#endif
    }

    // Print debug info every 10 seconds
    if (clock_ticks_ % 10 == 0) {
        SystemInfo::PrintHeapStats();
    }
}

// As 2K.3: the idle state is set first; the message clear is drawn before the Idle visuals.
void Application::FinishAudioChannelClosed() {
#if CONFIG_SPUC_MAIN_LVGL_UI_CONTENT
    screen_.SetChatMessage("system", "");
#else
    clear_system_chat_request_.store(true, std::memory_order_release);
#endif
    const bool changes = GetDeviceState() != kDeviceStateIdle;
    if (!SetDeviceState(kDeviceStateIdle) || !changes) {
        // No state handler will run: draw the clear now if the lock is free, else LVGL does.
        TryApplyStateVisuals(CONFIG_SPUC_MAIN_LVGL_TRANSITION_TIMEOUT_MS);
    }
}
#else
// Screen part of a state change, exactly the calls the original handler made per state.
// Called with the LVGL lock already held (recursive), from the main task only.
void Application::ApplyStateVisuals(DeviceState state) {
    auto display = Board::GetInstance().GetDisplay();
    switch (state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            // Keep a just-raised network error visible (see the original handler).
            if (last_error_message_.empty()) {
                display->SetStatus(Lang::Strings::STANDBY);
                display->ClearChatMessages();  // Clear messages first
                display->SetEmotion("neutral");
            }
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");
            break;
        case kDeviceStateSpeaking:
        case kDeviceStateNotifying:
            display->SetStatus(Lang::Strings::SPEAKING);
            break;
        default:
            break;
    }
}

// Applies the postponed screen work if the LVGL lock is available within timeout_ms. Only the
// latest state is drawn (the flags coalesce), so a skipped transition is never replayed.
bool Application::TryApplyStateVisuals(int timeout_ms) {
    if (!state_visual_pending_ && !clear_system_chat_pending_) {
        return true;
    }
    auto display = Board::GetInstance().GetDisplay();
    DisplayTryLockGuard lock(display, timeout_ms);
    if (!lock.locked()) {
        const int64_t now = esp_timer_get_time();
        if (visual_deferred_since_us_ == 0) {
            visual_deferred_since_us_ = now;
        }
#if CONFIG_SPUC_DIAG_2K2
        diag2k2::g.visual_deferred.Hit(now);
#endif
        return false;
    }
    if (clear_system_chat_pending_) {
        clear_system_chat_pending_ = false;
        display->SetChatMessage("system", "");
    }
    if (state_visual_pending_) {
        state_visual_pending_ = false;
        ApplyStateVisuals(GetDeviceState());
    }
    if (visual_deferred_since_us_ != 0) {
#if CONFIG_SPUC_DIAG_2K2
        diag2k2::g.visual_recovery.Record(
            diag2k2::Clamp(esp_timer_get_time() - visual_deferred_since_us_),
            visual_deferred_since_us_);
#endif
        visual_deferred_since_us_ = 0;
    }
    return true;
}

// One second tick: postponed transition screen work, then the status bar, never waiting for
// the LVGL lock. A busy lock skips this second; the next tick redraws the current values.
void Application::HandleClockTick() {
    clock_ticks_++;
    TryApplyStateVisuals(1);
    auto display = Board::GetInstance().GetDisplay();
    {
        DisplayTryLockGuard lock(display, 1);
        if (lock.locked()) {
            display->UpdateStatusBar();
        }
#if CONFIG_SPUC_DIAG_2K2
        else {
            diag2k2::g.tick_skipped.Hit(diag2k2::NowUs());
        }
#endif
    }

    // Print debug info every 10 seconds
    if (clock_ticks_ % 10 == 0) {
        SystemInfo::PrintHeapStats();
    }
}

// Audio channel closed by the protocol: the original lambda cleared the system message and
// then set Idle. The state change (whose handler runs the audio work first) goes first; the
// message clear joins the postponed screen work and is drawn before the Idle visuals, as before.
void Application::FinishAudioChannelClosed() {
    clear_system_chat_pending_ = true;
    const bool changes = GetDeviceState() != kDeviceStateIdle;
    if (!SetDeviceState(kDeviceStateIdle) || !changes) {
        // No state handler will run: draw the clear now if the lock is free, else on the tick.
        TryApplyStateVisuals(CONFIG_SPUC_MAIN_LVGL_TRANSITION_TIMEOUT_MS);
    }
}
#endif  // CONFIG_SPUC_MAIN_LVGL_UI_APPLY
#else
void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    clock_ticks_ = 0;
    // Any state change invalidates a pending deferred listening start;
    // the Listening case below re-arms it when needed.
    pending_listening_start_ = false;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            // Keep a just-raised network error visible. SetDeviceState(idle)
            // queues STATE_CHANGED after Alert(), and the idle handler would
            // otherwise wipe the status, emotion, and chat message.
            if (last_error_message_.empty()) {
                display->SetStatus(Lang::Strings::STANDBY);
                display->ClearChatMessages();  // Clear messages first
                display->SetEmotion(
                    "neutral");  // Then set emotion (wechat mode checks child count)
            }
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");

            // Make sure the audio processor is running
            if (play_popup_on_listening_ || !audio_service_.IsAudioProcessorRunning()) {
                // For auto mode, wait for the playback queue to drain before enabling
                // voice processing. This prevents audio truncation when STOP arrives
                // late due to network jitter. Instead of blocking the main loop here,
                // defer the start until MAIN_EVENT_PLAYBACK_DRAINED arrives.
                if (listening_mode_ == kListeningModeAutoStop && !audio_service_.IsPlaybackIdle()) {
                    pending_listening_start_ = true;
                } else {
                    StartListeningAudio();
                }
            } else {
                ConfigureWakeWordForListening();
            }
            break;
        case kDeviceStateSpeaking:
            display->SetStatus(Lang::Strings::SPEAKING);

            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.EnableVoiceProcessing(false);
                // Only AFE wake word can be detected in speaking mode
                audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            }
            audio_service_.ResetDecoder();
            break;
        case kDeviceStateNotifying:
            display->SetStatus(Lang::Strings::SPEAKING);
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            break;
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            // Do nothing
            break;
    }
}
#endif

void Application::ShowStartupWakeWordHint() {
    // A coalesced activation/state event can queue another idle UI cleanup.
    // Wait for it before adding the hint, or ClearChatMessages() would erase it.
    if (!pending_startup_wake_word_hint_ ||
        (xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED)) {
        return;
    }
#if CONFIG_SPUC_MAIN_LVGL_NONBLOCKING
    // Postponed state visuals (ClearChatMessages) would erase the hint: wait for them too.
#if CONFIG_SPUC_MAIN_LVGL_UI_APPLY
    if (VisualsPending()) {
        return;
    }
#else
    if (state_visual_pending_ || clear_system_chat_pending_) {
        return;
    }
#endif
#endif
    pending_startup_wake_word_hint_ = false;
    const auto state = GetDeviceState();
    const bool wake_word_running = audio_service_.IsWakeWordRunning();
    if (state != kDeviceStateIdle || !last_error_message_.empty() || !wake_word_running) {
        ESP_LOGI(TAG, "Startup wake word hint skipped (state=%d, wake word running=%d, error=%d)",
                 static_cast<int>(state), wake_word_running, !last_error_message_.empty());
        return;
    }

    const auto wake_words = audio_service_.GetWakeWords();
    std::string words;
    for (auto it = wake_words.begin(); it != wake_words.end(); ++it) {
        if (it->empty() || std::find(wake_words.begin(), it, *it) != it) {
            continue;
        }
        if (!words.empty()) {
            words += " / ";
        }
        words += *it;
    }
    if (words.empty()) {
        ESP_LOGW(TAG, "Startup wake word hint skipped: no available wake words");
        return;
    }
    std::string message = Lang::Strings::WAKE_WORD_HINT;
    const auto placeholder = message.find("%s");
    if (placeholder == std::string::npos) {
        ESP_LOGE(TAG, "Startup wake word hint skipped: invalid message template");
        return;
    }
    message.replace(placeholder, 2, words);
    if (startup_wake_word_hint_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto app = static_cast<Application*>(arg);
                    xEventGroupSetBits(app->event_group_, MAIN_EVENT_STARTUP_HINT_TIMEOUT);
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "startup_hint",
            .skip_unhandled_events = false,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &startup_wake_word_hint_timer_));
    }
    ESP_LOGI(TAG, "Startup wake word hint: %s", message.c_str());
    SPUC_UI(Board::GetInstance().GetDisplay())->SetChatMessage("assistant", message.c_str());
    SPUC_UI_FLUSH();
    startup_wake_word_hint_message_ = std::move(message);
    ESP_ERROR_CHECK(esp_timer_start_once(startup_wake_word_hint_timer_, 5000 * 1000));
}

void Application::HideStartupWakeWordHint() {
    if (startup_wake_word_hint_message_.empty()) {
        return;
    }
    // A conversation or alert may have replaced the hint while its timer was running.
    SPUC_UI(Board::GetInstance().GetDisplay())
        ->RemoveChatMessage("assistant", startup_wake_word_hint_message_.c_str());
    SPUC_UI_FLUSH();
    startup_wake_word_hint_message_.clear();
}

void Application::StartListeningAudio() {
    // Runs in the main loop, either directly from HandleStateChangedEvent or
    // deferred via MAIN_EVENT_PLAYBACK_DRAINED once the playback queue drains.
    if (GetDeviceState() != kDeviceStateListening) {
        return;
    }
    if (!protocol_) {
        ESP_LOGW(TAG, "Cannot start listening: protocol was released");
        SetDeviceState(kDeviceStateIdle);
        return;
    }

    // Send the start listening command
    protocol_->SendStartListening(listening_mode_);
    audio_service_.EnableVoiceProcessing(true);

    ConfigureWakeWordForListening();

    // Play popup sound after ResetDecoder (in EnableVoiceProcessing) has been called
    if (play_popup_on_listening_) {
        play_popup_on_listening_ = false;
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    }
}

void Application::ConfigureWakeWordForListening() {
#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
    // Enable wake word detection in listening mode (configured via Kconfig)
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
    // Disable wake word detection in listening mode
    audio_service_.EnableWakeWordDetection(false);
#endif
}

void Application::StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles) {
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy()) {
        ESP_LOGW(TAG, "Ignoring notify message while device is busy");
        return;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
    audio_service_.ReleaseWakeWordResources();
    while (audio_service_.PopPacketFromSendQueue()) {
        // Discard microphone audio left over from a previous conversation.
    }

    if (!SetDeviceState(kDeviceStateNotifying)) {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return;
    }

    audio_service_.ResetDecoder();
    uint32_t playback_id = ++notification_playback_id_;
    if (playback_id == 0) {
        playback_id = ++notification_playback_id_;
    }
    audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);

    bool started = notify_player_.Start(
        std::move(audio_url), std::move(subtitles), playback_id,
        [this](uint32_t id, const std::string& text) {
            Schedule([this, id, text]() {
                if (GetDeviceState() == kDeviceStateNotifying && notification_playback_id_ == id) {
                    SPUC_VISUAL_ORDER();
                    SPUC_UI(Board::GetInstance().GetDisplay())
                        ->SetChatMessage("assistant", text.c_str());
                    SPUC_UI_FLUSH();
                }
            });
        },
        [this](uint32_t id, bool success) {
            Schedule([this, id, success]() { HandleNotificationFinished(id, success); });
        });

    if (!started) {
        ESP_LOGE(TAG, "Failed to start notification playback");
        StopNotification();
    }
}

void Application::StopNotification() {
    notify_player_.Stop();
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    SPUC_UI(board.GetDisplay())->SetChatMessage("assistant", "");
    SPUC_UI_FLUSH();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    if (GetDeviceState() == kDeviceStateNotifying) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleNotificationFinished(uint32_t playback_id, bool success) {
    if (GetDeviceState() != kDeviceStateNotifying || notification_playback_id_ != playback_id) {
        return;
    }
    ESP_LOGI(TAG, "Notification playback %lu %s", static_cast<unsigned long>(playback_id),
             success ? "completed" : "failed");
    StopNotification();
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
#if CONFIG_SPUC_BARGEIN_DIAG
    bargein::RecordEvent(esp_timer_get_time(), bargein::kAbort, uint16_t(reason));
#endif
#if CONFIG_SPUC_TURN_DIAG
    turndiag::OnLocal(xTaskGetCurrentTaskHandle(), esp_timer_get_time(), turndiag::kAbort,
                      uint16_t(reason));
#endif
    aborted_ = true;
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

#if CONFIG_SPUC_BARGEIN_DIAG
// Transport task (OnIncomingJson). tts events with their arrival time; on stop, the playback
// context: ms since the last TTS audio packet, queue depths and drained state (try-lock only).
void Application::BargeinTtsEvent(const char* state, const struct cJSON* root) {
    const int64_t now = esp_timer_get_time();
    if (strcmp(state, "start") == 0) {
        bargein::RecordEvent(now, bargein::kTtsStart);
    } else if (strcmp(state, "stop") == 0) {
        const int64_t last = bargein::g_counters.last_audio_rx_us.load(std::memory_order_relaxed);
        const uint32_t since_ms =
            last > 0 ? uint32_t(std::min<int64_t>((now - last) / 1000, 0xFFFF)) : 0xFFFF;
        uint32_t decode = 0, playback = 0;
        bool idle = false;
        const bool got = audio_service_.BargeinPlaybackContext(decode, playback, idle);
        bargein::RecordEvent(now, bargein::kTtsStop, uint16_t(GetDeviceState()),
                             bargein::PackStopContext(since_ms, decode, playback, !got, idle));
    } else if (strcmp(state, "sentence_start") == 0) {
        auto text = cJSON_GetObjectItem(root, "text");
        bargein::RecordEvent(
            now, bargein::kSentence,
            uint16_t(cJSON_IsString(text) ? std::min<size_t>(strlen(text->valuestring), 0xFFFF)
                                          : 0));
    }
}
#endif

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const {
    return aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }

    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download",
          Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG,
                 "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start();                              // Restart audio service
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);  // Restore power save level
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000));  // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();

    if (state == kDeviceStateIdle) {
        // May be called from outside the main task (e.g. board button
        // callbacks), so schedule the invocation instead of running it here
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateIdle) {
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateNotifying) {
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateSpeaking) {
        Schedule([this]() { AbortSpeaking(kAbortReasonNone); });
    } else if (state == kDeviceStateListening) {
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback) {
    mcp_broadcast_callback_ = std::move(callback);
}

void Application::SendMcpMessage(const std::string& payload) {
    // Always schedule to run in main task for thread safety
    Schedule([this, payload]() {
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
        if (mcp_broadcast_callback_) {
            mcp_broadcast_callback_(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
            case kAecOff:
                audio_service_.EnableDeviceAec(false);
                SPUC_UI(display)->ShowNotification(Lang::Strings::RTC_MODE_OFF);
                break;
            case kAecOnServerSide:
                audio_service_.EnableDeviceAec(false);
                SPUC_UI(display)->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
            case kAecOnDeviceSide:
                audio_service_.EnableDeviceAec(true);
                SPUC_UI(display)->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
        }

        SPUC_UI_FLUSH();
        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) { audio_service_.PlaySound(sound); }

void Application::ResetProtocol() {
    Schedule([this]() {
        if (GetDeviceState() == kDeviceStateNotifying) {
            StopNotification();
        }
        // Close audio channel if opened
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        // Reset protocol
        protocol_.reset();
    });
}

// Main-task adapter that lets session_close.h drive the real Application.
struct ApplicationSessionEnv {
    Application& app;

    DeviceState state() const { return app.GetDeviceState(); }
    bool protocol_present() const { return app.protocol_ != nullptr; }
    bool channel_open() const { return app.protocol_ && app.protocol_->IsAudioChannelOpened(); }
    void stop_notification() { app.StopNotification(); }
    void close_channel() { app.protocol_->CloseAudioChannel(); }
    void reset_protocol() { app.protocol_.reset(); }
    bool set_idle() { return app.SetDeviceState(kDeviceStateIdle); }
    void schedule(std::function<void()> task) { app.Schedule(std::move(task)); }
    void note(session_close::Note note) const {
        switch (note) {
            case session_close::Note::ForcedIdle:
                ESP_LOGW(TAG, "Audio channel closed but state lagged: forcing idle");
                break;
            case session_close::Note::CloseFailed:
                ESP_LOGE(TAG, "Audio session could not be closed (state %d)",
                         static_cast<int>(app.GetDeviceState()));
                break;
            case session_close::Note::ReleaseRefusedState:
                ESP_LOGW(TAG, "Protocol not released: a session started (state %d)",
                         static_cast<int>(app.GetDeviceState()));
                break;
            case session_close::Note::ReleaseRefusedChannelOpen:
                ESP_LOGW(TAG, "Protocol not released: audio channel was reopened");
                break;
            case session_close::Note::ReleaseIncomplete:
                ESP_LOGE(TAG, "Protocol still present after release");
                break;
        }
    }
};

void Application::CloseAudioSessionThen(std::function<void(bool)> done) {
    Schedule([this, done = std::move(done)]() mutable {
        session_close::CloseSession(ApplicationSessionEnv{*this}, std::move(done));
    });
}

void Application::ReleaseProtocolThen(std::function<void(bool)> done) {
    Schedule([this, done = std::move(done)]() mutable {
        session_close::ReleaseProtocol(ApplicationSessionEnv{*this}, std::move(done));
    });
}
