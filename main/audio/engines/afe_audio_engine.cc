#include "afe_audio_engine.h"
#include "audio/latency_trace.h"
#include "audio/scheduling_trace.h"
#include "audio/stream_trace.h"
#if CONFIG_SPUC_DIAG_2K2
#include "audio/diag_2k2.h"
#endif
#if CONFIG_SPUC_DIAG_2K6
#include "audio/diag_2k6.h"
#endif

#include <cassert>
#include <cstring>
#include <string_view>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_vadn_models.h>

#include "audio_service.h"
#include "wake_words/custom_wake_word.h"
#if CONFIG_SPUC_BARGEIN_DIAG
#include "audio/bargein_diag.h"
#endif
#if CONFIG_SPUC_SHADOW_GATE
#include "audio/shadow_gate.h"
#endif
#if CONFIG_SPUC_TURN_DIAG
#include "audio/turn_diag.h"
#endif

#define TAG "AfeAudioEngine"

#if CONFIG_USE_AUDIO_PROCESSOR
static constexpr bool kUseAfeForVoiceProcessing = true;
#else
static constexpr bool kUseAfeForVoiceProcessing = false;
#endif

AfeAudioEngine::AfeAudioEngine() { event_group_ = xEventGroupCreate(); }

AfeAudioEngine::~AfeAudioEngine() {
#if CONFIG_SPUC_ASYNC_CAPTURE
    ingress_stop_ = true;
    if (ingress_task_) {
        xTaskNotifyGive(ingress_task_);
        while (!ingress_exited_.load())
            vTaskDelay(1);
        vTaskDelete(ingress_task_);
    }
    if (processing_task_) {
#if CONFIG_SPUC_AFE_FETCH_GATE
        xTaskNotifyGive(processing_task_);
        while (!processing_exited_.load())
            vTaskDelay(1);
#endif
        vTaskDelete(processing_task_);
    }
    if (ingress_) {
        ingress_->~Queue();
        heap_caps_free(ingress_);
    }
    heap_caps_free(ingress_stack_);
    heap_caps_free(ingress_tcb_);

#endif
    custom_wake_word_.reset();
    if (afe_data_ != nullptr) {
        afe_iface_->destroy(afe_data_);
    }
    if (processing_task_stack_ != nullptr) {
        heap_caps_free(processing_task_stack_);
    }
    if (processing_task_buffer_ != nullptr) {
        heap_caps_free(processing_task_buffer_);
    }
    if (wake_word_encode_task_stack_ != nullptr) {
        heap_caps_free(wake_word_encode_task_stack_);
    }
    if (wake_word_encode_task_buffer_ != nullptr) {
        heap_caps_free(wake_word_encode_task_buffer_);
    }
    if (owns_models_ && models_ != nullptr) {
        esp_srmodel_deinit(models_);
    }
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
}

bool AfeAudioEngine::Initialize(AudioCodec* codec, int frame_duration_ms,
                                srmodel_list_t* models_list) {
    if (afe_data_ != nullptr || (codec_ != nullptr && !kUseAfeForVoiceProcessing &&
                                 wake_detector_ == WakeDetector::kNone)) {
#if CONFIG_SPUC_ASYNC_CAPTURE
        return ingress_task_ != nullptr;
#else
        return true;
#endif
    }
    if (codec == nullptr) {
        ESP_LOGE(TAG, "Codec is null");
        return false;
    }

    codec_ = codec;
#if CONFIG_SPUC_ASYNC_CAPTURE
    if (codec_->input_channels() != 3 || codec_->input_sample_rate() != 16000)
        return false;
    if (!ingress_) {
        void* memory = heap_caps_malloc(sizeof(audio_ingress::Queue), MALLOC_CAP_SPIRAM);
        if (memory)
            ingress_ = new (memory) audio_ingress::Queue();
        ingress_stack_ = static_cast<StackType_t*>(heap_caps_malloc(4096, MALLOC_CAP_SPIRAM));
        ingress_tcb_ =
            static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
        if (!ingress_ || !ingress_stack_ || !ingress_tcb_) {
            if (ingress_) {
                ingress_->~Queue();
                heap_caps_free(ingress_);
                ingress_ = nullptr;
            }
            heap_caps_free(ingress_stack_);
            heap_caps_free(ingress_tcb_);
            ingress_stack_ = nullptr;
            ingress_tcb_ = nullptr;
            return false;
        }
    }
#endif

    frame_samples_ = frame_duration_ms * 16000 / 1000;
    output_buffer_.reserve(frame_samples_);

    if (models_list == nullptr) {
        models_ = esp_srmodel_init("model");
        owns_models_ = models_ != nullptr;
    } else {
        models_ = models_list;
    }

    char* wakenet_model_name = nullptr;
    char* multinet_model_name = nullptr;
    if (models_ != nullptr && models_->num > 0) {
        wakenet_model_name = esp_srmodel_filter(models_, ESP_WN_PREFIX, nullptr);
        multinet_model_name = esp_srmodel_filter(models_, ESP_MN_PREFIX, nullptr);
        for (int i = 0; i < models_->num; ++i) {
            ESP_LOGI(TAG, "Model %d: %s", i, models_->model_name[i]);
        }
    }

    if (multinet_model_name != nullptr) {
        wake_detector_ = WakeDetector::kMultiNet;
        custom_wake_word_ = std::make_unique<CustomWakeWord>();
        custom_wake_word_->OnWakeWordDetected([this](const std::string& wake_word) {
            last_detected_wake_word_ = wake_word;
            xEventGroupClearBits(event_group_, kWakeWordEnabled);
            UpdateActiveState();
            if (wake_word_detected_callback_) {
                wake_word_detected_callback_(wake_word);
            }
        });
        if (!custom_wake_word_->Initialize(codec_, models_)) {
            ESP_LOGE(TAG, "Failed to initialize MultiNet wake-word detector");
            custom_wake_word_.reset();
            wake_detector_ = WakeDetector::kNone;
            return false;
        }
    } else if (wakenet_model_name != nullptr) {
        wake_detector_ = WakeDetector::kWakeNet;
#if CONFIG_SEND_WAKE_WORD_DATA
        if (!wake_word_audio_cache_.Initialize(16000 * 2)) {
            ESP_LOGW(TAG, "Wake-word audio upload disabled: PSRAM cache allocation failed");
        }
#endif
    }

    const bool needs_afe = kUseAfeForVoiceProcessing || wake_detector_ != WakeDetector::kNone;
    if (!needs_afe) {
        ESP_LOGI(TAG, "Initialized as raw engine because AFE features are disabled");
        return true;
    }

    int ref_num = codec_->input_reference() ? 1 : 0;
    std::string input_format;
    for (int i = 0; i < codec_->input_channels() - ref_num; ++i) {
        input_format.push_back('M');
    }
    for (int i = 0; i < ref_num; ++i) {
        input_format.push_back('R');
    }

    char* vad_model_name =
        models_ == nullptr ? nullptr : esp_srmodel_filter(models_, ESP_VADN_PREFIX, nullptr);
    afe_config_t* afe_config =
        afe_config_init(input_format.c_str(), models_, AFE_TYPE_FD, AFE_MODE_LOW_COST);
    if (afe_config == nullptr) {
        ESP_LOGE(TAG, "Failed to create AFE configuration");
        return false;
    }

    afe_config->aec_init = codec_->input_reference();
    afe_config->aec_mode = AEC_MODE_FD_LOW_COST;
    afe_config->aec_nlp_level = AEC_NLP_LEVEL_VERYAGGR;
    if (codec_->input_channels() - ref_num > 1) {
        // Explicit multi-microphone codecs require SE; never fix output to raw mic 0.
        afe_config->se_init = true;
        afe_config->fixed_first_channel = false;
        afe_config->fixed_output_channel = false;
    }
    afe_config->ns_init = false;
    afe_config->vad_init = kUseAfeForVoiceProcessing;
    afe_config->vad_mode = VAD_MODE_0;
    afe_config->vad_min_noise_ms = 100;
    if (vad_model_name != nullptr) {
        afe_config->vad_model_name = vad_model_name;
    }
    afe_config->wakenet_init = wake_detector_ == WakeDetector::kWakeNet;
    afe_config->wakenet_model_name = nullptr;
    afe_config->wakenet_model_name_2 = nullptr;
    if (wake_detector_ == WakeDetector::kWakeNet && models_ != nullptr) {
        std::vector<char*> wakenet_models;
        for (int i = 0; i < models_->num; ++i) {
            char* name = models_->model_name[i];
            if (name != nullptr && strncmp(name, ESP_WN_PREFIX, strlen(ESP_WN_PREFIX)) == 0) {
                wakenet_models.push_back(name);
            }
        }
        if (!wakenet_models.empty()) {
            afe_config->wakenet_model_name = wakenet_models[0];
        }
        if (wakenet_models.size() > 1) {
            afe_config->wakenet_model_name_2 = wakenet_models[1];
        }
        // Only the two models selected above are active in the AFE.
        wake_words_.clear();
        for (auto name : {afe_config->wakenet_model_name, afe_config->wakenet_model_name_2}) {
            if (name == nullptr) {
                continue;
            }
            auto words = esp_srmodel_get_wake_words(models_, name);
            if (words == nullptr) {
                continue;
            }
            std::string_view remaining(words);
            while (!remaining.empty()) {
                const auto end = remaining.find(';');
                const auto word = remaining.substr(0, end);
                if (!word.empty()) {
                    wake_words_.emplace_back(word);
                }
                if (end == std::string_view::npos) {
                    break;
                }
                remaining.remove_prefix(end + 1);
            }
        }
    }
    afe_config->agc_init = false;
    afe_config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

    afe_config = afe_config_check(afe_config);
    const bool geometry_ok =
        afe_config != nullptr && afe_config->pcm_config.total_ch_num == codec_->input_channels() &&
        afe_config->pcm_config.mic_num == codec_->input_channels() - ref_num &&
        afe_config->pcm_config.ref_num == ref_num && afe_config->pcm_config.sample_rate == 16000;
    if (!geometry_ok || (codec_->input_channels() - ref_num > 1 &&
                         (!afe_config->se_init || afe_config->fixed_first_channel))) {
        ESP_LOGE(TAG, "AFE rejected input layout or multi-microphone SE: %s", input_format.c_str());
        if (afe_config != nullptr) {
            afe_config_free(afe_config);
        }
        return false;
    }
    ESP_LOGI(TAG,
             "AFE requested FD/LOW_COST format=%s mic=%d ref=%d SE=%d AEC=%d "
             "VAD=%d WakeNet=%d PSRAM=%d",
             input_format.c_str(), afe_config->pcm_config.mic_num, ref_num, afe_config->se_init,
             afe_config->aec_init, afe_config->vad_init, afe_config->wakenet_init,
             int(afe_config->memory_alloc_mode));

    ESP_LOGI(TAG, "Before AFE create: free=%u min=%u largest=%u",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    afe_iface_ = esp_afe_handle_from_config(afe_config);
    if (afe_iface_ != nullptr) {
        afe_data_ = afe_iface_->create_from_config(afe_config);
    }
    afe_config_free(afe_config);

    if (afe_iface_ == nullptr || afe_data_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create FD AFE instance");
        afe_iface_ = nullptr;
        afe_data_ = nullptr;
        return false;
    }

    if (afe_iface_->get_feed_channel_num(afe_data_) != codec_->input_channels() ||
        afe_iface_->get_feed_chunksize(afe_data_) <= 0 ||
        afe_iface_->get_fetch_chunksize(afe_data_) <= 0 ||
        afe_iface_->get_fetch_channel_num(afe_data_) != 1) {
        ESP_LOGE(TAG, "AFE feed/fetch geometry differs from codec");
        afe_iface_->destroy(afe_data_);
        afe_data_ = nullptr;
        afe_iface_ = nullptr;
        return false;
    }
#if CONFIG_SPUC_BARGEIN_DIAG
    bargein::OnAfeCreated(esp_timer_get_time());  // r3: marks the next playback onset
#endif
    ESP_LOGI(TAG, "AFE geometry feed=%d x %d fetch=%d x %d",
             afe_iface_->get_feed_chunksize(afe_data_), afe_iface_->get_feed_channel_num(afe_data_),
             afe_iface_->get_fetch_chunksize(afe_data_),
             afe_iface_->get_fetch_channel_num(afe_data_));

#if CONFIG_SPUC_ASYNC_CAPTURE && CONFIG_SPUC_AFE_FETCH_CREDITS
    {
        // One feed of N frames is expected to yield N / fetch_chunk results. Only an exact
        // ratio is used; anything else keeps the legacy polling loop.
        const int feed_frames = afe_iface_->get_feed_chunksize(afe_data_);
        const int fetch_frames = afe_iface_->get_fetch_chunksize(afe_data_);
        credit_mode_ =
            fetch_frames > 0 && feed_frames >= fetch_frames && feed_frames % fetch_frames == 0;
        fetch_credits_ = audio_ingress::FetchCredits(credit_mode_ ? feed_frames / fetch_frames : 1);
        ESP_LOGI(TAG, "AFE fetch policy: %s, %u result(s) per accepted feed, timeout %d ms",
                 credit_mode_ ? "credit-driven" : "legacy polling (ratio not exact)",
                 fetch_credits_.per_feed(), kCreditFetchTimeoutMs);
    }
#endif
    if (wake_detector_ == WakeDetector::kWakeNet) {
        afe_iface_->disable_wakenet(afe_data_);
    }
    if (codec_->input_reference()) {
        afe_iface_->disable_aec(afe_data_);
    }
    afe_iface_->print_pipeline(afe_data_);

    if (processing_task_stack_ == nullptr) {
        processing_task_stack_ = static_cast<StackType_t*>(
            heap_caps_malloc(kProcessingTaskStackSize, MALLOC_CAP_SPIRAM));
    }
    if (processing_task_buffer_ == nullptr) {
        processing_task_buffer_ =
            static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
    }
    if (processing_task_stack_ == nullptr || processing_task_buffer_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate AFE processing task memory");
        afe_iface_->destroy(afe_data_);
        afe_data_ = nullptr;
        afe_iface_ = nullptr;
        return false;
    }

    processing_task_ = xTaskCreateStatic(
        [](void* arg) {
            auto* engine = static_cast<AfeAudioEngine*>(arg);
            engine->ProcessingTask();
            vTaskDelete(nullptr);
        },
        "audio_afe", kProcessingTaskStackSize, this, 3, processing_task_stack_,
        processing_task_buffer_);
    if (processing_task_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create AFE processing task, internal free=%u largest=%u",
                 heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        afe_iface_->destroy(afe_data_);
        afe_data_ = nullptr;
        afe_iface_ = nullptr;
        return false;
    }

    const char* detector = wake_detector_ == WakeDetector::kWakeNet
                               ? "WakeNet"
                               : (wake_detector_ == WakeDetector::kMultiNet ? "MultiNet" : "none");
    ESP_LOGI(TAG, "Initialized FD AFE, detector: %s, NS: off, feed: %d, fetch: %d", detector,
             afe_iface_->get_feed_chunksize(afe_data_), afe_iface_->get_fetch_chunksize(afe_data_));
    ESP_LOGI(TAG, "After AFE create: free=%u min=%u largest=%u",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

#if CONFIG_SPUC_ASYNC_CAPTURE
    ESP_LOGI(TAG,
             "Async MMR: capacity=12 x 10ms queue_bytes=%u max_age_us=120000 worker_stack=4096 "
             "priority=3 core=0",
             unsigned(sizeof(audio_ingress::Queue)));
    input_buffer_.reserve(afe_iface_->get_feed_chunksize(afe_data_) * 3 + 480);
    if (!ingress_task_)
        ingress_task_ = xTaskCreateStaticPinnedToCore(
            [](void* p) { static_cast<AfeAudioEngine*>(p)->IngressTask(); }, "afe_ingress", 4096,
            this, 3, ingress_stack_, ingress_tcb_, 0);
    if (!ingress_task_)
        return false;

#endif
    return true;
}

void AfeAudioEngine::Feed(std::vector<int16_t>&& data) {
#if CONFIG_SPUC_ASYNC_CAPTURE
    Feed(std::move(data), codec_->GetLastInputMetadata());
#else
    FeedSynchronous(std::move(data));
#endif
}

void AfeAudioEngine::FeedSynchronous(std::vector<int16_t>&& data, uint32_t generation) {
    EventBits_t bits = xEventGroupGetBits(event_group_);
    if ((bits & kVoiceProcessingEnabled) && !kUseAfeForVoiceProcessing) {
        OutputRawAudio(data);
    }
    if (afe_data_ == nullptr || (bits & kAfeActive) == 0) {
        return;
    }

#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
    auto mutex_start = esp_timer_get_time();
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    scheduling_trace::Span input_lock_span(scheduling_trace::InputLock);
#endif
#if CONFIG_SPUC_DIAG_2K2
    const int64_t diag_lock_start = diag2k2::NowUs();
#endif
    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
#if CONFIG_SPUC_DIAG_2K2
    diag2k2::g.ingress_lock.Record(diag2k2::Clamp(diag2k2::NowUs() - diag_lock_start),
                                   diag_lock_start);
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    input_lock_span.End();
#endif
#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
    audio_trace::Record(audio_trace::AfeMutex, esp_timer_get_time() - mutex_start);
#endif

    if ((xEventGroupGetBits(event_group_) & kAfeActive) == 0) {
        return;
    }

#if CONFIG_SPUC_ASYNC_CAPTURE
    if (!IngressCurrent(generation))
        return;
#endif
    input_buffer_.insert(input_buffer_.end(), data.begin(), data.end());
    size_t chunk_size = afe_iface_->get_feed_chunksize(afe_data_) * codec_->input_channels();
    while (input_buffer_.size() >= chunk_size) {
        {
#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
            audio_trace::Span trace(audio_trace::AfeFeed);
#endif
#if CONFIG_SPUC_AFE_FETCH_GATE
            const auto feed_frames = afe_iface_->get_feed_chunksize(afe_data_);
            const auto fetch_frames = afe_iface_->get_fetch_chunksize(afe_data_);
            portENTER_CRITICAL(&ingress_lock_);
            fetch_gate_.Begin(feed_frames, fetch_frames);
            portEXIT_CRITICAL(&ingress_lock_);
            xTaskNotifyGive(processing_task_);
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
            scheduling_trace::Span feed_span(scheduling_trace::Feed);
#endif
#if CONFIG_SPUC_AFE_FETCH_CREDITS
#if CONFIG_SPUC_DIAG_2K2
            diag2k2::Op diag_feed(diag2k2::g.ingress_feed, true);
#endif
            const int fed = afe_iface_->feed(afe_data_, input_buffer_.data());
#if CONFIG_SPUC_DIAG_2K2
            diag_feed.End();
#endif
            if (credit_mode_) {
                // ESP-SR writes the processed block into its ring before feed() returns, so the
                // chunks are readable now; a rejected feed (<= 0, ring full) wrote nothing.
                // Credited while input_buffer_mutex_ is still held: ApplyPendingReset() only runs
                // reset_buffer() with that mutex, so a reset is either before this feed (its
                // data and credits are current) or after the credit (it clears both).
                portENTER_CRITICAL(&ingress_lock_);
                if (fed > 0)
                    fetch_credits_.OnFeedAccepted();
                else
                    fetch_credits_.OnFeedRejected();
                portEXIT_CRITICAL(&ingress_lock_);
                if (fed > 0)
                    WakeProcessing();
            }
#else
            afe_iface_->feed(afe_data_, input_buffer_.data());
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
            feed_span.End();
#endif
#if CONFIG_SPUC_AFE_FETCH_GATE
            portENTER_CRITICAL(&ingress_lock_);
            fetch_gate_.End();
            portEXIT_CRITICAL(&ingress_lock_);
            xTaskNotifyGive(processing_task_);
#endif
        }
        input_buffer_.erase(input_buffer_.begin(), input_buffer_.begin() + chunk_size);
    }
}

void AfeAudioEngine::EnableWakeWordDetection(bool enable) {
    if (!HasWakeWord()) {
        return;
    }

    // WakeNet enable/disable on the AFE instance is applied by ProcessingTask
    // (see ApplyAfeControls), driven by the kWakeWordEnabled bit.
    if (enable) {
        if (wake_detector_ == WakeDetector::kMultiNet) {
            custom_wake_word_->Start();
        }
        xEventGroupSetBits(event_group_, kWakeWordEnabled);
    } else {
        xEventGroupClearBits(event_group_, kWakeWordEnabled);
        if (wake_detector_ == WakeDetector::kMultiNet) {
            custom_wake_word_->Stop();
        }
    }
    UpdateActiveState();
}

void AfeAudioEngine::EnableVoiceProcessing(bool enable) {
    if (enable) {
        xEventGroupSetBits(event_group_, kVoiceProcessingEnabled);
    } else {
        xEventGroupClearBits(event_group_, kVoiceProcessingEnabled);
#if !CONFIG_SPUC_ASYNC_CAPTURE
        is_speaking_ = false;
#endif
    }
    UpdateActiveState();
}

void AfeAudioEngine::EnableDeviceAec(bool enable) {
    device_aec_enabled_.store(enable);
    if (enable && (codec_ == nullptr || !codec_->input_reference())) {
        ESP_LOGW(TAG, "Device AEC requires a playback reference channel");
    }
    UpdateAecState();
}

bool AfeAudioEngine::HasWakeWord() const { return wake_detector_ != WakeDetector::kNone; }

std::vector<std::string> AfeAudioEngine::GetWakeWords() const {
    return custom_wake_word_ ? custom_wake_word_->GetWakeWords() : wake_words_;
}

bool AfeAudioEngine::IsWakeWordDetectionEnabled() const {
    return event_group_ != nullptr && (xEventGroupGetBits(event_group_) & kWakeWordEnabled) != 0;
}

bool AfeAudioEngine::IsVoiceProcessingEnabled() const {
    return event_group_ != nullptr &&
           (xEventGroupGetBits(event_group_) & kVoiceProcessingEnabled) != 0;
}

size_t AfeAudioEngine::GetFeedSize() const {
    return afe_data_ == nullptr ? frame_samples_ : afe_iface_->get_feed_chunksize(afe_data_);
}

void AfeAudioEngine::OnWakeWordDetected(
    std::function<void(const std::string& wake_word)> callback) {
    wake_word_detected_callback_ = std::move(callback);
}

void AfeAudioEngine::OnOutput(std::function<void(std::vector<int16_t>&& data)> callback) {
    output_callback_ = std::move(callback);
}

void AfeAudioEngine::OnVadStateChange(std::function<void(bool speaking)> callback) {
    vad_state_change_callback_ = std::move(callback);
}

void AfeAudioEngine::UpdateActiveState() {
#if CONFIG_SPUC_ASYNC_CAPTURE
    ResetInputSession();
#endif

    EventBits_t bits = xEventGroupGetBits(event_group_);
    const bool afe_active =
        afe_data_ != nullptr && ((bits & kWakeWordEnabled) ||
                                 (kUseAfeForVoiceProcessing && (bits & kVoiceProcessingEnabled)));
#if CONFIG_SPUC_DIAG_2K2
    {
        const int64_t diag_now = diag2k2::NowUs();
        if (!afe_active) {
            diag2k2::g.afe_inactive_since.Request(diag_now);
        } else if (auto inactive = diag2k2::g.afe_inactive_since.Served(diag_now); inactive >= 0) {
            diag2k2::g.afe_inactive.Record(diag2k2::Clamp(inactive), diag_now - inactive);
        }
    }
#endif
    if (afe_active) {
        xEventGroupSetBits(event_group_, kAfeActive);
    } else {
        xEventGroupClearBits(event_group_, kAfeActive);
        control_generation_.fetch_add(1);

#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
        auto mutex_start = esp_timer_get_time();
#endif
#if !CONFIG_SPUC_ASYNC_CAPTURE
        std::lock_guard<std::mutex> lock(input_buffer_mutex_);
#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
        audio_trace::Record(audio_trace::AfeMutex, esp_timer_get_time() - mutex_start);
#endif

        input_buffer_.clear();
#endif
        if (afe_data_ != nullptr) {
            // Don't call reset_buffer() here: this runs in the main task while
            // ProcessingTask may be inside fetch_with_delay() on the same AFE
            // instance, and a concurrent reset corrupts the ring buffer state.
            // Defer the reset to ProcessingTask, which owns the fetch side.
            reset_pending_ = true;
#if CONFIG_SPUC_DIAG_2K2
            diag2k2::g.reset_request.Request(diag2k2::NowUs());
#endif
        }
    }
    if ((bits & kVoiceProcessingEnabled) == 0) {
        // output_buffer_ is owned by the task that produces output frames,
        // so let that task clear it instead of racing with it here.
        output_reset_pending_ = true;
    }
    afe_control_dirty_ = true;
#if CONFIG_SPUC_DIAG_2K2
    diag2k2::g.controls_request.Request(diag2k2::NowUs());
#endif
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    WakeProcessing();
#endif
}

void AfeAudioEngine::UpdateAecState() {
    if (afe_data_ == nullptr || codec_ == nullptr || !codec_->input_reference()) {
        return;
    }
    afe_control_dirty_ = true;
#if CONFIG_SPUC_DIAG_2K2
    diag2k2::g.controls_request.Request(diag2k2::NowUs());
#endif
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    WakeProcessing();
#endif
}

void AfeAudioEngine::ApplyAfeControls() {
#if CONFIG_SPUC_ASYNC_CAPTURE
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    scheduling_trace::Span control_lock_span(scheduling_trace::InputLock);
#endif
    std::unique_lock<std::mutex> control_lock(input_buffer_mutex_, std::try_to_lock);
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    control_lock_span.End();
    scheduling_trace::Record(scheduling_trace::InputLock, control_lock.owns_lock(), 0, 2);
#endif
    if (!control_lock.owns_lock()) {
        afe_control_dirty_ = true;
#if CONFIG_SPUC_DIAG_2K2
        diag2k2::g.controls_busy.Hit(diag2k2::NowUs());
#endif
        return;
    }
#endif
#if CONFIG_SPUC_DIAG_2K2
    diag2k2::Op diag_controls(diag2k2::g.controls, true);
#endif
#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
    audio_trace::Span trace(audio_trace::AfeControl);
#endif

#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    scheduling_trace::Span control_span(scheduling_trace::Control);
#endif
    EventBits_t bits = xEventGroupGetBits(event_group_);
    if (wake_detector_ == WakeDetector::kWakeNet) {
        if (bits & kWakeWordEnabled) {
            afe_iface_->enable_wakenet(afe_data_);
        } else {
            afe_iface_->disable_wakenet(afe_data_);
        }
    }
    if (codec_->input_reference()) {
        const bool enable_aec = (bits & kWakeWordEnabled) ||
                                (device_aec_enabled_.load() && (bits & kVoiceProcessingEnabled));
        if (enable_aec) {
            afe_iface_->enable_aec(afe_data_);
        } else {
            afe_iface_->disable_aec(afe_data_);
        }
    }
#if CONFIG_SPUC_DIAG_2K2
    diag_controls.End();
    const int64_t diag_now = diag2k2::NowUs();
    if (auto latency = diag2k2::g.controls_request.Served(diag_now); latency >= 0)
        diag2k2::g.controls_latency.Record(diag2k2::Clamp(latency), diag_now - latency);
#endif
}

void AfeAudioEngine::ApplyPendingReset() {
#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
    audio_trace::Span trace(audio_trace::AfeReset);
#endif

#if CONFIG_SPUC_ASYNC_CAPTURE
    if (!reset_pending_.load())
        return;
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    scheduling_trace::Span reset_lock_span(scheduling_trace::InputLock);
#endif
    std::unique_lock<std::mutex> reset_lock(input_buffer_mutex_, std::try_to_lock);
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    reset_lock_span.End();
    scheduling_trace::Record(scheduling_trace::InputLock, reset_lock.owns_lock(), 0, 2);
#endif
    if (!reset_lock.owns_lock()) {
#if CONFIG_SPUC_DIAG_2K2
        diag2k2::g.reset_busy.Hit(diag2k2::NowUs());
#endif
#if CONFIG_SPUC_DIAG_2K6
        diag2k6::AfeBusy();
#endif
        return;  // Keep fetching to unblock an in-flight feed.
    }
#endif
    if (!reset_pending_.exchange(false)) {
        return;
    }
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
    // Read after the exchange: every request with an epoch <= target was made before this
    // reset started (see audio/afe_reset_epoch.h); later ones set reset_pending_ again.
    const uint32_t reset_target = reset_epochs_.Requested();
#endif
    // Discard audio recorded before (re)activation. Holding input_buffer_mutex_
    // serializes the reset against Feed(); fetch/reset both run in this task.

#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
    auto mutex_start = esp_timer_get_time();
#endif
#if !CONFIG_SPUC_ASYNC_CAPTURE
    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
#endif
#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
    audio_trace::Record(audio_trace::AfeMutex, esp_timer_get_time() - mutex_start);
#endif

    input_buffer_.clear();
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    scheduling_trace::Span reset_span(scheduling_trace::Reset);
#endif
#if CONFIG_SPUC_DIAG_2K2
    diag2k2::Op diag_reset(diag2k2::g.reset, true);
#endif
    afe_iface_->reset_buffer(afe_data_);
#if CONFIG_SPUC_DIAG_2K2
    diag_reset.End();
#endif
#if CONFIG_SPUC_SHADOW_GATE
    // A served reset (session change or P4 episode) is an audio discontinuity for the shadow gate.
    if (auto* sg = shadowgate::g_engine.load(std::memory_order_acquire))
        sg->OnAfeReset(esp_timer_get_time());
#endif
#if CONFIG_SPUC_TURN_DIAG
    if (auto* td = turndiag::Get())
        td->OnAfeReset(esp_timer_get_time());  // counted in the AFE bin, audio_afe task
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    reset_span.End();
#endif
#if CONFIG_SPUC_AFE_FETCH_GATE
    portENTER_CRITICAL(&ingress_lock_);
    fetch_gate_.Reset();
    portEXIT_CRITICAL(&ingress_lock_);
#endif
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    // reset_buffer() discarded everything produced so far: nothing is expected any more.
    portENTER_CRITICAL(&ingress_lock_);
    fetch_credits_.Reset();
    portEXIT_CRITICAL(&ingress_lock_);
#endif
#if CONFIG_SPUC_DIAG_2K2
    {
        const int64_t diag_now = diag2k2::NowUs();
        if (auto latency = diag2k2::g.reset_request.Served(diag_now); latency >= 0) {
            diag2k2::g.reset_latency.Record(diag2k2::Clamp(latency), diag_now - latency);
#if CONFIG_SPUC_DIAG_2K6
            diag2k6::AfeServed(latency);
#endif
        }
    }
#endif
#if CONFIG_SPUC_ASYNC_CAPTURE
    is_speaking_ = false;
#endif
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
    reset_epochs_.MarkServed(reset_target);  // input staging, ring and credits are all clear
    audio_ingress::g_recovery.resets_served.store(reset_epochs_.ServedEpoch(),
                                                  std::memory_order_relaxed);
#endif
#if CONFIG_SPUC_AFE_RECOVERY_NOTIFY
    xEventGroupSetBits(event_group_, kIngressWake);
#endif
}

void AfeAudioEngine::ProcessingTask() {
    while (true) {
#if CONFIG_SPUC_AFE_FETCH_GATE
        if (ingress_stop_.load() && (!ingress_task_ || ingress_exited_.load())) {
            processing_exited_ = true;
            vTaskSuspend(nullptr);
            return;
        }
#endif
#if CONFIG_SPUC_DIAG_2K6
        diag2k6::AfeMark(diag2k6::kAfeActiveWaitEnter);
#endif
        xEventGroupWaitBits(event_group_, kAfeActive, pdFALSE, pdTRUE,
#if CONFIG_SPUC_AFE_FETCH_GATE
                            pdMS_TO_TICKS(20)
#else
                            portMAX_DELAY
#endif
        );
#if CONFIG_SPUC_DIAG_2K6
        diag2k6::AfeLoop();
#endif
        ApplyPendingReset();
#if CONFIG_SPUC_AFE_FETCH_GATE
        // Even after deactivation, drain an in-flight feed before reset/shutdown.
        portENTER_CRITICAL(&ingress_lock_);
        bool draining = fetch_gate_.InFlight();
        portEXIT_CRITICAL(&ingress_lock_);
        if (!draining && (xEventGroupGetBits(event_group_) & kAfeActive) == 0)
            continue;
#else
        if ((xEventGroupGetBits(event_group_) & kAfeActive) == 0)
            continue;
#endif
        if (afe_control_dirty_.exchange(false)) {
            // WakeNet/AEC toggles are not safe against a concurrent fetch,
            // so they are applied here, in the task that owns the fetch side.
            ApplyAfeControls();
#if CONFIG_SPUC_AFE_RECOVERY_NOTIFY
            xEventGroupSetBits(event_group_, kIngressWake);  // the ingress may wait on controls
#endif
        }
#if CONFIG_SPUC_AFE_FETCH_GATE
        portENTER_CRITICAL(&ingress_lock_);
        bool fetch_due = fetch_gate_.Take();
        portEXIT_CRITICAL(&ingress_lock_);
        if (!fetch_due) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            continue;
        }
#endif
#if CONFIG_SPUC_AFE_FETCH_CREDITS
        unsigned outstanding = 0;
        if (credit_mode_) {
            portENTER_CRITICAL(&ingress_lock_);
            outstanding = fetch_credits_.BeginFetchIfExpected();
            portEXIT_CRITICAL(&ingress_lock_);
            if (outstanding == 0) {
                // Nothing is readable: do not call the AFE. Sleep until a feed is accepted or a
                // reset/control request needs this task; retry quickly if a deferred
                // reset/control could not take the input lock. No lock is held while waiting.
                const bool work_pending = reset_pending_.load() || afe_control_dirty_.load();
#if CONFIG_SPUC_DIAG_2K6
                diag2k6::AfeMark(diag2k6::kAfeCreditWaitEnter);
#endif
                xEventGroupWaitBits(event_group_, kFetchWake, pdTRUE, pdFALSE,
                                    pdMS_TO_TICKS(work_pending ? kPendingWorkWaitMs : kIdleWaitMs));
#if CONFIG_SPUC_DIAG_2K6
                diag2k6::AfeMark(diag2k6::kAfeCreditWaitExit);
#endif
                continue;
            }
        }
#endif
        const uint32_t generation = control_generation_.load();

#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
        auto fetch_start = esp_timer_get_time();
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
        scheduling_trace::Span fetch_span(scheduling_trace::Fetch);
#endif
#if CONFIG_SPUC_DIAG_2K2
        diag2k2::Op diag_fetch(diag2k2::g.fetch, true);
#endif
#if CONFIG_SPUC_DIAG_2K6
        diag2k6::AfeMark(diag2k6::kAfeFetchEnter);
#endif
        auto* result = afe_iface_->fetch_with_delay(afe_data_,
#if CONFIG_SPUC_AFE_FETCH_GATE
                                                    pdMS_TO_TICKS(100)
#elif CONFIG_SPUC_AFE_FETCH_CREDITS
                                                    pdMS_TO_TICKS(kCreditFetchTimeoutMs)
#elif CONFIG_SPUC_ASYNC_CAPTURE
                                                    pdMS_TO_TICKS(20)
#else
                                                    portMAX_DELAY
#endif
        );
#if CONFIG_SPUC_DIAG_2K2
        diag_fetch.End();
#endif
#if CONFIG_SPUC_DIAG_2K6
        diag2k6::AfeMark(diag2k6::kAfeFetchExit);
#endif
#if CONFIG_SPUC_AFE_FETCH_CREDITS
        if (credit_mode_) {
            // ret_value decides; data_size is set by ESP-SR even when the read failed.
            const auto outcome = result == nullptr ? audio_ingress::FetchCredits::Outcome::Error
                                 : result->ret_value == ESP_FAIL
                                     ? audio_ingress::FetchCredits::Outcome::Timeout
                                     : audio_ingress::FetchCredits::Outcome::Data;
            portENTER_CRITICAL(&ingress_lock_);
            const auto verdict = fetch_credits_.OnOutcome(outcome, outstanding);
            const bool warn = verdict != audio_ingress::FetchCredits::Verdict::None &&
                              fetch_warning_limit_.Allow(esp_timer_get_time());
            audio_ingress::FetchCredits::Counters counters;
            if (warn) {
                ++ingress_->diagnostics.fetch_warnings;
                counters = fetch_credits_.counters();
            }
            portEXIT_CRITICAL(&ingress_lock_);
            if (warn) {
                // Exceptional only: with exact accounting every credited fetch has data. The
                // outstanding credits were dropped, so this cannot repeat until new feeds.
                ESP_LOGW(TAG,
                         "AFE fetch without data: credits invalidated=%lu timeouts=%lu errors=%lu",
                         static_cast<unsigned long>(counters.invalidated),
                         static_cast<unsigned long>(counters.timeouts),
                         static_cast<unsigned long>(counters.errors));
            }
        }
#endif

#if CONFIG_SPUC_SCHED_DIAGNOSTICS
        fetch_span.End();
#endif
#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
        audio_trace::Record(audio_trace::AfeFetch, esp_timer_get_time() - fetch_start);
#endif
        if (
#if CONFIG_SPUC_ASYNC_CAPTURE
            reset_pending_.load() ||
#endif
            generation != control_generation_.load() ||
            (xEventGroupGetBits(event_group_) & kAfeActive) == 0) {
            // A disable/re-enable may make an old blocked fetch return after the
            // AFE is active again. Reset immediately and never process that frame.
#if CONFIG_SPUC_AFE_FETCH_CREDITS
            if (credit_mode_ && result != nullptr && result->ret_value != ESP_FAIL) {
                portENTER_CRITICAL(&ingress_lock_);
                fetch_credits_.OnStale();
                portEXIT_CRITICAL(&ingress_lock_);
            }
#endif
            ApplyPendingReset();
            continue;
        }
        if (result == nullptr || result->ret_value == ESP_FAIL) {
#if CONFIG_SPUC_ASYNC_CAPTURE
            portENTER_CRITICAL(&ingress_lock_);
            ++ingress_->diagnostics.fetch_waits;
            portEXIT_CRITICAL(&ingress_lock_);
#else
            if (result != nullptr) {
                ESP_LOGW(TAG, "AFE fetch failed: %d", result->ret_value);
            }
#endif
            continue;
        }

        EventBits_t bits = xEventGroupGetBits(event_group_);
        if (bits & kWakeWordEnabled) {
            HandleWakeWordResult(result);
        }
        if (kUseAfeForVoiceProcessing && (bits & kVoiceProcessingEnabled)) {
#if CONFIG_SPUC_DIAG_2K2
            diag2k2::Op diag_voice(diag2k2::g.voice, true);
#endif
            HandleVoiceResult(result);
        }
    }
}

void AfeAudioEngine::HandleWakeWordResult(const afe_fetch_result_t* result) {
    if (wake_detector_ == WakeDetector::kMultiNet) {
        custom_wake_word_->FeedMono(result->data, result->data_size / sizeof(int16_t));
        return;
    }

#if CONFIG_SEND_WAKE_WORD_DATA
    wake_word_audio_cache_.Store(result->data, result->data_size / sizeof(int16_t));
#endif
    if (result->wakeup_state != WAKENET_DETECTED) {
        return;
    }

    int model_index = result->wakenet_model_index - 1;
    if (model_index < 0 || model_index >= static_cast<int>(wake_words_.size())) {
        ESP_LOGE(TAG, "Invalid WakeNet model index: %d", result->wakenet_model_index);
        return;
    }

    last_detected_wake_word_ = wake_words_[model_index];
    xEventGroupClearBits(event_group_, kWakeWordEnabled);
    // UpdateActiveState marks the AFE controls dirty; the next loop iteration
    // of ProcessingTask disables WakeNet via ApplyAfeControls.
    UpdateActiveState();
    if (wake_word_detected_callback_) {
        wake_word_detected_callback_(last_detected_wake_word_);
    }
}

void AfeAudioEngine::HandleVoiceResult(const afe_fetch_result_t* result) {
    if (output_reset_pending_.exchange(false)) {
        output_buffer_.clear();
#if CONFIG_SPUC_SHADOW_GATE
        if (auto* sg = shadowgate::g_engine.load(std::memory_order_acquire))
            sg->OnOutputReset();  // frame boundaries restart with the real output buffer
#endif
    }
#if CONFIG_SPUC_BARGEIN_DIAG
    {
        // Raw AFE VAD transitions (independent of is_speaking_), audio_afe task only.
        static int bargein_vad = -1;
        if (int(result->vad_state) != bargein_vad) {
            bargein_vad = int(result->vad_state);
            bargein::RecordEvent(esp_timer_get_time(), bargein::kVad, uint16_t(bargein_vad));
        }
        // r3: energy of the AFE output and documented scalar fields; read only. raw_data is
        // not dereferenced (size, layout and stage undocumented).
        const int64_t bargein_start = esp_timer_get_time();
        bargein::OnFetch(bargein_start, result->data,
                         result->data_size > 0 ? size_t(result->data_size) / sizeof(int16_t) : 0,
                         result->trigger_channel_id, result->data_volume,
                         result->raw_data != nullptr, result->raw_data_channels,
                         int(result->vad_state));
        auto& g = bargein::g_counters;
        bargein::RecordCostSingle(g.fetch_hook_max_us, g.fetch_hook_sum_us, g.fetch_hook_n,
                                  uint32_t(esp_timer_get_time() - bargein_start));
    }
#endif
    if (vad_state_change_callback_) {
        if (result->vad_state == VAD_SPEECH && !is_speaking_) {
            is_speaking_ = true;
            vad_state_change_callback_(true);
        } else if (result->vad_state == VAD_SILENCE && is_speaking_) {
            is_speaking_ = false;
            vad_state_change_callback_(false);
        }
    }
    if (!output_callback_) {
        return;
    }

    size_t samples = result->data_size / sizeof(int16_t);
    output_buffer_.insert(output_buffer_.end(), result->data, result->data + samples);
    while (output_buffer_.size() >= static_cast<size_t>(frame_samples_)) {
        if (output_buffer_.size() == static_cast<size_t>(frame_samples_)) {
            output_callback_(std::move(output_buffer_));
            output_buffer_.clear();
            output_buffer_.reserve(frame_samples_);
        } else {
            output_callback_(std::vector<int16_t>(output_buffer_.begin(),
                                                  output_buffer_.begin() + frame_samples_));
            output_buffer_.erase(output_buffer_.begin(), output_buffer_.begin() + frame_samples_);
        }
    }
#if CONFIG_SPUC_SHADOW_GATE
    // Observation only, after the frames were handed to the encoder: same VAD and sample count
    // as the uplink stream. audio_afe task only.
    if (auto* sg = shadowgate::g_engine.load(std::memory_order_acquire)) {
        const int64_t sg_start = esp_timer_get_time();
        sg->OnChunk(sg_start, uint32_t(samples), result->vad_state == VAD_SPEECH);
        sg->RecordCost(uint32_t(esp_timer_get_time() - sg_start));
    }
#endif
#if CONFIG_SPUC_TURN_DIAG
    // Observation only, after the frames were handed to the encoder: energy of the AFE output
    // (read, never kept) and the local VAD per 100 ms bin. audio_afe task only.
    if (auto* td = turndiag::Get()) {
        const int64_t td_start = esp_timer_get_time();
        td->OnAfeOutput(td_start, result->data, samples, result->vad_state == VAD_SPEECH);
        td->afe_cost.Record(uint32_t(esp_timer_get_time() - td_start));
    }
#endif
}

void AfeAudioEngine::OutputRawAudio(const std::vector<int16_t>& data) {
    if (!output_callback_ || codec_ == nullptr) {
        return;
    }
    if (output_reset_pending_.exchange(false)) {
        output_buffer_.clear();
    }
    const size_t channels = codec_->input_channels();
    if (channels <= 1) {
        output_buffer_.insert(output_buffer_.end(), data.begin(), data.end());
    } else {
        for (size_t i = 0; i < data.size(); i += channels) {
            output_buffer_.push_back(data[i]);
        }
    }
    while (output_buffer_.size() >= static_cast<size_t>(frame_samples_)) {
        output_callback_(
            std::vector<int16_t>(output_buffer_.begin(), output_buffer_.begin() + frame_samples_));
        output_buffer_.erase(output_buffer_.begin(), output_buffer_.begin() + frame_samples_);
    }
}

void AfeAudioEngine::EncodeWakeWordData() {
    if (wake_detector_ == WakeDetector::kMultiNet) {
        custom_wake_word_->EncodeWakeWordData();
        return;
    }
    if (wake_detector_ != WakeDetector::kWakeNet) {
        return;
    }

    const size_t stack_size = 4096 * 6;
    wake_word_opus_.clear();
    if (wake_word_encode_task_stack_ == nullptr) {
        wake_word_encode_task_stack_ =
            static_cast<StackType_t*>(heap_caps_malloc(stack_size, MALLOC_CAP_SPIRAM));
        assert(wake_word_encode_task_stack_ != nullptr);
    }
    if (wake_word_encode_task_buffer_ == nullptr) {
        wake_word_encode_task_buffer_ =
            static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
        assert(wake_word_encode_task_buffer_ != nullptr);
    }

    wake_word_encode_task_ = xTaskCreateStatic(
        [](void* arg) {
            auto* engine = static_cast<AfeAudioEngine*>(arg);
            auto start_time = esp_timer_get_time();
            esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
            void* encoder_handle = nullptr;
            auto ret =
                esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t), &encoder_handle);
            if (encoder_handle == nullptr) {
                ESP_LOGE(TAG, "Failed to create wake-word encoder: %d", ret);
                engine->wake_word_audio_cache_.Clear();
                {
                    std::lock_guard<std::mutex> lock(engine->wake_word_mutex_);
                    engine->wake_word_opus_.emplace_back();
                    engine->wake_word_cv_.notify_all();
                }
                vTaskDelete(nullptr);
                return;
            }

            int frame_size = 0;
            int outbuf_size = 0;
            esp_opus_enc_get_frame_size(encoder_handle, &frame_size, &outbuf_size);
            frame_size /= sizeof(int16_t);
            int packets = 0;
            std::vector<int16_t> input(frame_size);
            esp_audio_enc_in_frame_t in = {};
            esp_audio_enc_out_frame_t out = {};

            const size_t cached_samples = engine->wake_word_audio_cache_.Size();
            for (size_t offset = 0; offset + static_cast<size_t>(frame_size) <= cached_samples;
                 offset += frame_size) {
                if (engine->wake_word_audio_cache_.Read(offset, input.data(), frame_size) !=
                    static_cast<size_t>(frame_size)) {
                    break;
                }
                std::vector<uint8_t> opus_buf(outbuf_size);
                in.buffer = reinterpret_cast<uint8_t*>(input.data());
                in.len = frame_size * sizeof(int16_t);
                out.buffer = opus_buf.data();
                out.len = outbuf_size;
                out.encoded_bytes = 0;
                ret = esp_opus_enc_process(encoder_handle, &in, &out);
                if (ret == ESP_AUDIO_ERR_OK) {
                    std::lock_guard<std::mutex> lock(engine->wake_word_mutex_);
                    engine->wake_word_opus_.emplace_back(opus_buf.data(),
                                                         opus_buf.data() + out.encoded_bytes);
                    engine->wake_word_cv_.notify_all();
                    ++packets;
                } else {
                    ESP_LOGE(TAG, "Failed to encode wake-word audio: %d", ret);
                }
            }

            engine->wake_word_audio_cache_.Clear();
            esp_opus_enc_close(encoder_handle);
            ESP_LOGI(TAG, "Encoded wake word into %d packets in %ld ms", packets,
                     static_cast<long>((esp_timer_get_time() - start_time) / 1000));
            {
                std::lock_guard<std::mutex> lock(engine->wake_word_mutex_);
                engine->wake_word_opus_.emplace_back();
                engine->wake_word_cv_.notify_all();
            }
            vTaskDelete(nullptr);
        },
        "encode_wake_word", stack_size, this, 2, wake_word_encode_task_stack_,
        wake_word_encode_task_buffer_);
}

bool AfeAudioEngine::GetWakeWordOpus(std::vector<uint8_t>& opus) {
    if (wake_detector_ == WakeDetector::kMultiNet) {
        return custom_wake_word_->GetWakeWordOpus(opus);
    }
    if (wake_detector_ != WakeDetector::kWakeNet) {
        return false;
    }
    std::unique_lock<std::mutex> lock(wake_word_mutex_);
    wake_word_cv_.wait(lock, [this]() { return !wake_word_opus_.empty(); });
    opus.swap(wake_word_opus_.front());
    wake_word_opus_.pop_front();
    return !opus.empty();
}

#if CONFIG_SPUC_ASYNC_CAPTURE
void AfeAudioEngine::Feed(std::vector<int16_t>&& data, AudioInputMetadata metadata) {
    if (!ingress_ || (xEventGroupGetBits(event_group_) & kAfeActive) == 0)
        return;
    portENTER_CRITICAL(&ingress_lock_);
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    auto before = ingress_->Snapshot();
#endif
#if CONFIG_SPUC_DIAG_2K2
    const uint32_t diag_dropped_before = ingress_->diagnostics.dropped;
#endif
    bool accepted = ingress_->Push(data.data(), data.size(), metadata, esp_timer_get_time());
#if CONFIG_SPUC_DIAG_2K2
    const uint32_t diag_dropped = ingress_->diagnostics.dropped - diag_dropped_before;
    const uint32_t diag_depth = ingress_->Snapshot().depth;
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    auto after = ingress_->Snapshot();
    auto queue_generation = ingress_->Generation();
    auto lost_metadata = ingress_->last_dropped;
    auto lost_generation = ingress_->last_dropped_generation;
#endif
    portEXIT_CRITICAL(&ingress_lock_);
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    scheduling_trace::Record(scheduling_trace::MmrPush, after.depth, accepted,
                             after.dropped - before.dropped, metadata.sequence, queue_generation,
                             metadata.end_us);
    scheduling_trace::Record(scheduling_trace::MmrCounters, after.dropped, after.expired,
                             after.rejected, metadata.sequence, queue_generation, metadata.end_us);
    scheduling_trace::Record(scheduling_trace::MmrQueue, after.flushed, after.depth, after.high_water,
                             metadata.sequence, queue_generation, metadata.end_us);
    if (after.dropped != before.dropped) {
        scheduling_trace::Record(scheduling_trace::MmrLost, after.dropped, 0, 0,
                                 lost_metadata.sequence, lost_generation, lost_metadata.end_us);
    }
    if (after.dropped != before.dropped || after.expired != before.expired)
        scheduling_trace::Trigger(1);
#endif
#if CONFIG_SPUC_DIAG_2K2
    {
        const int64_t diag_now = diag2k2::NowUs();
        if (diag_dropped)
            diag2k2::g.mmr_drop.Hit(diag_now, diag_dropped);
        diag2k2::g.mmr_depth.Record(diag_depth, diag_now);
    }
#endif
#if CONFIG_SPUC_DIAG_2K6
    if (diag_dropped)  // rare drop path only (DIAG_2K6 depends on DIAG_2K2)
        diag2k6::MmrDrop(diag_dropped, diag_depth);
#endif
    if (accepted)
        xTaskNotifyGive(ingress_task_);
}
#if CONFIG_SPUC_AFE_FETCH_CREDITS
void AfeAudioEngine::WakeProcessing() {
    if (event_group_ != nullptr) {
        xEventGroupSetBits(event_group_, kFetchWake);
    }
}
#endif
void AfeAudioEngine::ResetInputSession() {
    if (!ingress_)
        return;
    portENTER_CRITICAL(&ingress_lock_);
    ingress_->Reset(esp_timer_get_time());
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    auto reset_diag = ingress_->Snapshot();
    auto reset_generation = ingress_->Generation();
#endif
    portEXIT_CRITICAL(&ingress_lock_);
    control_generation_.fetch_add(1);
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    scheduling_trace::Record(scheduling_trace::ResetRequest, control_generation_.load(),
                             reset_diag.flushed, reset_diag.depth, 0, reset_generation);
#endif
#if CONFIG_SPUC_TX_TRACE
    stream_trace::Record(stream_trace::InputGeneration, control_generation_.load());
#endif
    reset_pending_ = true;
#if CONFIG_SPUC_DIAG_2K2
    diag2k2::g.reset_request.Request(diag2k2::NowUs());
#endif
#if CONFIG_SPUC_DIAG_2K6
    diag2k6::AfeRequest();
#endif
    output_reset_pending_ = true;
    if (ingress_task_)
        xTaskNotifyGive(ingress_task_);
#if CONFIG_SPUC_AFE_RECOVERY_NOTIFY
    xEventGroupSetBits(event_group_, kIngressWake);  // a held block became non-current
#endif
#if CONFIG_SPUC_AFE_FETCH_GATE
    if (processing_task_)
        xTaskNotifyGive(processing_task_);
#endif
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    WakeProcessing();
#endif
}
bool AfeAudioEngine::IngressCurrent(uint32_t generation) {
    portENTER_CRITICAL(&ingress_lock_);
    bool current = ingress_->Current(generation);
    portEXIT_CRITICAL(&ingress_lock_);
    return current;
}
AudioIngressDiagnostics AfeAudioEngine::GetInputDiagnostics() {
    if (!ingress_)
        return {};
    portENTER_CRITICAL(&ingress_lock_);
    auto result = ingress_->Snapshot();
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    const auto& fetch = fetch_credits_.counters();
    result.fetch_feeds = fetch.feeds;
    result.fetch_rejects = fetch.rejects;
    result.fetch_attempts = fetch.attempts;
    result.fetch_results = fetch.results;
    result.fetch_timeouts = fetch.timeouts;
    result.fetch_errors = fetch.errors;
    result.fetch_stale = fetch.stale;
    result.fetch_invalidated = fetch.invalidated;
#endif
    portEXIT_CRITICAL(&ingress_lock_);
    return result;
}
void AfeAudioEngine::IngressTask() {
    // One allocation at task startup, reused for every MMR block.
    std::vector<int16_t> data(audio_ingress::Queue::kValues);
    audio_ingress::Queue::Block block;
    AudioInputMetadata previous{};
    uint32_t previous_generation = 0;
#if CONFIG_SPUC_DIAG_2K2
    int64_t diag_last_feed = 0;
#endif
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
    // P4 E: open discontinuity episode (one reset, confirmed by epoch, then a new PCM span).
    bool episode_open = false;
    uint32_t episode_epoch = 0;
    int64_t episode_start_us = 0;
#endif
    while (!ingress_stop_.load()) {
        portENTER_CRITICAL(&ingress_lock_);
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
        auto expired_before = ingress_->diagnostics.expired;
#endif
        bool available = ingress_->Pop(block, esp_timer_get_time());
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
        auto expired_after = ingress_->diagnostics.expired;
#endif
        portEXIT_CRITICAL(&ingress_lock_);
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
        if (expired_after != expired_before) {
            scheduling_trace::Record(scheduling_trace::MmrCounters, 0, expired_after, 2);
            scheduling_trace::Trigger(1);
        }
#endif
        if (!available) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            continue;
        }
#if CONFIG_SPUC_DIAG_2K2
        diag2k2::g.ingress_age.Record(diag2k2::Clamp(diag2k2::NowUs() - block.metadata.end_us),
                                      block.metadata.end_us);
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
        scheduling_trace::Context(block.metadata.sequence, block.generation, block.metadata.end_us);
        scheduling_trace::Record(scheduling_trace::MmrPop, 0, reset_pending_.load(),
                                 afe_control_dirty_.load(), block.metadata.sequence,
                                 block.generation);
        scheduling_trace::Span held_span(scheduling_trace::MmrHeld);
#endif
        if (!IngressCurrent(block.generation))
            continue;
        bool gap = previous.valid && previous_generation == block.generation &&
                   (block.metadata.sequence != previous.sequence + 1 ||
                    block.metadata.end_us <= previous.end_us ||
                    block.metadata.end_us - previous.end_us > 20000);
        if (gap) {
            portENTER_CRITICAL(&ingress_lock_);
            ++ingress_->diagnostics.discontinuities;
            portEXIT_CRITICAL(&ingress_lock_);
            control_generation_.fetch_add(1);
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
            // One reset per episode. The request gets an epoch (before reset_pending_ is set,
            // see audio/afe_reset_epoch.h) and no block is admitted until a reset covering it is
            // confirmed. `previous` is cleared: blocks given up while the episode is open
            // (expired, purged, timed out) cannot open another one, and the first admitted
            // block starts the new span. ApplyPendingReset() clears the pre-gap staging.
            episode_epoch = reset_epochs_.Request();
            audio_ingress::g_recovery.episodes.fetch_add(1, std::memory_order_relaxed);
#if CONFIG_SPUC_BARGEIN_DIAG
            bargein::RecordEvent(esp_timer_get_time(), bargein::kP4Open, 0, episode_epoch);
#endif
            audio_ingress::g_recovery.resets_requested.store(episode_epoch,
                                                             std::memory_order_relaxed);
            episode_open = true;
            episode_start_us = esp_timer_get_time();
            previous = {};
#endif
            reset_pending_ = true;
#if CONFIG_SPUC_DIAG_2K2
            diag2k2::g.reset_request.Request(diag2k2::NowUs());
#endif
            output_reset_pending_ = true;
#if CONFIG_SPUC_AFE_FETCH_CREDITS
            WakeProcessing();
#endif
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE && CONFIG_SPUC_AFE_RECOVERY_PURGE_MS > 0
            {
                // P4 P: resume from recent audio. Queued blocks older than the purge age are
                // given up (counted as purged), the held one too; Pop() then returns a recent
                // block that waits for the confirmation like any other.
                constexpr int64_t kPurgeUs = int64_t(CONFIG_SPUC_AFE_RECOVERY_PURGE_MS) * 1000;
                const int64_t now = esp_timer_get_time();
                const bool stale = now - block.metadata.end_us > kPurgeUs;
                portENTER_CRITICAL(&ingress_lock_);
                const uint32_t purged = ingress_->Purge(now, kPurgeUs) + (stale ? 1 : 0);
                portEXIT_CRITICAL(&ingress_lock_);
                audio_ingress::g_recovery.purged.fetch_add(purged, std::memory_order_relaxed);
                if (stale)
                    continue;
            }
#endif
        }
        // Fetch owns reset_buffer. Never wait from the capture task. Fetch uses
        // a bounded wait and try_lock so an in-flight feed cannot deadlock reset.
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
        scheduling_trace::Span controls_wait_span(scheduling_trace::ControlWait);
#endif
#if CONFIG_SPUC_DIAG_2K2
        int64_t diag_wait_start = 0;
        uint32_t diag_wait_reason = 0;
#endif
#if CONFIG_SPUC_DIAG_2K6
        bool diag6_waiting = false;  // only while a reset/control is pending
#endif
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE && CONFIG_SPUC_AFE_RECOVERY_TIMEOUT_MS > 0
        constexpr int64_t kWaitBoundUs = int64_t(CONFIG_SPUC_AFE_RECOVERY_TIMEOUT_MS) * 1000;
        const int64_t wait_start_us = esp_timer_get_time();
        bool wait_timed_out = false;
#endif
        while ((reset_pending_.load() || afe_control_dirty_.load()) && !ingress_stop_.load() &&
               IngressCurrent(block.generation)) {
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE && CONFIG_SPUC_AFE_RECOVERY_TIMEOUT_MS > 0
            // P4 T: bounded wait. The held block is given up, never fed; the episode (if any)
            // stays open, so nothing is admitted until audio_afe confirms the reset.
            if (esp_timer_get_time() - wait_start_us > kWaitBoundUs) {
                wait_timed_out = true;
                break;
            }
#endif
#if CONFIG_SPUC_DIAG_2K2
            if (diag_wait_start == 0)
                diag_wait_start = diag2k2::NowUs();
            diag_wait_reason |=
                (reset_pending_.load() ? 1u : 0u) | (afe_control_dirty_.load() ? 2u : 0u);
#endif
#if CONFIG_SPUC_DIAG_2K6
            if (!diag6_waiting) {
                diag6_waiting = true;
                diag2k6::IngressWait(true);
            }
#endif
#if CONFIG_SPUC_AFE_RECOVERY_NOTIFY
            // P4 W: woken by audio_afe as soon as it served the reset / applied the controls.
            // The bit is only a hint (cleared on exit, the predicate is re-checked); the 1-tick
            // timeout bounds a lost wake-up to the legacy polling period.
            xEventGroupWaitBits(event_group_, kIngressWake, pdTRUE, pdFALSE, 1);
#else
            vTaskDelay(1);
#endif
        }
#if CONFIG_SPUC_DIAG_2K2
        if (diag_wait_start != 0)
            diag2k2::g.ingress_wait.Record(diag2k2::Clamp(diag2k2::NowUs() - diag_wait_start),
                                           diag_wait_start, diag_wait_reason);
#endif
#if CONFIG_SPUC_DIAG_2K6
        if (diag6_waiting)
            diag2k6::IngressWait(false, diag_wait_reason);
#endif
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
        // P4 E: confirmation window. reset_pending_ is already false while audio_afe is still
        // inside reset_buffer(); an open episode waits for its epoch with the same primitive
        // and the same bound before anything of the new span is admitted.
        while (episode_open && !reset_epochs_.Served(episode_epoch) && !ingress_stop_.load() &&
               IngressCurrent(block.generation)
#if CONFIG_SPUC_AFE_RECOVERY_TIMEOUT_MS > 0
               && !wait_timed_out
#endif
        ) {
#if CONFIG_SPUC_AFE_RECOVERY_TIMEOUT_MS > 0
            if (esp_timer_get_time() - wait_start_us > kWaitBoundUs) {
                wait_timed_out = true;
                break;
            }
#endif
#if CONFIG_SPUC_AFE_RECOVERY_NOTIFY
            xEventGroupWaitBits(event_group_, kIngressWake, pdTRUE, pdFALSE, 1);
#else
            vTaskDelay(1);
#endif
        }
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
        controls_wait_span.End();
#endif
        if (ingress_stop_.load())
            break;
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE && CONFIG_SPUC_AFE_RECOVERY_TIMEOUT_MS > 0
        if (wait_timed_out) {
            // Safe state: no feed. If no episode was open, the next block is a discontinuity
            // against `previous` and opens one. Counted only (no log from this task).
            audio_ingress::g_recovery.timeouts.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
#endif
        portENTER_CRITICAL(&ingress_lock_);
        bool fresh = ingress_->Fresh(block, esp_timer_get_time());
        if (!fresh) {
            if (!ingress_->Current(block.generation))
                ++ingress_->diagnostics.rejected;
            else
                ++ingress_->diagnostics.expired;
        }
        portEXIT_CRITICAL(&ingress_lock_);
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
        if (!fresh) {
            scheduling_trace::Record(scheduling_trace::MmrHeld, 0, 0, 2, block.metadata.sequence,
                                     block.generation, block.metadata.end_us);
        }
#endif
        if (!fresh)
            continue;
        if ((xEventGroupGetBits(event_group_) & kAfeActive) == 0)
            continue;
#if CONFIG_SPUC_AFE_RECOVERY_EPISODE
        if (episode_open) {
            // Invariant kept local: the first block of the new span is admitted only after a
            // confirmed reset (the wait above exits early only on stop/generation/timeout).
            if (!reset_epochs_.Served(episode_epoch))
                continue;
            const uint32_t took =
                uint32_t(std::min<int64_t>(esp_timer_get_time() - episode_start_us, UINT32_MAX));
            audio_ingress::g_recovery.RecordRecovery(took);
#if CONFIG_SPUC_BARGEIN_DIAG
            bargein::RecordEvent(esp_timer_get_time(), bargein::kP4Recovered, 0, took);
#endif
            episode_open = false;
        }
#endif
        std::copy(block.pcm.begin(), block.pcm.end(), data.begin());
        FeedSynchronous(std::move(data), block.generation);
#if CONFIG_SPUC_DIAG_2K2
        {
            // Completion-to-completion, so it covers every reason the ingress did not feed:
            // waits, input lock, vendor feed, starvation, expired blocks. Gaps of 5 s or
            // more are inactive periods.
            const int64_t diag_now = diag2k2::NowUs();
            if (diag_last_feed != 0 && diag_now - diag_last_feed < 5000000)
                diag2k2::g.ingress_gap.Record(diag2k2::Clamp(diag_now - diag_last_feed),
                                              diag_last_feed);
            diag_last_feed = diag_now;
        }
#endif
        previous = block.metadata;
        previous_generation = block.generation;
    }
    ingress_exited_ = true;
    vTaskSuspend(nullptr);  // Owner deletes the parked task before freeing its stack.
}
#endif
