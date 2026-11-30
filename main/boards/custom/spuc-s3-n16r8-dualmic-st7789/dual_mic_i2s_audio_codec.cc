#include "dual_mic_i2s_audio_codec.h"
#include "audio/latency_trace.h"
#include "audio/scheduling_trace.h"
#include "audio/stream_trace.h"
#if CONFIG_SPUC_DIAG_2K2
#include "audio/diag_2k2.h"
#endif
#if CONFIG_SPUC_SHADOW_GATE
#include "audio/shadow_gate.h"
#endif
#if CONFIG_SPUC_TURN_DIAG
#include "audio/turn_diag.h"
#endif

#include "config.h"
#if CONFIG_SPUC_ASYNC_CAPTURE
#include "application.h"
#endif

#include <esp_log.h>
#include <esp_timer.h>
#include "audio/opus_affinity_probe.h"

#include <algorithm>
#include <cstring>

namespace {
constexpr char kTag[] = "SpucAudio";
constexpr uint32_t kIoTimeoutMs = 20;
constexpr int64_t kBlockDeadlineUs = 60000;
// Failure codes in diagnostics: 0=none, 1=disabled, 2=request, 3=no EOF, 4=geometry.
void UpdateMaximum(uint32_t& maximum, int64_t value) {
    maximum = std::max(maximum, static_cast<uint32_t>(std::clamp<int64_t>(value, 0, UINT32_MAX)));
}
}  // namespace

DualMicI2sAudioCodec::DualMicI2sAudioCodec() {
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
    scheduling_trace::Start();
#endif
#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
    audio_trace::Start();
#endif
    rx_ready_ = xSemaphoreCreateBinaryStatic(&rx_ready_storage_);
    ESP_ERROR_CHECK(rx_ready_ ? ESP_OK : ESP_ERR_NO_MEM);
    input_sample_rate_ = output_sample_rate_ = AUDIO_SAMPLE_RATE;
    input_channels_ = 3;
    input_reference_ = true;
    output_channels_ = 1;
    // Separate I2S peripherals; duplex_ describes shared clocks in AudioService.
    duplex_ = false;

    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(XIAOZHI_I2S_PORT(0), I2S_ROLE_MASTER);
    channel.dma_desc_num = spuc::kDmaDescriptors;
    channel.dma_frame_num = spuc::kBlockFrames;
    channel.auto_clear_after_cb = true;
    channel.auto_clear_before_cb = false;  // OnSent must observe the transmitted PCM.
    ESP_ERROR_CHECK(i2s_new_channel(&channel, &tx_handle_, nullptr));
    i2s_std_config_t tx = {};
    tx.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE);
    tx.slot_cfg =
        I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    tx.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT;
    tx.slot_cfg.ws_width = 32;
    tx.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    tx.gpio_cfg.bclk = AUDIO_SPK_BCLK;
    tx.gpio_cfg.ws = AUDIO_SPK_WS;
    tx.gpio_cfg.dout = AUDIO_SPK_DOUT;
    tx.gpio_cfg.din = I2S_GPIO_UNUSED;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle_, &tx));
    i2s_event_callbacks_t tx_callbacks = {};
    tx_callbacks.on_sent = OnSent;
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(tx_handle_, &tx_callbacks, this));

    channel.id = XIAOZHI_I2S_PORT(1);
    ESP_ERROR_CHECK(i2s_new_channel(&channel, nullptr, &rx_handle_));
    i2s_std_config_t rx = {};
    rx.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE);
    rx.slot_cfg =
        I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO);
    rx.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    rx.gpio_cfg.bclk = AUDIO_MIC_BCLK;
    rx.gpio_cfg.ws = AUDIO_MIC_WS;
    rx.gpio_cfg.dout = I2S_GPIO_UNUSED;
    rx.gpio_cfg.din = AUDIO_MIC_DIN;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_handle_, &rx));
    i2s_event_callbacks_t rx_callbacks = {};
    rx_callbacks.on_recv = OnReceived;
    // Consume copied DMA blocks from OnReceived, not i2s_channel_read(). The
    // driver's pointer queue is not our data path and may overwrite freely.
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(rx_handle_, &rx_callbacks, this));

    // Keep the independent TX clock running on zeroes, even during logical idle.
    // This provides a continuous reference clock without an extra audio task.
    ESP_ERROR_CHECK(i2s_channel_enable(tx_handle_));
    ESP_LOGI(kTag,
             "MMR 16kHz; RX32 stereo -> PCM16; TX16 dual slots/32bit; "
             "DMA=%u x %u; reference=%u ms; capture staging=10ms; delay=%d us",
             unsigned(spuc::kDmaDescriptors), unsigned(spuc::kBlockFrames),
             unsigned(spuc::ReferenceHistory::kBlocks * 10), AUDIO_REFERENCE_DELAY_US);
#if CONFIG_SPUC_AUDIO_DIAGNOSTICS
    // UART may block for tens of ms. Keep it off the capture path; this timer
    // runs on the existing priority-1 FreeRTOS daemon, below audio_input (8).
    diagnostics_timer_ = xTimerCreateStatic(
        "spuc_rx_diag", pdMS_TO_TICKS(5000), pdTRUE, this,
        [](TimerHandle_t timer) {
            static_cast<DualMicI2sAudioCodec*>(pvTimerGetTimerID(timer))->LogDiagnostics();
        },
        &diagnostics_timer_storage_);
    ESP_ERROR_CHECK(diagnostics_timer_ && xTimerStart(diagnostics_timer_, 0) == pdPASS ? ESP_OK
                                                                                       : ESP_FAIL);
#endif
#if CONFIG_SPUC_DIAG_2K2
    diag2k2::StartReporter();
#endif
}

DualMicI2sAudioCodec::~DualMicI2sAudioCodec() {
    // Firmware owns this static codec for its lifetime; tasks must stop before destruction.
    if (diagnostics_timer_ != nullptr) {
        xTimerDelete(diagnostics_timer_, portMAX_DELAY);
    }
    if (input_enabled_) {
        i2s_channel_disable(rx_handle_);
    }
    i2s_channel_disable(tx_handle_);
    i2s_del_channel(rx_handle_);
    i2s_del_channel(tx_handle_);
    vSemaphoreDelete(rx_ready_);
}

void DualMicI2sAudioCodec::Start() {
    AudioCodec::Start();
    volume_.store(std::clamp(output_volume_, 0, 100));
}

void DualMicI2sAudioCodec::SetOutputVolume(int volume) {
    volume = std::clamp(volume, 0, 100);
    volume_.store(volume);
    AudioCodec::SetOutputVolume(volume);
#if CONFIG_SPUC_BARGEIN_DIAG
    bargein::RecordEvent(esp_timer_get_time(), bargein::kVolume, uint16_t(volume));
#endif
}

#if CONFIG_SPUC_BARGEIN_DIAG
// audio_input only (StageBlock): energy of the block the AFE receives and, on request, a copy
// of mic1/reference for the reporter's delay estimate. Bounded loops, no lock, no wait.
void DualMicI2sAudioCodec::BargeinBlock(uint32_t ref_missing) {
    const int64_t start = esp_timer_get_time();
    bargein::Buffers* b = bargein::g_buffers.load(std::memory_order_acquire);
    if (b == nullptr) {
        bargein::g_counters.not_ready.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const bool consecutive = !bargein_gap_;
    bargein_gap_ = false;
    bargein_frames_.AddBlock(pending_mics_.data(), reference_.data(), spuc::kBlockFrames,
                             pending_end_us_, consecutive, ref_missing, b->frames);
    b->snapshot.AddBlock(pending_mics_.data(), reference_.data(), spuc::kBlockFrames, consecutive,
                         pending_end_us_, bargein_frames_.LastBlockRefMeanSquare());
    // r3: playback onset (acquisition time of the block), one comparison per block.
    const auto onset = bargein_onsets_.Update(
        pending_end_us_ - spuc::kBlockUs, pending_end_us_, bargein_frames_.LastBlockRefMeanSquare(),
        bargein::g_counters.afe_epoch.load(std::memory_order_relaxed));
    if (onset.fired)
        bargein::RecordEvent(onset.t_us, bargein::kPlayOnset, onset.flags(), onset.silence_ms);
    auto& g = bargein::g_counters;
    bargein::RecordCost(g.block_hook_max_us, g.block_hook_sum_us, g.block_hook_n,
                        uint32_t(esp_timer_get_time() - start));
}
#endif

void DualMicI2sAudioCodec::EnableInput(bool enable) {
    // Only AudioInputTask owns channel transitions and Read/staging state.
    if (enable == input_enabled_) {
        return;
    }
#if CONFIG_SPUC_TX_TRACE
    stream_trace::Record(stream_trace::Capture, enable);
#endif
    if (!enable) {
        portENTER_CRITICAL(&history_lock_);
        rx_accepting_ = false;  // Ignore an EOF racing with channel shutdown.
        ++diagnostics_.rx_disables;
        portEXIT_CRITICAL(&history_lock_);
        ESP_ERROR_CHECK(i2s_channel_disable(rx_handle_));
    }
    // Disable has now quiesced the callback. Clear data and wakeups together;
    // enabling IDF may reset its own queue after start, which cannot affect ours.
    portENTER_CRITICAL(&history_lock_);
    capture_ring_.Clear();
    rx_sequence_ = 0;
    last_dma_us_ = 0;
    rx_accepting_ = enable;
    diagnostics_.rx_active = enable;
    diagnostics_.rx_enables += enable;
    portEXIT_CRITICAL(&history_lock_);
    xSemaphoreTake(rx_ready_, 0);
    pending_ = false;
    staged_pos_ = spuc::kBlockFrames;
    last_read_us_ = 0;
    if (enable) {
        ESP_ERROR_CHECK(i2s_channel_enable(rx_handle_));
    }
    AudioCodec::EnableInput(enable);
}

void DualMicI2sAudioCodec::EnableOutput(bool enable) {
    // Logical power state only. Physical TX remains on, auto-clearing played DMA.
#if CONFIG_SPUC_TX_TRACE
    stream_trace::Record(stream_trace::OutputEnable, enable);
#endif
    AudioCodec::EnableOutput(enable);
}

void DualMicI2sAudioCodec::OutputData(std::vector<int16_t>& data) {
    WriteGeneration(data.data(), data.size(), generation_.load());
}

void DualMicI2sAudioCodec::OutputData(std::vector<int16_t>& data, uint32_t generation) {
    WriteGeneration(data.data(), data.size(), generation);
}

int DualMicI2sAudioCodec::Write(const int16_t* data, int samples) {
    return WriteGeneration(data, samples, generation_.load());
}

void DualMicI2sAudioCodec::CancelOutput(uint32_t generation) {
    // Called from application/timer contexts: signal only, no I2S or wait here.
    generation_.store(generation);
    portENTER_CRITICAL(&history_lock_);
    ++diagnostics_.cancellations;
    portEXIT_CRITICAL(&history_lock_);
}

void DualMicI2sAudioCodec::FlushOutput() {
    // Only AudioOutputTask calls this, after its previous Write has returned.
    // Disabling alone does not erase IDF's DMA buffers. Overwrite every descriptor
    // while stopped so cancelled audio cannot replay after re-enabling TX.
    ESP_ERROR_CHECK(i2s_channel_disable(tx_handle_));
    for (size_t i = 0; i < spuc::kDmaDescriptors; ++i) {
        size_t loaded = 0;
        ESP_ERROR_CHECK(
            i2s_channel_preload_data(tx_handle_, silence_.data(), sizeof(silence_), &loaded));
        ESP_ERROR_CHECK(loaded == sizeof(silence_) ? ESP_OK : ESP_FAIL);
    }
    portENTER_CRITICAL(&history_lock_);
    history_.Clear();
    portEXIT_CRITICAL(&history_lock_);
    ESP_ERROR_CHECK(i2s_channel_enable(tx_handle_));
}

int DualMicI2sAudioCodec::WriteGeneration(const int16_t* data, int samples, uint32_t generation) {
    if (!data || samples <= 0 || generation != generation_.load()) {
        return 0;
    }
#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
    bool source_zero = std::all_of(data, data + samples, [](int16_t v) { return v == 0; });
    audio_trace::Record(source_zero ? audio_trace::SourceZero : audio_trace::SourceNonzero,
                        samples);
#endif
    int accepted = 0;
    while (accepted < samples && generation == generation_.load()) {
        size_t frames = std::min<size_t>(samples - accepted, spuc::kBlockFrames);
        int volume = volume_.load();
        // Start() loads the persistent volume via the base class.
        for (size_t i = 0; i < frames; ++i) {
            int16_t pcm = spuc::ApplyVolume(data[accepted + i], volume);
            tx_pcm_[2 * i] = tx_pcm_[2 * i + 1] = pcm;
        }
        size_t offset = 0;
        size_t bytes = frames * 2 * sizeof(int16_t);
        int64_t deadline = esp_timer_get_time() + kBlockDeadlineUs;
        bool error = false;
        while (offset < bytes && generation == generation_.load() &&
               esp_timer_get_time() < deadline) {
            size_t written = 0;

#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
            auto write_start = esp_timer_get_time();
#endif

#if CONFIG_SPUC_TX_TRACE
            auto stream_write_start = esp_timer_get_time();
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
            scheduling_trace::Span write_span(scheduling_trace::TxWrite);
#endif
#if CONFIG_SPUC_DIAG_2K2
            const int64_t diag_write_start = diag2k2::NowUs();
#endif
            esp_err_t ret = i2s_channel_write(
                tx_handle_, reinterpret_cast<const uint8_t*>(tx_pcm_.data()) + offset,
                bytes - offset, &written, kIoTimeoutMs);
#if CONFIG_SPUC_DIAG_2K2
            diag_write_.Written(diag_write_start, diag2k2::NowUs(), generation);
#endif
#if CONFIG_SPUC_SCHED_DIAGNOSTICS
            write_span.End();
#endif

#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
            audio_trace::Record(audio_trace::TxWrite, esp_timer_get_time() - write_start);
#endif

#if CONFIG_SPUC_TX_TRACE
            stream_trace::Record(stream_trace::Write, esp_timer_get_time() - stream_write_start,
                                 written);
#endif
            if (written > bytes - offset) {
                error = true;
                break;
            }
            portENTER_CRITICAL(&history_lock_);
            diagnostics_.partial_writes += written < bytes - offset;
            portEXIT_CRITICAL(&history_lock_);
            offset += written;
            if (ret != ESP_OK && ret != ESP_ERR_TIMEOUT) {
                error = true;
                break;
            }
        }
        accepted += offset / (2 * sizeof(int16_t));
        portENTER_CRITICAL(&history_lock_);
        diagnostics_.tx_accepted_frames += offset / (2 * sizeof(int16_t));
        diagnostics_.io_errors += error || offset != bytes;
        portEXIT_CRITICAL(&history_lock_);
        if (error || offset != bytes) {
            // Partial samples must never contaminate a subsequent PCM word.
            FlushOutput();
            break;
        }
    }
    return accepted;
}

bool DualMicI2sAudioCodec::OnSent(i2s_chan_handle_t, i2s_event_data_t* event, void* context) {
    auto* self = static_cast<DualMicI2sAudioCodec*>(context);
    if (!event->dma_buf || event->size != spuc::kBlockFrames * 2 * sizeof(int16_t)) {
        return false;
    }

#if CONFIG_SPUC_LATENCY_DIAGNOSTICS
    const auto* pcm = static_cast<const int16_t*>(event->dma_buf);
    bool zero =
        std::all_of(pcm, pcm + event->size / sizeof(int16_t), [](int16_t v) { return v == 0; });
    audio_trace::Dma(zero);
#endif

#if CONFIG_SPUC_TX_TRACE
    const auto* trace_pcm = static_cast<const int16_t*>(event->dma_buf);
    stream_trace::Dma(std::all_of(trace_pcm, trace_pcm + event->size / sizeof(int16_t),
                                  [](int16_t v) { return v == 0; }));
#endif
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL_ISR(&self->history_lock_);
    self->diagnostics_.history_wraps +=
        self->history_.Push(static_cast<const int16_t*>(event->dma_buf), now);
    self->diagnostics_.tx_dma_frames += spuc::kBlockFrames;
    portEXIT_CRITICAL_ISR(&self->history_lock_);
    return false;
}

bool DualMicI2sAudioCodec::OnReceived(i2s_chan_handle_t, i2s_event_data_t* event, void* context) {
    auto* self = static_cast<DualMicI2sAudioCodec*>(context);
    int64_t now = esp_timer_get_time();
    bool accepted = false;
    portENTER_CRITICAL_ISR(&self->history_lock_);
    if (!self->rx_accepting_) {
        ++self->diagnostics_.rx_inactive_events;
    } else {
        self->diagnostics_.rx_last_event_bytes = event->size;
        if (event->dma_buf == nullptr || event->size != sizeof(self->raw_rx_)) {
            ++self->diagnostics_.rx_invalid_events;
        } else {
            // Copy before the descriptor is recycled: data, timestamp and
            // sequence are one owned record, independent of IDF's read queue.
            bool trace_dropped = self->capture_ring_.Push(
                static_cast<const int32_t*>(event->dma_buf), now, ++self->rx_sequence_);
            self->diagnostics_.rx_overflows += trace_dropped;
#if CONFIG_SPUC_TX_TRACE
            if (trace_dropped)
                stream_trace::Isr(stream_trace::RxDrop, self->rx_sequence_);
#endif

            ++self->diagnostics_.rx_dma_blocks;
            self->diagnostics_.rx_queue_high_water =
                std::max(self->diagnostics_.rx_queue_high_water,
                         static_cast<uint32_t>(self->capture_ring_.size()));
            if (self->last_dma_us_ != 0) {
                UpdateMaximum(self->diagnostics_.rx_max_dma_interval_us, now - self->last_dma_us_);
            }
            self->last_dma_us_ = now;
            accepted = true;
        }
    }
    portEXIT_CRITICAL_ISR(&self->history_lock_);
    BaseType_t wake = pdFALSE;
    if (accepted) {
        xSemaphoreGiveFromISR(self->rx_ready_, &wake);
    }
    return wake == pdTRUE;
}

bool DualMicI2sAudioCodec::ReceiveBlock() {
    const int64_t started = esp_timer_get_time();
    const int64_t deadline = started + kBlockDeadlineUs;
    portENTER_CRITICAL(&history_lock_);
    const uint32_t invalid_before = diagnostics_.rx_invalid_events;
    portEXIT_CRITICAL(&history_lock_);
    while (true) {
        portENTER_CRITICAL(&history_lock_);
        bool valid = capture_ring_.Pop(raw_rx_.data(), received_end_us_, received_sequence_);
        if (valid) {
            diagnostics_.rx_frames += spuc::kBlockFrames;
            UpdateMaximum(diagnostics_.rx_max_wait_us, esp_timer_get_time() - started);
        }
        portEXIT_CRITICAL(&history_lock_);
        if (valid) {
            return true;
        }
        int64_t remaining = deadline - esp_timer_get_time();
        if (remaining <= 0) {
            portENTER_CRITICAL(&history_lock_);
            ++diagnostics_.rx_timeouts;
            diagnostics_.rx_last_failure = diagnostics_.rx_invalid_events != invalid_before ? 4 : 3;
            portEXIT_CRITICAL(&history_lock_);
            return false;
        }
        // No polling or I2S read under a lock. A coalescing semaphore only wakes
        // the consumer; the ring owns PCM, order and metadata.
        uint32_t wait_ms = std::min<int64_t>(kIoTimeoutMs, (remaining + 999) / 1000);
        // IDF is configured at 100 Hz: a sub-tick remainder must not become
        // a zero-time busy poll. The nominal deadline has at most one tick of
        // scheduler quantization; it is not extended to mask missing DMA.
        TickType_t wait_ticks = std::max<TickType_t>(1, pdMS_TO_TICKS(wait_ms));
        xSemaphoreTake(rx_ready_, wait_ticks);
    }
}

bool DualMicI2sAudioCodec::StageBlock() {
    while (true) {
        if (!ReceiveBlock()) {
            return false;
        }
        bool consecutive = pending_ && received_sequence_ == pending_sequence_ + 1;
        if (consecutive) {
            portENTER_CRITICAL(&history_lock_);
#if CONFIG_SPUC_BARGEIN_DIAG
            const size_t bargein_missing = history_.Read(
                pending_end_us_ - spuc::kBlockUs - AUDIO_REFERENCE_DELAY_US, reference_.data());
            diagnostics_.reference_missing_frames += bargein_missing;
#else
            diagnostics_.reference_missing_frames += history_.Read(
                pending_end_us_ - spuc::kBlockUs - AUDIO_REFERENCE_DELAY_US, reference_.data());
#endif
            portEXIT_CRITICAL(&history_lock_);
            for (size_t i = 0; i < spuc::kBlockFrames; ++i) {
                staged_mmr_[3 * i] = pending_mics_[2 * i];
                staged_mmr_[3 * i + 1] = pending_mics_[2 * i + 1];
                staged_mmr_[3 * i + 2] = reference_[i];
            }
#if CONFIG_SPUC_BARGEIN_DIAG
            BargeinBlock(uint32_t(bargein_missing));
#endif
#if CONFIG_SPUC_SHADOW_GATE
            // Observation only: time of the last loud reference block fed to the AFE.
            shadowgate::OnReferenceBlock(reference_.data(), spuc::kBlockFrames, pending_end_us_);
#endif
#if CONFIG_SPUC_TURN_DIAG
            // Observation only: energy of the m1/m2/reference block the AFE receives.
            if (auto* td = turndiag::Get()) {
                const int64_t td_start = esp_timer_get_time();
                td->OnInputBlock(pending_mics_.data(), reference_.data(), spuc::kBlockFrames,
                                 pending_end_us_);
                td->input_cost.Record(uint32_t(esp_timer_get_time() - td_start));
            }
#endif

#if CONFIG_SPUC_ASYNC_CAPTURE
            staged_metadata_ = {pending_end_us_, pending_sequence_, true};
#endif
            staged_pos_ = 0;
        } else if (pending_) {
            // Consumer was delayed: discard the pending old block, not the
            // channel. Never splice its microphone samples onto a newer EOF.
            portENTER_CRITICAL(&history_lock_);
            ++diagnostics_.rx_discontinuities;
#if CONFIG_SPUC_TX_TRACE
            stream_trace::Record(stream_trace::RxGap, received_sequence_, pending_sequence_);
#endif
#if CONFIG_SPUC_BARGEIN_DIAG
            bargein_gap_ = true;  // the next diagnostic frame is marked as discontinuous
#endif

            portEXIT_CRITICAL(&history_lock_);
        }
        for (size_t i = 0; i < pending_mics_.size(); ++i) {
            pending_mics_[i] = spuc::Pcm32To16(raw_rx_[i]);
        }
        pending_end_us_ = received_end_us_;
        pending_sequence_ = received_sequence_;
        pending_ = true;
        if (consecutive) {
            return true;
        }
    }
}

int DualMicI2sAudioCodec::Read(int16_t* dest, int samples) {
    const int64_t started = esp_timer_get_time();
#if CONFIG_SPUC_ASYNC_CAPTURE
    last_input_metadata_ = {};
#endif

    portENTER_CRITICAL(&history_lock_);
    diagnostics_.rx_last_request_samples = samples > 0 ? samples : 0;
    if (last_read_us_ != 0) {
#if CONFIG_SPUC_TX_TRACE
        if (started - last_read_us_ > 20000)
            stream_trace::Record(stream_trace::RxStall, started - last_read_us_);
#endif

        UpdateMaximum(diagnostics_.rx_max_consumer_gap_us, started - last_read_us_);
    }
    last_read_us_ = started;
    portEXIT_CRITICAL(&history_lock_);
    if (!input_enabled_ || !dest || samples <= 0 || samples % 3 != 0) {
        portENTER_CRITICAL(&history_lock_);
        diagnostics_.rx_last_failure = input_enabled_ ? 2 : 1;
        portEXIT_CRITICAL(&history_lock_);
        return 0;
    }
    size_t frames = samples / 3;
    for (size_t done = 0; done < frames;) {
        if (staged_pos_ == spuc::kBlockFrames && !StageBlock()) {
            portENTER_CRITICAL(&history_lock_);
            ++diagnostics_.io_errors;
            UpdateMaximum(diagnostics_.rx_max_read_us, esp_timer_get_time() - started);
            portEXIT_CRITICAL(&history_lock_);
            pending_ = false;
            staged_pos_ = spuc::kBlockFrames;
            // A gap/timeout does not imply a broken peripheral. Keep RX alive;
            // the next complete DMA block can recover without an enable cycle.
            return 0;
        }

#if CONFIG_SPUC_ASYNC_CAPTURE
        if (samples == 480 && done == 0 && staged_pos_ == 0)
            last_input_metadata_ = staged_metadata_;
#endif
        size_t count = std::min(frames - done, spuc::kBlockFrames - staged_pos_);
        std::copy_n(staged_mmr_.data() + 3 * staged_pos_, 3 * count, dest + 3 * done);
        staged_pos_ += count;
        done += count;
    }
    portENTER_CRITICAL(&history_lock_);
    UpdateMaximum(diagnostics_.rx_max_read_us, esp_timer_get_time() - started);
    portEXIT_CRITICAL(&history_lock_);
    return samples;
}

DualMicI2sAudioCodec::Diagnostics DualMicI2sAudioCodec::GetDiagnostics() {
    portENTER_CRITICAL(&history_lock_);
    Diagnostics result = diagnostics_;
    portEXIT_CRITICAL(&history_lock_);
    return result;
}

void DualMicI2sAudioCodec::LogDiagnostics() {
#if CONFIG_SPUC_DIAG_2K2
    // Cost of the existing reporter itself (Tmr Svc, priority 1).
    diag2k2::Op diag_report(diag2k2::g.report, true);
#endif
    int64_t now = esp_timer_get_time();
    if (now - last_log_us_ < 5000000) {
        return;
    }
    last_log_us_ = now;
    auto d = GetDiagnostics();
#if CONFIG_SPUC_OPUS_AFFINITY_PROBE
    if (opus_affinity::ReportPending()) {
        auto& audio = Application::GetInstance().GetAudioService();
        opus_affinity::ReportIfSafe(!audio.IsAudioProcessorRunning() && audio.IsPlaybackIdle());
    }
#endif
#if CONFIG_SPUC_TX_TRACE
    stream_trace::Report();
#endif

#if CONFIG_SPUC_ASYNC_CAPTURE
    auto q = Application::GetInstance().GetAudioService().GetInputDiagnostics();
    ESP_LOGI(
        kTag,
        "MMR queue accepted=%lu drop=%lu expired=%lu rejected=%lu flushed=%lu depth=%lu max=%lu "
        "gaps=%lu age_max_us=%lu fetch_waits=%lu discard_inactive_frames=%lu warmup_frames=%lu",
        (unsigned long)q.accepted, (unsigned long)q.dropped, (unsigned long)q.expired,
        (unsigned long)q.rejected, (unsigned long)q.flushed, (unsigned long)q.depth,
        (unsigned long)q.high_water, (unsigned long)q.discontinuities, (unsigned long)q.max_age_us,
        (unsigned long)q.fetch_waits, (unsigned long)q.discarded_inactive,
        (unsigned long)q.discarded_warmup);
#if CONFIG_SPUC_AFE_FETCH_CREDITS
    ESP_LOGI(kTag,
             "AFE fetch: feeds=%lu rejects=%lu attempts=%lu results=%lu timeouts=%lu errors=%lu "
             "stale=%lu invalidated=%lu warns=%lu",
             (unsigned long)q.fetch_feeds, (unsigned long)q.fetch_rejects,
             (unsigned long)q.fetch_attempts, (unsigned long)q.fetch_results,
             (unsigned long)q.fetch_timeouts, (unsigned long)q.fetch_errors,
             (unsigned long)q.fetch_stale, (unsigned long)q.fetch_invalidated,
             (unsigned long)q.fetch_warnings);
#endif
#endif

    ESP_LOGI(kTag,
             "RX diag: active=%lu req=%lu values dma_bytes=%lu blocks=%lu drop=%lu bad=%lu "
             "timeout=%lu gap=%lu qmax=%lu enable=%lu/%lu reason=%lu "
             "max_us consumer=%lu wait=%lu read=%lu dma=%lu",
             (unsigned long)d.rx_active, (unsigned long)d.rx_last_request_samples,
             (unsigned long)d.rx_last_event_bytes, (unsigned long)d.rx_dma_blocks,
             (unsigned long)d.rx_overflows, (unsigned long)d.rx_invalid_events,
             (unsigned long)d.rx_timeouts, (unsigned long)d.rx_discontinuities,
             (unsigned long)d.rx_queue_high_water, (unsigned long)d.rx_enables,
             (unsigned long)d.rx_disables, (unsigned long)d.rx_last_failure,
             (unsigned long)d.rx_max_consumer_gap_us, (unsigned long)d.rx_max_wait_us,
             (unsigned long)d.rx_max_read_us, (unsigned long)d.rx_max_dma_interval_us);
    ESP_LOGI(
        kTag,
        "frames rx=%lu accepted=%lu dma=%lu ref_missing=%lu wraps=%lu "
        "rx_ovf=%lu errors=%lu partial_rx=%lu partial_tx=%lu cancel=%lu",
        static_cast<unsigned long>(d.rx_frames), static_cast<unsigned long>(d.tx_accepted_frames),
        static_cast<unsigned long>(d.tx_dma_frames),
        static_cast<unsigned long>(d.reference_missing_frames),
        static_cast<unsigned long>(d.history_wraps), static_cast<unsigned long>(d.rx_overflows),
        static_cast<unsigned long>(d.io_errors), static_cast<unsigned long>(d.partial_reads),
        static_cast<unsigned long>(d.partial_writes), static_cast<unsigned long>(d.cancellations));
}
