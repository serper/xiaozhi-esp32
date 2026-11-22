#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <vector>

#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define pdMS_TO_TICKS(x) (x)
constexpr int pdFALSE = 0, OPUS_FRAME_DURATION_MS = 60;
using EventBits_t = unsigned;
constexpr EventBits_t AS_EVENT_AUDIO_TESTING_RUNNING = 1, AS_EVENT_WAKE_WORD_RUNNING = 2,
                      AS_EVENT_AUDIO_PROCESSOR_RUNNING = 4, AS_EVENT_AUDIO_INPUT_STOP_REQUEST = 16;
constexpr int kAudioTaskTypeEncodeToTestingQueue = 0;
static int pause_ms = 0;
static void vTaskDelay(int ms) { pause_ms += ms; }
static EventBits_t xEventGroupWaitBits(int, EventBits_t, int, int, int) {
    return AS_EVENT_AUDIO_PROCESSOR_RUNNING;
}
static constexpr int portMAX_DELAY = -1;
static EventBits_t xEventGroupGetBits(int) { return AS_EVENT_AUDIO_PROCESSOR_RUNNING; }
static void xEventGroupClearBits(int, EventBits_t) {}

struct Metadata {};
struct Codec {
    Metadata GetLastInputMetadata() const { return {}; }
    bool enabled = true;  // RX was already serving WakeNet before entering listening.
    int channels = 3, disables = 0;
    bool input_enabled() const { return enabled; }
    int input_channels() const { return channels; }
    void EnableInput(bool value) {
        enabled = value;
        disables += !value;
    }
} codec;
struct Engine {
    int fed = 0, first_sample = 0;
    void Feed(std::vector<int16_t>&& data, Metadata) { Feed(std::move(data)); }
    void Feed(std::vector<int16_t>&& data) {
        if (fed++ == 0) {
            first_sample = data[0];
        }
    }
};
class AudioService {
public:
    void AudioInputTask();
    int event_group_ = 0;
    std::atomic<bool> service_stopped_{false}, audio_input_need_warmup_{true};
    Codec* codec_ = &codec;
    Engine* audio_engine_ = &engine;
    Engine engine;
    std::mutex audio_queue_mutex_;
    struct {
        bool full() const { return false; }
    } audio_testing_queue_;
    int reads = 0;
    std::atomic<uint32_t> discarded_inactive_{0}, discarded_warmup_{0};
    bool ReadAudioData(std::vector<int16_t>& data, int rate, int samples) {
        assert(rate == 16000 && samples == 160);
        data.assign(samples * codec.channels, ++reads);
        if (reads == 17) {
            service_stopped_ = true;
        }
        return true;
    }
    void EnableAudioTesting(bool) {}
    void PushTaskToEncodeQueue(int, std::vector<int16_t>&&) {}
};

// @METHOD@

int main(int argc, char** argv) {
    assert(argc == 2);
    codec.channels = std::atoi(argv[1]);
    AudioService service;
    service.AudioInputTask();
    std::cout << "channels=" << codec.channels << " reads=" << service.reads
              << " warmup_pause_ms=" << pause_ms << " fed=" << service.engine.fed
              << " first=" << service.engine.first_sample << "\n";
    assert(pause_ms == 0);
    assert(service.reads == 17 && service.engine.fed == 5);
    assert(service.engine.first_sample == 13);  // Discard exactly 1920 frames, not 1920 values.
    assert(codec.disables == 1);                // Only the final service stop, never warm-up.
}
