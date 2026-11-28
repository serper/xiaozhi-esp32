#pragma once

#include "audio_codec.h"
#include "audio_stream.h"

#include <freertos/semphr.h>
#include <freertos/timers.h>

#include <array>
#include <atomic>
#if CONFIG_SPUC_DIAG_2K2
#include "audio/diag_2k2.h"
#endif
#if CONFIG_SPUC_BARGEIN_DIAG
#include "audio/bargein_diag.h"
#endif

class DualMicI2sAudioCodec : public AudioCodec {
public:
    DualMicI2sAudioCodec();
    ~DualMicI2sAudioCodec() override;
    void Start() override;
#if CONFIG_SPUC_ASYNC_CAPTURE
    AudioInputMetadata GetLastInputMetadata() const override { return last_input_metadata_; }
#endif

    void SetOutputVolume(int volume) override;
    void EnableInput(bool enable) override;
    void EnableOutput(bool enable) override;
    void OutputData(std::vector<int16_t>& data) override;
    void OutputData(std::vector<int16_t>& data, uint32_t generation) override;
    void CancelOutput(uint32_t generation) override;
    void FlushOutput() override;

    struct Diagnostics {
        uint32_t rx_frames = 0;
        uint32_t tx_accepted_frames = 0;
        uint32_t tx_dma_frames = 0;
        uint32_t reference_missing_frames = 0;
        uint32_t history_wraps = 0;
        uint32_t rx_overflows = 0;
        uint32_t io_errors = 0;
        uint32_t partial_reads = 0;
        uint32_t partial_writes = 0;
        uint32_t cancellations = 0;
        uint32_t rx_dma_blocks = 0;
        uint32_t rx_invalid_events = 0;
        uint32_t rx_timeouts = 0;
        uint32_t rx_discontinuities = 0;
        uint32_t rx_enables = 0;
        uint32_t rx_disables = 0;
        uint32_t rx_inactive_events = 0;
        uint32_t rx_queue_high_water = 0;
        uint32_t rx_last_event_bytes = 0;
        uint32_t rx_last_request_samples = 0;
        uint32_t rx_max_consumer_gap_us = 0;
        uint32_t rx_max_wait_us = 0;
        uint32_t rx_max_read_us = 0;
        uint32_t rx_max_dma_interval_us = 0;
        uint32_t rx_last_failure = 0;
        uint32_t rx_active = 0;
    };
    Diagnostics GetDiagnostics();

protected:
    int Read(int16_t* dest, int samples) override;
    int Write(const int16_t* data, int samples) override;

private:
    static bool OnSent(i2s_chan_handle_t handle, i2s_event_data_t* event, void* context);
    static bool OnReceived(i2s_chan_handle_t handle, i2s_event_data_t* event, void* context);
    bool ReceiveBlock();
    bool StageBlock();
    int WriteGeneration(const int16_t* data, int samples, uint32_t generation);
    void LogDiagnostics();

    portMUX_TYPE history_lock_ = portMUX_INITIALIZER_UNLOCKED;
    spuc::ReferenceHistory history_;
    spuc::CaptureRing capture_ring_;
    StaticSemaphore_t rx_ready_storage_;
    SemaphoreHandle_t rx_ready_ = nullptr;
    StaticTimer_t diagnostics_timer_storage_;
    TimerHandle_t diagnostics_timer_ = nullptr;
    Diagnostics diagnostics_;
    bool rx_accepting_ = false;
    uint32_t rx_sequence_ = 0;
    uint32_t received_sequence_ = 0;
    uint32_t pending_sequence_ = 0;
    std::array<int32_t, spuc::kBlockFrames * 2> raw_rx_{};
    std::array<int16_t, spuc::kBlockFrames * 2> pending_mics_{};
    std::array<int16_t, spuc::kBlockFrames * 3> staged_mmr_{};
    std::array<int16_t, spuc::kBlockFrames> reference_{};
    std::array<int16_t, spuc::kBlockFrames * 2> tx_pcm_{};
    std::array<int16_t, spuc::kBlockFrames * 2> silence_{};
    size_t staged_pos_ = spuc::kBlockFrames;
    bool pending_ = false;
#if CONFIG_SPUC_ASYNC_CAPTURE
    AudioInputMetadata staged_metadata_, last_input_metadata_;
#endif

    int64_t received_end_us_ = 0;
    int64_t pending_end_us_ = 0;
    int64_t last_log_us_ = 0;
    int64_t last_read_us_ = 0;
    int64_t last_dma_us_ = 0;
    std::atomic<uint32_t> generation_{0};
    std::atomic<int> volume_{70};
#if CONFIG_SPUC_DIAG_2K2
    diag2k2::WriteCadence diag_write_;  // audio output task only
#endif
#if CONFIG_SPUC_BARGEIN_DIAG
    // audio_input only: 100 ms energy frames and the delay snapshot (bargein_diag.h).
    void BargeinBlock(uint32_t ref_missing);
    bargein::FrameAggregator bargein_frames_;
    bargein::OnsetDetector bargein_onsets_;  // r3
    bool bargein_gap_ = false;
#endif
};
