// MODIFIED FILE (Apache License 2.0, section 4(b)): changed in the XiaoZhi SPuC Voice
// firmware, 2026, from 78/esp-ml307 3.8.2 (commit dea6251764e696ca52658c552f95db1ff60b7c07).
// Change: receive-task lifecycle: shared Receiver, bounded stop, receiver cap.
// Provenance and the list of modified files: third_party/esp-ml307/VENDORED.md.
#include "esp_udp.h"
#include "esp_resolve.h"

#include <esp_log.h>
#include <unistd.h>
#include <cstring>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <errno.h>

static const char *TAG = "EspUdp";

namespace {
std::atomic<int> g_live{0}, g_peak{0}, g_stop_timeouts{0}, g_refused{0};
}  // namespace

// Lifecycle (see docs/esp32s3-voice-transport-lifecycle.md in the application):
//  - The receive task owns one reference to its Receiver; this object owns the
//    other while connected. Nothing the task can reach is freed before the task
//    has released its reference: no use-after-free if the task outlives us.
//  - The fd is closed only by ~Receiver, i.e. after both sides stopped using
//    it, so the number cannot be reused under a pending recv()/send().
//  - Disconnect() only raises the stop flag and waits (bounded) for a callback
//    that is already running. With the Dekker pair running/in_callback (seq_cst)
//    no callback can start after Disconnect() has observed in_callback == false.

EspUdp::Receiver::Receiver() {
    const int live = g_live.fetch_add(1) + 1;
    int peak = g_peak.load();
    while (live > peak && !g_peak.compare_exchange_weak(peak, live)) {
    }
}

EspUdp::Receiver::~Receiver() {
    if (fd != -1) {
        close(fd);
    }
    g_live.fetch_sub(1);
}

EspUdp::Stats EspUdp::GetStats() {
    return {g_live.load(), g_peak.load(), g_stop_timeouts.load(), g_refused.load()};
}

void EspUdp::PruneStopping() {
    std::erase_if(stopping_, [](const std::weak_ptr<Receiver>& weak) {
        auto r = weak.lock();
        return r == nullptr || !r->in_callback.load(std::memory_order_seq_cst);
    });
}

EspUdp::EspUdp() = default;

EspUdp::~EspUdp() {
    Disconnect();
}

NetworkResult<> EspUdp::Connect(const std::string& host, int port) {
    // Also retires the receiver left behind by a receive failure.
    Disconnect();

    auto server_addr = EspResolveIpv4(host, port);
    if (!server_addr) {
        ESP_LOGE(TAG, "Failed to resolve %s", host.c_str());
        return Fail(server_addr.error());
    }

    // Bounded resources: stopped receivers normally finish within one poll period.
    TickType_t waited = 0;
    const TickType_t limit = pdMS_TO_TICKS(ESP_UDP_CONNECT_WAIT_MS);
    while (g_live.load() >= ESP_UDP_MAX_RECEIVERS && waited < limit) {
        vTaskDelay(1);
        ++waited;
    }
    if (g_live.load() >= ESP_UDP_MAX_RECEIVERS) {
        g_refused.fetch_add(1);
        ESP_LOGE(TAG, "Too many UDP receivers alive (%d); refusing to connect", g_live.load());
        return Fail(NetworkError::FromErrno(ENFILE));
    }

    auto receiver = std::make_shared<Receiver>();
    receiver->fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (receiver->fd < 0) {
        ESP_LOGE(TAG, "Failed to create socket");
        receiver->fd = -1;
        return Fail(NetworkError::FromErrno(errno));
    }

    struct timeval receive_timeout = {
        .tv_sec = ESP_UDP_RECEIVE_POLL_MS / 1000,
        .tv_usec = (ESP_UDP_RECEIVE_POLL_MS % 1000) * 1000,
    };
    int ret = setsockopt(receiver->fd, SOL_SOCKET, SO_RCVTIMEO, &receive_timeout, sizeof(receive_timeout));
    if (ret == 0) {
        ret = connect(receiver->fd, reinterpret_cast<const struct sockaddr*>(&*server_addr), sizeof(*server_addr));
    }
    if (ret < 0) {
        auto err = NetworkError::FromErrno(errno);
        ESP_LOGE(TAG, "Failed to connect to %s:%d: %s", host.c_str(), port, err.ToString().c_str());
        return Fail(err);  // ~Receiver closes the fd
    }

    receiver->callback = message_callback_;
    // The task's own reference, handed over through the task argument.
    auto* task_ref = new std::shared_ptr<Receiver>(receiver);
    BaseType_t rc = xTaskCreate(ReceiveTaskEntry, "udp_receive", 3072, task_ref, 1, &receiver->task);
    if (rc != pdPASS) {
        ESP_LOGE(TAG, "Failed to create receive task");
        delete task_ref;
        return Fail(NetworkError::FromErrno(ENOMEM));
    }
    receiver_ = std::move(receiver);
    connected_ = true;
    return {};
}

void EspUdp::Disconnect() {
    connected_ = false;
    PruneStopping();
    std::shared_ptr<Receiver> r = std::move(receiver_);
    if (r == nullptr) {
        return;
    }
    r->running.store(false, std::memory_order_seq_cst);
    if (r->task != nullptr && r->task == xTaskGetCurrentTaskHandle()) {
        // Called from our own callback: it is running now, do not wait for it.
        stopping_.push_back(r);
        return;
    }
    // Bounded wait for a callback that is already running; none can start now.
    TickType_t waited = 0;
    const TickType_t limit = pdMS_TO_TICKS(ESP_UDP_CALLBACK_WAIT_MS);
    while (r->in_callback.load(std::memory_order_seq_cst) && waited < limit) {
        vTaskDelay(1);
        ++waited;
    }
    if (r->in_callback.load(std::memory_order_seq_cst)) {
        g_stop_timeouts.fetch_add(1);
        ESP_LOGE(TAG, "Receive callback still running after %d ms; its state stays alive",
                 ESP_UDP_CALLBACK_WAIT_MS);
        stopping_.push_back(r);
    }
    // r released here. If the task still runs (blocked in recv() until the next
    // poll, or in a callback), it keeps the Receiver alive and frees it on exit.
}

bool EspUdp::CallbacksQuiesced() const {
    for (const auto& weak : stopping_) {
        auto r = weak.lock();
        if (r != nullptr && r->in_callback.load(std::memory_order_seq_cst)) {
            return false;
        }
    }
    return true;
}

int EspUdp::Send(const std::string& data) {
    const std::shared_ptr<Receiver>& r = receiver_;
    if (r == nullptr || r->failed.load(std::memory_order_relaxed)) {
        ESP_LOGE(TAG, "Not connected");
        return -1;
    }

    int ret = send(r->fd, data.data(), data.size(), 0);
    if (ret <= 0) {
        ESP_LOGE(TAG, "Send failed: ret=%d, errno=%d", ret, errno);
    }
    return ret;
}

void EspUdp::ReceiveTaskEntry(void* arg) {
    {
        auto* task_ref = static_cast<std::shared_ptr<Receiver>*>(arg);
        std::shared_ptr<Receiver> r = std::move(*task_ref);
        delete task_ref;
        ReceiveLoop(*r);
        // r released here; if it is the last reference, ~Receiver closes the
        // fd and destroys the callback (and what it captured) on this task.
    }
    vTaskDelete(NULL);
}

void EspUdp::ReceiveLoop(Receiver& r) {
    std::string data;
    while (r.running.load(std::memory_order_seq_cst)) {
        data.resize(1500);
        int ret = recv(r.fd, data.data(), data.size(), 0);
        if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }
        if (ret < 0) {
            if (r.running.load(std::memory_order_relaxed)) {
                ESP_LOGE(TAG, "UDP receive failed: errno=%d", errno);
            }
            r.failed.store(true, std::memory_order_relaxed);
            break;
        }
        if (ret == 0) {
            // Empty datagrams are valid and do not close a UDP socket
            continue;
        }

        // Dekker with Disconnect(): publish "in callback", then re-check the stop flag.
        r.in_callback.store(true, std::memory_order_seq_cst);
        if (!r.running.load(std::memory_order_seq_cst)) {
            r.in_callback.store(false, std::memory_order_seq_cst);
            break;
        }
        if (r.callback) {
            data.resize(ret);
            r.callback(data);
        }
        r.in_callback.store(false, std::memory_order_seq_cst);
    }
}
