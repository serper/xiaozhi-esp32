// MODIFIED FILE (Apache License 2.0, section 4(b)): changed in the XiaoZhi SPuC Voice
// firmware, 2026, from 78/esp-ml307 3.8.2 (commit dea6251764e696ca52658c552f95db1ff60b7c07).
// Change: receive-task lifecycle: shared Receiver, bounded stop, receiver cap.
// Provenance and the list of modified files: third_party/esp-ml307/VENDORED.md.
#ifndef ESP_UDP_H
#define ESP_UDP_H

#include "udp.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// The receive task re-checks its stop flag at this interval. The fd is never
// closed while the task can still use it (see Receiver), so a stop is noticed
// by this timeout rather than by closing the socket under the task.
#define ESP_UDP_RECEIVE_POLL_MS 100
// Disconnect() waits at most this long for a callback that is already running
// to return. It never waits for the task itself to exit.
#define ESP_UDP_CALLBACK_WAIT_MS 1000
// Hard limit on receivers alive at the same time (each one owns a socket and a
// receive task), including stopped ones that have not finished yet. Connect()
// waits at most ESP_UDP_CONNECT_WAIT_MS for stopped receivers to finish, then
// fails instead of creating more.
#define ESP_UDP_MAX_RECEIVERS 3
#define ESP_UDP_CONNECT_WAIT_MS 300

// Threading: Connect(), Disconnect(), Send(), OnMessage(), CallbacksQuiesced()
// and the destructor are called from one owner context (or externally
// serialized), as MqttProtocol does from the main task. The message callback
// runs on the receive task, from the copy taken by Connect(): OnMessage() after
// Disconnect() never affects a callback that is still running.
class EspUdp : public Udp {
public:
    EspUdp();
    ~EspUdp() override;

    NetworkResult<> Connect(const std::string& host, int port) override;
    void Disconnect() override;
    int Send(const std::string& data) override;
    bool CallbacksQuiesced() const override;

    // Process-wide receiver counters (diagnostics and tests).
    struct Stats {
        int live;          // receivers alive now (connected or still finishing)
        int peak;          // highest value of live
        int stop_timeouts; // Disconnect() returned with a callback still running
        int refused;       // Connect() refused by ESP_UDP_MAX_RECEIVERS
    };
    static Stats GetStats();

private:
    // State shared by this object and one receive task, freed by whichever
    // releases it last: the fd (closed only then, so its number cannot be
    // reused while either side may still pass it to recv()/send()), the stop
    // flags and the callback with everything it captured.
    struct Receiver {
        Receiver();
        ~Receiver();
        int fd = -1;
        TaskHandle_t task = nullptr;
        std::function<void(const std::string& data)> callback;
        std::atomic<bool> running{true};
        std::atomic<bool> in_callback{false};
        std::atomic<bool> failed{false};
    };

    std::shared_ptr<Receiver> receiver_;
    // Receivers stopped while a callback was still running.
    std::vector<std::weak_ptr<Receiver>> stopping_;

    void PruneStopping();
    static void ReceiveTaskEntry(void* arg);
    static void ReceiveLoop(Receiver& r);
};

#endif // ESP_UDP_H
