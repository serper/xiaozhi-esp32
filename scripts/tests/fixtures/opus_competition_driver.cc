// Production task with a held encoder, bounded queues, and a concurrent PCM consumer.
#include <time.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
using namespace std::chrono_literals;
#if CONFIG_SPUC_TX_TRACE
#include "audio/stream_trace_model.h"
static int64_t esp_timer_get_time() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
namespace stream_trace {
static Model model;
static std::mutex trace_lock;
static void Record(Kind k, uint32_t value = 0, uint32_t aux = 0) {
    std::lock_guard l(trace_lock);
    model.Record(k, esp_timer_get_time(), value, aux);
}
}  // namespace stream_trace
#endif
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
constexpr int OPUS_FRAME_DURATION_MS = 60, MAX_DECODE_PACKETS_IN_QUEUE = 20;
constexpr int MAX_PLAYBACK_TASKS_IN_QUEUE = 2, MAX_SEND_PACKETS_IN_QUEUE = 40;
constexpr int ESP_AUDIO_ERR_OK = 0, ESP_AUDIO_DEC_RECOVERY_NONE = 0;
struct AudioStreamPacket {
    std::vector<uint8_t> payload{1};
    int sample_rate = 16000, frame_duration = 60;
    uint32_t timestamp = 0, playback_id = 0, media_position_ms = 0;
};
enum AudioTaskType {
    kAudioTaskTypeDecodeToPlaybackQueue,
    kAudioTaskTypeEncodeToSendQueue,
    kAudioTaskTypeEncodeToTestingQueue
};
struct AudioTask {
    AudioTaskType type = kAudioTaskTypeEncodeToSendQueue;
    uint32_t timestamp = 0, playback_id = 0, media_position_ms = 0;
    std::vector<int16_t> pcm;
};
struct esp_audio_dec_in_raw_t {
    uint8_t* buffer;
    uint32_t len;
    int consumed, frame_recover;
};
struct esp_audio_dec_out_frame_t {
    uint8_t* buffer;
    uint32_t len, decoded_size;
};
struct esp_audio_dec_info_t {};
struct esp_audio_enc_in_frame_t {
    uint8_t* buffer;
    uint32_t len;
};
struct esp_audio_enc_out_frame_t {
    uint8_t* buffer;
    uint32_t len, encoded_bytes;
};
static std::mutex gate;
static std::condition_variable cv;
static bool entered = false, release_encoder = false;
static int64_t encoder_wall_ns = 0, encoder_cpu_ns = 0;
static int64_t Cpu() {
    timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
static int esp_opus_dec_decode(void*, esp_audio_dec_in_raw_t*, esp_audio_dec_out_frame_t* out,
                               esp_audio_dec_info_t*) {
    out->decoded_size = 1920;
    return 0;
}
static int esp_opus_enc_process(void*, esp_audio_enc_in_frame_t*, esp_audio_enc_out_frame_t* out) {
    auto wall = std::chrono::steady_clock::now();
    auto cpu = Cpu();
    std::unique_lock lock(gate);
    entered = true;
    cv.notify_all();
    cv.wait(lock, [] { return release_encoder; });
    encoder_cpu_ns = Cpu() - cpu;
    encoder_wall_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now() - wall)
                          .count();
    out->encoded_bytes = 1;
    return 0;
}
static void esp_ae_rate_cvt_get_max_out_sample_num(void*, size_t, uint32_t* out) { *out = 960; }
static void esp_ae_rate_cvt_process(void*, const int16_t*, size_t, int16_t*, uint32_t* out) {
    *out = 960;
}
using esp_ae_sample_t = int16_t*;
struct Codec {
    int output_sample_rate() { return 16000; }
};
struct TestingQueue {
    bool push_back(std::unique_ptr<AudioStreamPacket>) { return true; }
};
class AudioService {
public:
    std::mutex audio_queue_mutex_, decoder_mutex_;
    std::condition_variable audio_queue_cv_;
    std::deque<std::unique_ptr<AudioStreamPacket>> audio_decode_queue_, audio_send_queue_;
    std::deque<AudioTask> audio_playback_queue_, audio_encode_queue_;
    TestingQueue audio_testing_queue_;
    std::atomic<bool> service_stopped_{false};
    uint32_t playback_generation_ = 0;
    bool decode_in_flight_ = false, playback_drained_notified_ = false;
    void* opus_decoder_ = this;
    void* opus_encoder_ = this;
    void* output_resampler_ = nullptr;
    int decoder_frame_size_ = 960, decoder_sample_rate_ = 16000;
    size_t encoder_frame_size_ = 960, encoder_outbuf_size_ = 256;
    Codec codec;
    Codec* codec_ = &codec;
    struct {
        int decode_count = 0, encode_count = 0;
    } debug_statistics_;
    struct {
        std::function<void()> on_playback_drained, on_send_queue_available,
            on_audio_testing_queue_full;
    } callbacks_;
    void SetDecodeSampleRate(int, int) {}
    bool MarkPlaybackDrainedLocked() { return false; }
    void OpusCodecTask();
    bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket>, bool wait = false);
};
// @METHODS@
static void Wait(auto pred) {
    for (int i = 0; i < 2000 && !pred(); ++i)
        std::this_thread::sleep_for(1ms);
    assert(pred());
}
int main() {
    AudioService e;
    e.audio_decode_queue_.push_back(std::make_unique<AudioStreamPacket>());
    AudioTask task;
    task.pcm.resize(960);
    e.audio_encode_queue_.push_back(std::move(task));
    std::atomic<int> consumed{0};
    std::atomic<bool> compete{true};
    std::thread competing([&] {
        while (compete.load(std::memory_order_relaxed))
            std::atomic_signal_fence(std::memory_order_seq_cst);
    });
    std::thread consumer([&] {
        std::unique_lock l(e.audio_queue_mutex_);
        while (!e.service_stopped_) {
            e.audio_queue_cv_.wait(
                l, [&] { return e.service_stopped_ || !e.audio_playback_queue_.empty(); });
            if (!e.audio_playback_queue_.empty()) {
                e.audio_playback_queue_.pop_front();
                ++consumed;
                e.audio_queue_cv_.notify_all();
            }
        }
    });
    std::thread worker([&] { e.OpusCodecTask(); });
    {
        std::unique_lock l(gate);
        cv.wait(l, [] { return entered; });
    }
    Wait([&] { return consumed == 1; });
    for (int i = 0; i < 20; ++i)
        assert(e.PushPacketToDecodeQueue(std::make_unique<AudioStreamPacket>()));
    assert(!e.PushPacketToDecodeQueue(std::make_unique<AudioStreamPacket>()));
    std::this_thread::sleep_for(125ms);
    {
        std::lock_guard l(e.audio_queue_mutex_);
        assert(e.audio_decode_queue_.size() == 20);
        assert(e.debug_statistics_.decode_count == 1);
        assert(e.audio_playback_queue_.empty());
    }
    {
        std::lock_guard l(gate);
        release_encoder = true;
    }
    cv.notify_all();
    Wait([&] { return consumed == 21; });
    {
        std::lock_guard l(e.audio_queue_mutex_);
        e.service_stopped_ = true;
        e.audio_queue_cv_.notify_all();
    }
    worker.join();
    consumer.join();
    compete = false;
    competing.join();
    assert(encoder_wall_ns >= 125000000 && encoder_cpu_ns < encoder_wall_ns / 2);
    std::cout << "decode_available_not_serviced_ms>=125 queue=20 rejected=1 recovered_pcm="
              << consumed << " encoder_wall_ns=" << encoder_wall_ns
              << " encoder_cpu_ns=" << encoder_cpu_ns << "\n";
}
