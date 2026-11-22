#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#include "audio/mmr_ingress.h"
using namespace std::chrono_literals;
using EventBits_t = unsigned;
using TaskHandle_t = int;
using portMUX_TYPE = std::mutex;
#define portENTER_CRITICAL(p) (p)->lock()
#define portEXIT_CRITICAL(p) (p)->unlock()
#define pdMS_TO_TICKS(ms) ((ms) / 10)
constexpr int pdTRUE = 1;
static std::atomic<int64_t> now_us{10000};
static int64_t esp_timer_get_time() { return now_us; }
static unsigned xEventGroupGetBits(int) { return 1 | 2; }
struct StopFetch {};
static int fetch_loops = 0;
static void xEventGroupWaitBits(int, unsigned, int, int, int) {
    if (fetch_loops++)
        throw StopFetch{};
}
constexpr int pdFALSE = 0, portMAX_DELAY = -1, ESP_FAIL = -1;
constexpr bool kUseAfeForVoiceProcessing = true;
struct Result {
    int ret_value = 0;
};
static std::function<void()> during_fetch;

static void xTaskNotifyGive(int) {}
static void ulTaskNotifyTake(int, int) { std::this_thread::sleep_for(1ms); }
static void vTaskDelay(int) { std::this_thread::sleep_for(1ms); }
static void vTaskSuspend(void*) {}
struct FakeAfe {
    int resets = 0;
    void reset_buffer(void*) { ++resets; }
    Result* fetch_with_delay(void*, int timeout) {
        assert(timeout == 2);
        if (during_fetch)
            during_fetch();
        static Result r;
        return &r;
    }
} afe;
class AfeAudioEngine {
public:
    static constexpr unsigned kAfeActive = 1, kVoiceProcessingEnabled = 2, kWakeWordEnabled = 4;
    audio_ingress::Queue queue;
    audio_ingress::Queue* ingress_ = &queue;
    std::mutex ingress_lock_, input_buffer_mutex_, gate_lock;
    std::condition_variable gate_cv;
    std::vector<int16_t> input_buffer_;
    int event_group_ = 0, ingress_task_ = 1;
    std::atomic<bool> ingress_stop_{false}, ingress_exited_{false}, reset_pending_{false},
        output_reset_pending_{false};
    std::atomic<uint32_t> control_generation_{0};
    FakeAfe* afe_iface_ = &afe;
    void* afe_data_ = nullptr;
    bool backend_entered = false, release = false;
    int calls = 0, rejected_inflight = 0;
    std::vector<int> emitted;
    void Feed(std::vector<int16_t>&&, AudioInputMetadata);
    void ResetInputSession();
    bool IngressCurrent(uint32_t);
    AudioIngressDiagnostics GetInputDiagnostics();
    void IngressTask();
    void ApplyPendingReset();
    void ProcessingTask();
    std::atomic<bool> afe_control_dirty_{false};
    bool is_speaking_ = false;
    int voice_results = 0;
    void ApplyAfeControls() {}
    void HandleWakeWordResult(Result*) {}
    void HandleVoiceResult(Result*) { ++voice_results; }
    void FeedSynchronous(std::vector<int16_t>&& data, uint32_t generation) {
        std::unique_lock input(input_buffer_mutex_);
        int seq = data[0];
        for (int i = 0; i < 160; ++i) {
            assert(data[3 * i] == seq && data[3 * i + 1] == -seq && data[3 * i + 2] == 1000 + seq);
        }
        std::unique_lock gate(gate_lock);
        if (calls++ == 0) {
            backend_entered = true;
            gate_cv.notify_all();
            gate_cv.wait(gate, [&] { return release; });
        }
        if (IngressCurrent(generation))
            emitted.push_back(seq);
        else
            ++rejected_inflight;
        gate_cv.notify_all();
    }
};
// @METHODS@
static std::vector<int16_t> Pcm(int seq) {
    std::vector<int16_t> data(480);
    for (int i = 0; i < 160; ++i) {
        data[3 * i] = seq;
        data[3 * i + 1] = -seq;
        data[3 * i + 2] = 1000 + seq;
    }
    return data;
}
static void Wait(auto predicate) {
    for (int i = 0; i < 2000 && !predicate(); ++i)
        std::this_thread::sleep_for(1ms);
    assert(predicate());
}
int main() {
    for (int stall : {70800, 125000}) {
        now_us = 10000;
        AfeAudioEngine e;
        auto data = Pcm(1);
        e.Feed(std::move(data), {10000, 1, true});
        std::thread worker([&] { e.IngressTask(); });
        {
            std::unique_lock gate(e.gate_lock);
            e.gate_cv.wait(gate, [&] { return e.backend_entered; });
        }
        // Producer executes the real nonblocking Feed while the real worker is held in ESP-SR shim.
        for (int n = 2; n <= stall / 10000 + 1; ++n) {
            now_us = n * 10000;
            data = Pcm(n);
            e.Feed(std::move(data), {n * 10000, unsigned(n), true});
        }
        assert(e.GetInputDiagnostics().accepted == unsigned(stall / 10000 + 1));
        {
            std::lock_guard gate(e.gate_lock);
            e.release = true;
        }
        e.gate_cv.notify_all();
        Wait([&] { return e.GetInputDiagnostics().depth == 0; });
        e.ingress_stop_ = true;
        worker.join();
        assert(e.ingress_exited_ && e.GetInputDiagnostics().dropped == 0);
        assert(std::is_sorted(e.emitted.begin(), e.emitted.end()));
    }
    now_us = 10000;
    AfeAudioEngine e;
    auto data = Pcm(1);
    e.Feed(std::move(data), {10000, 1, true});
    std::thread worker([&] { e.IngressTask(); });
    {
        std::unique_lock gate(e.gate_lock);
        e.gate_cv.wait(gate, [&] { return e.backend_entered; });
    }
    now_us = 20000;
    e.ResetInputSession();
    // Reset must not deadlock behind an in-flight feed; fetch is free to drain it.
    e.ApplyPendingReset();
    assert(e.reset_pending_ && afe.resets == 0);
    data = Pcm(2);
    e.Feed(std::move(data), {15000, 2, true});
    assert(e.GetInputDiagnostics().rejected == 1);
    now_us = 30000;
    data = Pcm(3);
    e.Feed(std::move(data), {30000, 3, true});
    {
        std::lock_guard gate(e.gate_lock);
        e.release = true;
    }
    e.gate_cv.notify_all();
    Wait([&] {
        std::lock_guard gate(e.gate_lock);
        return e.rejected_inflight == 1;
    });
    e.ApplyPendingReset();
    assert(!e.reset_pending_ && afe.resets == 1);
    Wait([&] {
        std::lock_guard gate(e.gate_lock);
        return !e.emitted.empty();
    });
    // A sequence gap must reset accumulated PCM before processing the next span.
    now_us = 50000;
    data = Pcm(5);
    e.Feed(std::move(data), {50000, 5, true});
    Wait([&] { return e.reset_pending_.load(); });
    e.ApplyPendingReset();
    Wait([&] {
        std::lock_guard gate(e.gate_lock);
        return e.emitted.size() == 2;
    });
    assert(e.GetInputDiagnostics().discontinuities == 1);
    e.ingress_stop_ = true;
    worker.join();
    assert(e.emitted[0] == 3 && e.emitted[1] == 5);
    // Exercise the real fetch-generation gates, including a reset arriving after
    // ApplyPendingReset but during a blocking fetch.
    for (int kind = 0; kind < 3; ++kind) {
        AfeAudioEngine f;
        fetch_loops = 0;
        during_fetch = [&] {
            if (kind == 1)
                f.ResetInputSession();
            if (kind == 2)
                f.reset_pending_ = true;
        };
        try {
            f.ProcessingTask();
        } catch (const StopFetch&) {
        }
        assert(f.voice_results == (kind == 0 ? 1 : 0));
    }
    during_fetch = {};
}
