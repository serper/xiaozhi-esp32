#ifndef AFE_AUDIO_ENGINE_H
#define AFE_AUDIO_ENGINE_H

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_afe_sr_models.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

#include "audio_engine.h"
#if CONFIG_SPUC_ASYNC_CAPTURE
#include "audio/mmr_ingress.h"
#if CONFIG_SPUC_AFE_FETCH_GATE
#include "audio/afe_fetch_gate.h"
#endif
#if CONFIG_SPUC_AFE_FETCH_CREDITS
#include "audio/afe_fetch_credits.h"
#endif
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
#include "audio/afe_recovery_diag.h"
#include "audio/afe_reset_epoch.h"
#endif
#endif

#include "wake_words/wake_word_audio_cache.h"

class CustomWakeWord;

class AfeAudioEngine : public AudioEngine {
public:
    AfeAudioEngine();
    ~AfeAudioEngine() override;

    bool Initialize(AudioCodec* codec, int frame_duration_ms, srmodel_list_t* models_list) override;
    void Feed(std::vector<int16_t>&& data) override;
#if CONFIG_SPUC_ASYNC_CAPTURE
    void Feed(std::vector<int16_t>&& data, AudioInputMetadata metadata) override;
    void ResetInputSession() override;
    AudioIngressDiagnostics GetInputDiagnostics() override;
#endif

    void EnableWakeWordDetection(bool enable) override;
    void EnableVoiceProcessing(bool enable) override;
    void EnableDeviceAec(bool enable) override;

    bool HasWakeWord() const override;
    bool IsWakeWordDetectionEnabled() const override;
    bool IsVoiceProcessingEnabled() const override;
    bool IsAfeWakeWord() const override { return HasWakeWord(); }
    std::vector<std::string> GetWakeWords() const override;
    size_t GetFeedSize() const override;

    void OnWakeWordDetected(std::function<void(const std::string& wake_word)> callback) override;
    void OnOutput(std::function<void(std::vector<int16_t>&& data)> callback) override;
    void OnVadStateChange(std::function<void(bool speaking)> callback) override;

    void EncodeWakeWordData() override;
    bool GetWakeWordOpus(std::vector<uint8_t>& opus) override;
    const std::string& GetLastDetectedWakeWord() const override { return last_detected_wake_word_; }

private:
    enum class WakeDetector {
        kNone,
        kWakeNet,
        kMultiNet,
    };

    static constexpr EventBits_t kWakeWordEnabled = 1 << 0;
    static constexpr EventBits_t kVoiceProcessingEnabled = 1 << 1;
    static constexpr EventBits_t kAfeActive = 1 << 2;
#if CONFIG_SPUC_ASYNC_CAPTURE && CONFIG_SPUC_AFE_FETCH_CREDITS
    // Wakes ProcessingTask when it has nothing to fetch: a feed was accepted, or a
    // reset/control request is pending. An event bit on the existing group (ESP-SR 2.4.7 uses
    // no task notifications, but the engine already waits on this group).
    static constexpr EventBits_t kFetchWake = 1 << 3;
    // With credits the chunk is already readable; the timeout only bounds an accounting
    // inconsistency (same value as the legacy poll, so reset/control latency is unchanged).
    static constexpr int kCreditFetchTimeoutMs = 20;
    static constexpr int kIdleWaitMs = 100;        // housekeeping when nothing is pending
    static constexpr int kPendingWorkWaitMs = 10;  // retry of a deferred reset/control
#endif
#if CONFIG_SPUC_AFE_RECOVERY_NOTIFY
    // P4 W: wakes the ingress when audio_afe has served a reset or applied the AFE controls the
    // ingress is waiting for. Only a hint: the waiter re-checks its predicate (epochs/flags), so
    // a stale, duplicated or lost bit costs at most one tick (the wait keeps a 1-tick timeout).
    static constexpr EventBits_t kIngressWake = 1 << 4;
#endif
    static constexpr size_t kProcessingTaskStackSize = 4096;

    AudioCodec* codec_ = nullptr;
    srmodel_list_t* models_ = nullptr;
    bool owns_models_ = false;
    const esp_afe_sr_iface_t* afe_iface_ = nullptr;
    esp_afe_sr_data_t* afe_data_ = nullptr;
    EventGroupHandle_t event_group_ = nullptr;
    TaskHandle_t processing_task_ = nullptr;
    StaticTask_t* processing_task_buffer_ = nullptr;
    StackType_t* processing_task_stack_ = nullptr;
    int frame_samples_ = 0;
    bool is_speaking_ = false;
    std::atomic<bool> device_aec_enabled_{false};
    // Deferred AFE buffer reset, performed by ProcessingTask (see UpdateActiveState)
    std::atomic<bool> reset_pending_{false};
    // Deferred WakeNet/AEC toggles, applied by ProcessingTask (see ApplyAfeControls)
    std::atomic<bool> afe_control_dirty_{false};
    // Deferred output_buffer_ clear, performed by the output-producing task
    std::atomic<bool> output_reset_pending_{false};
    // Incremented whenever an active AFE session is invalidated. ProcessingTask
    // uses it to reject a fetch result produced before a disable/re-enable cycle.
    std::atomic<uint32_t> control_generation_{0};
    WakeDetector wake_detector_ = WakeDetector::kNone;

    std::unique_ptr<CustomWakeWord> custom_wake_word_;
    std::vector<std::string> wake_words_;
    std::string last_detected_wake_word_;
    std::vector<int16_t> input_buffer_;
    std::vector<int16_t> output_buffer_;
    std::mutex input_buffer_mutex_;

    std::function<void(const std::string&)> wake_word_detected_callback_;
    std::function<void(std::vector<int16_t>&&)> output_callback_;
    std::function<void(bool)> vad_state_change_callback_;

    TaskHandle_t wake_word_encode_task_ = nullptr;
    StaticTask_t* wake_word_encode_task_buffer_ = nullptr;
    StackType_t* wake_word_encode_task_stack_ = nullptr;
    WakeWordAudioCache wake_word_audio_cache_;
    std::deque<std::vector<uint8_t>> wake_word_opus_;
    std::mutex wake_word_mutex_;
    std::condition_variable wake_word_cv_;

    void FeedSynchronous(std::vector<int16_t>&& data, uint32_t generation = 0);

#if CONFIG_SPUC_ASYNC_CAPTURE
    audio_ingress::Queue* ingress_ = nullptr;
    portMUX_TYPE ingress_lock_ = portMUX_INITIALIZER_UNLOCKED;
    TaskHandle_t ingress_task_ = nullptr;
    StackType_t* ingress_stack_ = nullptr;
    StaticTask_t* ingress_tcb_ = nullptr;
    std::atomic<bool> ingress_stop_{false}, ingress_exited_{false};
    void IngressTask();
#if CONFIG_SPUC_AFE_FETCH_GATE
    audio_ingress::FetchGate fetch_gate_;
    std::atomic<bool> processing_exited_{false};
#endif
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    audio_ingress::FetchCredits fetch_credits_;     // guarded by ingress_lock_
    bool credit_mode_ = false;                      // set once at init; false => legacy polling
    audio_ingress::RateLimit fetch_warning_limit_;  // ProcessingTask only
    void WakeProcessing();
#endif
    bool IngressCurrent(uint32_t generation);
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
    // P4 E: epoch confirmation of the resets requested for discontinuity episodes.
    audio_ingress::ResetEpochs reset_epochs_;
#endif
#endif
    void ProcessingTask();
    void UpdateActiveState();
    void UpdateAecState();
    void ApplyAfeControls();
    void ApplyPendingReset();
    void OutputRawAudio(const std::vector<int16_t>& data);
    void HandleWakeWordResult(const afe_fetch_result_t* result);
    void HandleVoiceResult(const afe_fetch_result_t* result);
};

#endif
