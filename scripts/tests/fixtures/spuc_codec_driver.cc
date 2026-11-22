// Production codec adapter: DMA produces independently of logical Read requests.
#include "dual_mic_i2s_audio_codec.h"

#include <climits>
#include <cstring>
#include <iostream>
#include <string>

struct FakeChannel {
    i2s_event_callbacks_t cb;
    void* ctx = nullptr;
    i2s_std_config_t cfg{};
    bool enabled = false;
};
static FakeChannel *tx, *rx;
static int64_t now = 0, next_eof = 10000;
static size_t tx_chunk = 640, preloads = 0, event_bytes = 1280;
static uint32_t produced = 0, produce_limit = UINT32_MAX, driver_queue_count = 0;
static uint32_t driver_overflows = 0, rx_enables = 0, rx_disables = 0, semaphore_waits = 0;
static bool produce = true, null_dma = false, varying = false, late_callback = false;
static bool fail_tx = false, cancel_tx = false, emit_ref = true;
static int32_t mic_left = 0x1234, mic_right = -0x2345;
static int16_t played = 1234;
static DualMicI2sAudioCodec* codec_ptr;
static std::vector<uint8_t> written;

int64_t esp_timer_get_time() { return now; }

static void EmitRx() {
    int32_t pcm[320];
    ++produced;
    for (int i = 0; i < 160; ++i) {
        pcm[2 * i] = (mic_left + (varying ? produced : 0)) * 65536;
        pcm[2 * i + 1] = mic_right * 65536;
    }
    int16_t reference[320];
    std::fill_n(reference, 320, played);
    i2s_event_data_t sent{reference, sizeof(reference)};
    if (emit_ref && tx->enabled) {
        tx->cb.on_sent(tx, &sent, tx->ctx);
    }
    i2s_event_data_t received{null_dma ? nullptr : pcm, event_bytes};
    rx->cb.on_recv(rx, &received, rx->ctx);
    // IDF 6.0.3's unused pointer queue has dma_desc_num-1 entries. It may drop
    // pointers, but the codec has already copied the actual PCM in on_recv.
    if (driver_queue_count == 3) {
        ++driver_overflows;
        if (rx->cb.on_recv_q_ovf) {
            rx->cb.on_recv_q_ovf(rx, &received, rx->ctx);
        }
    } else {
        ++driver_queue_count;
    }
}

static void AdvanceTo(int64_t target) {
    if (next_eof < now) {
        next_eof = now + 10000;
    }
    while (produce && rx && rx->enabled && produced < produce_limit && next_eof <= target) {
        now = next_eof;
        next_eof += 10000;
        EmitRx();
    }
    now = target;
}

SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t* storage) {
    storage->ready = false;
    return storage;
}
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t* wake) {
    s->ready = true;
    *wake = pdTRUE;
    return pdTRUE;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, uint32_t ticks) {
    const int64_t until = ticks ? (now / 10000 + ticks) * 10000 : now;
    semaphore_waits += ticks > 0;
    while (!s->ready && now < until) {
        int64_t next = produce && rx->enabled && produced < produce_limit
                           ? std::max(now + 1, next_eof)
                           : until;
        AdvanceTo(std::min(until, next));
    }
    if (!s->ready) {
        return pdFALSE;
    }
    s->ready = false;
    return pdTRUE;
}
void vSemaphoreDelete(SemaphoreHandle_t) {}

int i2s_new_channel(const i2s_chan_config_t* cfg, i2s_chan_handle_t* t, i2s_chan_handle_t* r) {
    assert(cfg->dma_frame_num == 160 && cfg->dma_desc_num == 4);
    auto* p = new FakeChannel;
    if (t) {
        assert(cfg->id == 0);
        *t = tx = p;
    } else {
        assert(cfg->id == 1);
        *r = rx = p;
    }
    return 0;
}
int i2s_channel_init_std_mode(i2s_chan_handle_t p, const i2s_std_config_t* c) {
    p->cfg = *c;
    return 0;
}
int i2s_channel_register_event_callback(i2s_chan_handle_t p, const i2s_event_callbacks_t* c,
                                        void* x) {
    p->cb = *c;
    p->ctx = x;
    return 0;
}
int i2s_channel_enable(i2s_chan_handle_t p) {
    p->enabled = true;
    if (p == rx) {
        next_eof = now + 10000;
        produced = driver_queue_count = 0;
        ++rx_enables;
    }
    return 0;
}
int i2s_channel_disable(i2s_chan_handle_t p) {
    p->enabled = false;
    if (p == rx) {
        ++rx_disables;
        if (late_callback) {
            EmitRx();
        }
    }
    return 0;
}
int i2s_del_channel(i2s_chan_handle_t p) {
    delete p;
    return 0;
}
int i2s_channel_preload_data(i2s_chan_handle_t, const void* data, size_t n, size_t* done) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) {
        assert(p[i] == 0);
    }
    *done = n;
    ++preloads;
    return 0;
}
int i2s_channel_write(i2s_chan_handle_t, const void* data, size_t n, size_t* done,
                      uint32_t timeout) {
    assert(timeout == 20);
    *done = std::min(n, tx_chunk);
    const auto* p = static_cast<const uint8_t*>(data);
    written.insert(written.end(), p, p + *done);
    now += 100;
    if (cancel_tx) {
        cancel_tx = false;
        codec_ptr->CancelOutput(1);
    }
    return fail_tx ? ESP_FAIL : (*done < n ? ESP_ERR_TIMEOUT : ESP_OK);
}
int i2s_channel_read(i2s_chan_handle_t, void*, size_t, size_t*, uint32_t) {
    assert(false && "RX must not pair a separate metadata FIFO with IDF's read queue");
    return ESP_FAIL;
}

static void CheckMmr(const std::vector<int16_t>& data, int left = 0x1234, int ref = 1234) {
    for (size_t i = 0; i < data.size(); i += 3) {
        assert(data[i] == left);
        assert(data[i + 1] == -0x2345);
        assert(data[i + 2] == ref);
    }
}

int main(int argc, char** argv) {
    assert(argc == 2);
    std::string mode = argv[1];
    if (mode == "history") {
        spuc::ReferenceHistory h;
        int16_t pcm[320], out[160];
        for (int i = 0; i < 160; ++i) {
            pcm[2 * i] = i;
            pcm[2 * i + 1] = -i;
        }
        assert(h.Read(0, out) == 160);
        assert(!h.Push(pcm, 10000));
        assert(h.Read(0, out) == 0);
        for (int i = 0; i < 160; ++i) {
            assert(out[i] == i);
        }
        assert(h.Read(5000, out) == 80);
        assert(out[0] == 80 && out[79] == 159 && out[80] == 0);
        for (int i = 1; i < 20; ++i) {
            assert(h.Push(pcm, (i + 1) * 10000) == (i >= 16));
        }
        assert(h.Read(0, out) == 160 && h.Read(190000, out) == 0);
        h.Clear();
        assert(h.Read(190000, out) == 160);
        return 0;
    }
    if (mode == "pcm") {
        assert(spuc::Pcm32To16(INT32_MIN) == INT16_MIN);
        assert(spuc::Pcm32To16(INT32_MAX) == INT16_MAX);
        assert(spuc::Pcm32To16(-65536) == -1);
        assert(spuc::Pcm32To16(0x12340000) == 0x1234);
        assert(spuc::Saturate(40000) == 32767 && spuc::Saturate(-40000) == -32768);
        assert(spuc::ApplyVolume(-32768, 100) == -32768);
        assert(spuc::ApplyVolume(32767, 50) == 16383);
        assert(spuc::ApplyVolume(30000, 200) == 30000);
        assert(spuc::ApplyVolume(30000, -5) == 0);
        return 0;
    }
    DualMicI2sAudioCodec codec;
    codec_ptr = &codec;
    codec.Start();
    assert(codec.input_channels() == 3 && codec.input_reference());
    assert(tx->cfg.slot_cfg.data_bit_width == 16 && tx->cfg.slot_cfg.slot_bit_width == 32);
    assert(rx->cfg.slot_cfg.data_bit_width == 32 && rx->cfg.slot_cfg.slot_mode == 2);
    if (mode.starts_with("read_") || mode == "mmr" || mode == "no_reference" || mode == "backlog" ||
        mode == "gap" || mode == "steady" || mode == "geometry" || mode == "null_dma" ||
        mode == "disable_race" || mode == "partial_failure" || mode == "bad_request") {
        codec.EnableInput(true);
        std::vector<int16_t> data(480, 999);
        if (mode == "read_tick_phase") {
            now = 123;
            produce = false;
            assert(!codec.InputData(data));
            assert(now >= 60000 && now < 70123 && semaphore_waits <= 4);
            assert(rx_enables == 1 && rx_disables == 0);
            return 0;
        }
        if (mode == "read_timeout" || mode == "read_recover") {
            produce = false;
            assert(!codec.InputData(data));
            assert(now == 60000 && codec.GetDiagnostics().rx_timeouts == 1);
            assert(codec.GetDiagnostics().rx_last_failure == 3);
            assert(rx_enables == 1 && rx_disables == 0);
            if (mode == "read_timeout") {
                return 0;
            }
            produce = true;
        }
        if (mode == "geometry" || mode == "null_dma") {
            if (mode == "geometry") {
                event_bytes = 640;
            } else {
                null_dma = true;
            }
            assert(!codec.InputData(data));
            assert(codec.GetDiagnostics().rx_invalid_events == 6);
            assert(codec.GetDiagnostics().rx_last_failure == 4);
            event_bytes = 1280;
            null_dma = false;
        }
        if (mode == "bad_request") {
            std::vector<int16_t> bad(479);
            assert(!codec.InputData(bad));
            assert(codec.GetDiagnostics().rx_last_failure == 2);
        }
        if (mode == "no_reference") {
            emit_ref = false;
        }
        if (mode == "backlog") {
            varying = true;
            AdvanceTo(120000);
            assert(codec.InputData(data));
            CheckMmr(data, 0x1234 + 9);
#if CONFIG_SPUC_ASYNC_CAPTURE
            assert(codec.GetLastInputMetadata().sequence == 9 &&
                   codec.GetLastInputMetadata().end_us == 90000);
#endif
            auto d = codec.GetDiagnostics();
            assert(d.rx_overflows == 8 && d.io_errors == 0);
            assert(driver_overflows == 9 && rx_enables == 1 && rx_disables == 0);
            std::cout << "120ms backlog: recovered; drops=" << d.rx_overflows << " restarts=0\n";
            return 0;
        }
        if (mode == "gap") {
            varying = true;
            assert(codec.InputData(data));  // pending block 2
            AdvanceTo(now + 120000);        // ring contains blocks 11..14
            assert(codec.InputData(data));
            CheckMmr(data, 0x1234 + 11);
#if CONFIG_SPUC_ASYNC_CAPTURE
            assert(codec.GetLastInputMetadata().sequence == 11 &&
                   codec.GetLastInputMetadata().end_us == 110000);
#endif
            assert(codec.GetDiagnostics().rx_discontinuities == 1);
            assert(rx_enables == 1 && rx_disables == 0);
            return 0;
        }
        if (mode == "read_partial") {
            for (int frames : {1, 79, 80, 160, 320, 1}) {
                data.resize(frames * 3);
                assert(codec.InputData(data));
                CheckMmr(data);
            }
            return 0;
        }
        if (mode == "partial_failure") {
            produce_limit = 3;
            data.resize(2880);
            assert(
                !codec.InputData(data));  // Complete MMR block or failure, never partial success.
            produce_limit = UINT32_MAX;
            data.resize(480);
        }
        if (mode == "disable_race") {
            data.resize(3);
            assert(codec.InputData(data));
            late_callback = true;
            codec.EnableInput(false);
            assert(codec.GetDiagnostics().rx_inactive_events == 1);
            mic_left = 0x3456;
            codec.EnableInput(true);
            assert(codec.InputData(data));
            CheckMmr(data, 0x3456);
            return 0;
        }
        int iterations = mode == "steady" ? 1000 : 1;
        for (int i = 0; i < iterations; ++i) {
            assert(codec.InputData(data));
            CheckMmr(data, 0x1234, emit_ref ? played : 0);
        }
#if CONFIG_SPUC_ASYNC_CAPTURE
        if (mode == "mmr" || mode == "steady") {
            auto meta = codec.GetLastInputMetadata();
            assert(meta.valid && meta.sequence > 0 && meta.end_us > 0);
        }
#endif
        auto d = codec.GetDiagnostics();
        if (mode == "steady") {
            assert(d.rx_overflows == 0 && d.rx_discontinuities == 0 && d.io_errors == 0);
            assert(rx_enables == 1 && rx_disables == 0);
        }
        if (!emit_ref) {
            assert(d.reference_missing_frames == 160);
        }
        return 0;
    }
    codec.EnableOutput(true);
    codec.SetOutputVolume(50);
    std::vector<int16_t> data(320, 20000);
    if (mode == "write_partial" || mode == "cancel_partial") {
        tx_chunk = 137;
    }
    if (mode == "write_error") {
        fail_tx = true;
    }
    if (mode == "cancel" || mode == "cancel_partial") {
        cancel_tx = true;
    }
    if (mode == "write_timeout") {
        tx_chunk = 0;
    }
    if (mode == "stale") {
        codec.CancelOutput(1);
    }
    codec.OutputData(data, 0);
    if (mode == "stale") {
        assert(written.empty());
        return 0;
    }
    if (mode == "write_error" || mode == "cancel" || mode == "cancel_partial" ||
        mode == "write_timeout") {
        if (mode == "cancel" || mode == "cancel_partial") {
            codec.FlushOutput();
        }
        assert(preloads >= 4);
        assert(codec.GetDiagnostics().io_errors > 0 || mode == "cancel");
        size_t before = written.size();
        codec.OutputData(data, 0);
        if (mode == "cancel" || mode == "cancel_partial") {
            assert(written.size() == before);
        }
        return 0;
    }
    assert(written.size() == 320 * 4);
    for (size_t i = 0; i < written.size(); i += 2) {
        int16_t value;
        std::memcpy(&value, written.data() + i, 2);
        assert(value == 10000);
    }
    assert(data[0] == 20000 && codec.GetDiagnostics().tx_accepted_frames == 320);
    assert(codec.GetDiagnostics().tx_dma_frames == 0);
    codec.CancelOutput(1);
    codec.FlushOutput();
    assert(preloads == 4);
}
