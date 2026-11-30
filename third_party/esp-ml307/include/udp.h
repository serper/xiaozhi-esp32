// MODIFIED FILE (Apache License 2.0, section 4(b)): changed in the XiaoZhi SPuC Voice
// firmware, 2026, from 78/esp-ml307 3.8.2 (commit dea6251764e696ca52658c552f95db1ff60b7c07).
// Change: Udp::CallbacksQuiesced() added.
// Provenance and the list of modified files: third_party/esp-ml307/VENDORED.md.
#ifndef UDP_H
#define UDP_H

#include "network_error.h"

#include <atomic>
#include <functional>
#include <string>

class Udp {
public:
    virtual ~Udp() = default;
    virtual NetworkResult<> Connect(const std::string& host, int port) = 0;
    virtual void Disconnect() = 0;
    virtual int Send(const std::string& data) = 0;

    virtual void OnMessage(std::function<void(const std::string& data)> callback) {
        message_callback_ = std::move(callback);
    }
    bool connected() const { return connected_; }
    // True when no message callback of a disconnected receiver is running and
    // none can start any more. Transports whose callbacks never outlive
    // Disconnect() keep the default.
    virtual bool CallbacksQuiesced() const { return true; }

protected:
    NetworkResult<> Fail(NetworkError err) {
        last_error_ = err;
        return std::unexpected(err);
    }

    std::function<void(const std::string& data)> message_callback_;
    NetworkError last_error_{};
    // Written by receive tasks / URC callbacks and read by callers.
    std::atomic<bool> connected_ = false;
};

#endif  // UDP_H
