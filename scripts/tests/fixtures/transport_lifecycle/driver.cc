// Transport lifecycle scenarios against the production EspUdp/EspTcp sources (renamed socket
// calls, fake sockets, FreeRTOS stubs). Built twice by test_transport_lifecycle.py:
//   * TRANSPORT_FIXED: the vendored, patched third_party/esp-ml307 (EspUdp lifecycle fix);
//   * otherwise: the upstream 3.8.2 EspUdp sources kept verbatim under upstream/.
// EspTcp is upstream in both builds (not fixed). One scenario per process: a scenario that
// reproduces a defect is expected to die under AddressSanitizer (heap-use-after-free) or to
// print the defect; the test checks which.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "esp_log.h"
#include "esp_tcp.h"
#include "esp_udp.h"
#include "fake_net.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "receive_gate.h"

// Same value as MQTT_RX_GATE_CLOSE_WAIT_MS; the stubs scale it to 200 ms of test time.
#define MODEL_GATE_CLOSE_WAIT_MS 2000

NetworkError NetworkError::FromErrno(int err) { return {NetworkErrc::Unknown, err}; }
const char* NetworkError::Name() const { return "NetworkError"; }
const char* NetworkError::Message() const { return ""; }
std::string NetworkError::ToString() const { return std::to_string(static_cast<int>(code)); }

#define CHECK(...)                                                                               \
    do {                                                                                         \
        if (!(__VA_ARGS__)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
            std::abort();                                                                        \
        }                                                                                        \
    } while (0)

namespace {

using Clock = std::chrono::steady_clock;

struct Gate {
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    void Wait() {
        std::unique_lock<std::mutex> l(m);
        cv.wait(l, [&] { return open; });
    }
    void Open() {
        std::lock_guard<std::mutex> l(m);
        open = true;
        cv.notify_all();
    }
};

bool WaitFor(const std::function<bool()>& pred, int real_ms) {
    const auto end = Clock::now() + std::chrono::milliseconds(real_ms);
    while (Clock::now() < end) {
        if (pred())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

int ElapsedMs(Clock::time_point t0) {
    return int(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count());
}

void Finish(const char* name) {
    // Every receive task must have finished and released what it owned.
    CHECK(host_rtos::wait_no_tasks(3000));
    CHECK(fakenet::OpenSockets() == 0);
    CHECK(fakenet::BadCloses() == 0);
    CHECK(host_rtos::live_event_groups() == 0);
#if TRANSPORT_FIXED
    CHECK(EspUdp::GetStats().live == 0);
#endif
    std::printf("%s: ok\n", name);
    std::fflush(stdout);
}

// ---- EspUdp ----

void NormalClose() {
    std::atomic<int> got{0};
    {
        auto udp = std::make_unique<EspUdp>();
        udp->OnMessage([&](const std::string&) { ++got; });
        CHECK(udp->Connect("server", 1234).has_value());
        const int fd = fakenet::LastSocket();
        for (int i = 0; i < 5; ++i)
            CHECK(fakenet::Deliver(fd, "datagram"));
        CHECK(WaitFor([&] { return got == 5; }, 2000));
        CHECK(udp->Send("up") > 0);
    }
    CHECK(host_log::count("Failed to wait") == 0 && host_log::count("still running") == 0);
    Finish("normal_close");
}

void RecvTimeout() {
    std::atomic<int> got{0};
    {
        auto udp = std::make_unique<EspUdp>();
        udp->OnMessage([&](const std::string&) { ++got; });
        CHECK(udp->Connect("server", 1234).has_value());
        const int fd = fakenet::LastSocket();
        std::this_thread::sleep_for(std::chrono::milliseconds(350));  // several receive timeouts
        CHECK(got == 0 && host_rtos::live_tasks() == 1);
        CHECK(fakenet::Deliver(fd, "late"));
        CHECK(WaitFor([&] { return got == 1; }, 2000));
    }
    Finish("recv_timeout");
}

// The callback blocks longer than Disconnect() waits (10 s on the target in the original code).
void WaitExpiry() {
    Gate gate;
    std::atomic<int> got{0}, entered{0};
    auto udp = std::make_unique<EspUdp>();
    udp->OnMessage([&](const std::string&) {
        ++got;
        if (entered++ == 0)
            gate.Wait();
    });
    CHECK(udp->Connect("server", 1234).has_value());
    const int fd = fakenet::LastSocket();
    CHECK(fakenet::Deliver(fd, "a"));
    CHECK(WaitFor([&] { return entered == 1; }, 2000));
    const auto t0 = Clock::now();
    udp.reset();  // Disconnect() + destruction while the callback runs
    const int ms = ElapsedMs(t0);
#if TRANSPORT_FIXED
    CHECK(ms < 600);  // bounded by ESP_UDP_CALLBACK_WAIT_MS (1 s target = 100 ms here)
    CHECK(host_log::count("still running") == 1);
    CHECK(fakenet::IsOpen(fd));  // the task still owns its fd
    CHECK(fakenet::OpenSockets() == 1);
    fakenet::Deliver(fd, "b");  // must not reach the callback any more
#else
    CHECK(host_log::count("Failed to wait") == 1);
    std::printf("wait_expiry: original join expired after %d ms (10 s target); object freed\n", ms);
    std::fflush(stdout);
#endif
    gate.Open();  // original: the task now returns into the freed object
    CHECK(host_rtos::wait_no_tasks(3000));
    CHECK(got == 1);
    Finish("wait_expiry");
}

#if TRANSPORT_FIXED
void BlockedCallbackQuiesce() {
    Gate gate;
    std::atomic<int> got{0}, entered{0};
    auto udp = std::make_shared<EspUdp>();
    udp->OnMessage([&](const std::string&) {
        ++got;
        if (entered++ == 0)
            gate.Wait();
    });
    CHECK(udp->Connect("server", 1234).has_value());
    const int fd = fakenet::LastSocket();
    CHECK(fakenet::Deliver(fd, "a"));
    CHECK(WaitFor([&] { return entered == 1; }, 2000));
    for (int i = 0; i < 3; ++i)
        fakenet::Deliver(fd, "queued");
    udp->Disconnect();
    CHECK(!udp->CallbacksQuiesced());
    CHECK(udp->Send("x") < 0);  // disconnected
    gate.Open();
    CHECK(WaitFor([&] { return udp->CallbacksQuiesced(); }, 2000));
    CHECK(host_rtos::wait_no_tasks(3000));
    CHECK(got == 1);  // no callback started after Disconnect()
    udp.reset();
    Finish("blocked_callback_quiesce");
}
#endif

void ReopenImmediately() {
    std::atomic<int> gen1{0}, gen2{0}, late{0};
    std::atomic<bool> stopped{false};
    auto udp1 = std::make_shared<EspUdp>();
    udp1->OnMessage([&](const std::string&) {
        if (stopped)
            ++late;
        ++gen1;
    });
    CHECK(udp1->Connect("server", 1234).has_value());
    const int fd1 = fakenet::LastSocket();
    CHECK(fakenet::Deliver(fd1, "a"));
    CHECK(WaitFor([&] { return gen1 == 1; }, 2000));
    udp1->Disconnect();
    stopped = true;
    auto udp2 = std::make_shared<EspUdp>();
    udp2->OnMessage([&](const std::string&) { ++gen2; });
    CHECK(udp2->Connect("server", 1234).has_value());
    const int fd2 = fakenet::LastSocket();
    for (int i = 0; i < 20; ++i) {
        if (fd1 != fd2)
            fakenet::Deliver(fd1, "stale");  // only while the old task still owns it
        fakenet::Deliver(fd2, "b");
    }
    CHECK(WaitFor([&] { return gen2 == 20; }, 2000));
    CHECK(late == 0);
    udp1.reset();
    udp2.reset();
    Finish("reopen_immediately");
}

// gen1 is disconnected while its callback runs (short); then gen2 runs while gen1's task may
// still be alive: gen1 never calls back again.
void TwoGenerations() {
    std::atomic<int> gen1{0}, gen2{0}, late{0};
    std::atomic<bool> in_cb{false}, stopped{false};
    auto udp1 = std::make_shared<EspUdp>();
    udp1->OnMessage([&](const std::string&) {
        if (stopped)
            ++late;
        in_cb = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        ++gen1;
        in_cb = false;
    });
    CHECK(udp1->Connect("server", 1234).has_value());
    const int fd1 = fakenet::LastSocket();
    for (int i = 0; i < 10; ++i)
        fakenet::Deliver(fd1, "a");
    CHECK(WaitFor([&] { return in_cb.load(); }, 2000));
    udp1->Disconnect();  // waits for the running callback (30 ms < 100 ms bound)
    stopped = true;
#if TRANSPORT_FIXED
    CHECK(udp1->CallbacksQuiesced());
#endif
    auto udp2 = std::make_shared<EspUdp>();
    udp2->OnMessage([&](const std::string&) { ++gen2; });
    CHECK(udp2->Connect("server", 1234).has_value());
    const int fd2 = fakenet::LastSocket();
    for (int i = 0; i < 10; ++i) {
        if (fd1 != fd2)
            fakenet::Deliver(fd1, "stale");
        fakenet::Deliver(fd2, "b");
    }
    CHECK(WaitFor([&] { return gen2 == 10; }, 2000));
    CHECK(late == 0);
    udp1.reset();
    udp2.reset();
    Finish("two_generations");
}

// F2: the receive task is preempted after reading its fd number and before entering recv();
// meanwhile the socket is closed and "another service" opens a socket.
void FdReuse(bool foreign_has_data) {
    std::atomic<int> got{0};
    std::atomic<bool> armed{false}, paused{false};
    Gate resume;
    auto udp = std::make_unique<EspUdp>();
    udp->OnMessage([&](const std::string&) { ++got; });
    CHECK(udp->Connect("server", 1234).has_value());
    const int fd = fakenet::LastSocket();
    fakenet::SetRecvEntryHook([&](int) {
        if (host_rtos::current() != nullptr && armed.exchange(false)) {
            paused = true;
            resume.Wait();
        }
    });
    armed = true;
    CHECK(WaitFor([&] { return paused.load(); }, 2000));
    int foreign = -1;
    std::thread other([&] {
        WaitFor([&] { return !fakenet::IsOpen(fd); }, 300);
        foreign = fakenet::OpenForeign();
        if (foreign_has_data)
            fakenet::Deliver(foreign, "foreign-data");
        resume.Open();
    });
    udp.reset();
    other.join();
    fakenet::SetRecvEntryHook(nullptr);
    std::printf("fd_reuse: own=%d foreign=%d stolen=%d\n", fd, foreign, fakenet::Stolen());
    std::fflush(stdout);
    if (!foreign_has_data) {
        // original: the old task blocks in recv() on the foreign socket (no timeout), the join
        // expires and the object is freed; closing the foreign socket wakes the task into it.
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        fakenet::CloseForeign(foreign);
    }
    CHECK(host_rtos::wait_no_tasks(3000));
#if TRANSPORT_FIXED
    CHECK(foreign != fd);
    CHECK(fakenet::Stolen() == 0);
#endif
    fakenet::CloseForeign(foreign);
    Finish(foreign_has_data ? "fd_reuse" : "fd_reuse_block");
}

// ---- MqttProtocol ownership pattern ----
// Fixed: mirrors main/protocols/mqtt_protocol.{h,cc}: the callback captures the shared
// ReceiveGate (the real header), the generation and nothing of the protocol; the protocol part
// runs inside the gate, the sink (a stand-in for the Application singleton) after it. The
// destructor closes the gate first (fail stop only if a section stays inside it), then releases
// the socket; retired_ holds a socket whose callback is still in the sink, and Open() refuses
// while it is not quiesced. Upstream: the callback captures this, close is a plain reset.

// Outlives every protocol, like the Application singleton the real sink captures.
struct Sink {
    std::atomic<int> delivered{0};
    std::atomic<bool> block_next{false}, blocked{false};
    Gate gate;
};
Sink g_sink;
Gate g_section_gate;

class ProtocolModel {
public:
#if TRANSPORT_FIXED
    ~ProtocolModel() {
        if (!rx_->Close(MODEL_GATE_CLOSE_WAIT_MS)) {
            std::fprintf(stderr, "fail-stop: receive section still inside the gate\n");
            std::abort();
        }
        Close();
    }
#else
    ~ProtocolModel() { Close(); }
#endif
    bool Open() {
        std::shared_ptr<Udp> previous;
        uint64_t gen;
        {
            std::lock_guard<std::mutex> l(mutex_);
            gen = ++generation_;
            previous = std::move(udp_);
        }
        Release(std::move(previous));
#if TRANSPORT_FIXED
        if (!RetiredQuiesced())
            return false;  // never two generations of callbacks
#endif
        auto udp = std::make_shared<EspUdp>();
#if TRANSPORT_FIXED
        udp->OnMessage([rx = rx_, gen](const std::string& data) {
            std::function<void()> sink;
            {
                ReceiveGate<ProtocolModel>::Entry entry(*rx);
                auto* self = entry.owner();
                if (self == nullptr)
                    return;
                if (!self->Handle(gen, data))
                    return;
                sink = self->sink_;
            }
            if (sink)
                sink();
        });
#else
        udp->OnMessage([this, gen](const std::string& data) {
            if (Handle(gen, data) && sink_)
                sink_();
        });
#endif
        if (!udp->Connect("server", 1).has_value())
            return false;
        fd_ = fakenet::LastSocket();
        std::lock_guard<std::mutex> l(mutex_);
        udp_ = std::move(udp);
        return true;
    }
    void Close() {
        std::shared_ptr<Udp> udp;
        {
            std::lock_guard<std::mutex> l(mutex_);
            ++generation_;
            udp = std::move(udp_);
        }
        Release(std::move(udp));
    }
    int fd() const { return fd_; }
#if TRANSPORT_FIXED
    size_t retired() const { return retired_.size(); }
    long gate_refs() const { return rx_.use_count(); }
#endif
    std::atomic<int> received_{0};
    std::atomic<bool> block_in_section_{false}, in_section_{false};

private:
    // Protocol part (HandleUdpMessage): touches this object.
    bool Handle(uint64_t gen, const std::string& data) {
        {
            std::lock_guard<std::mutex> l(mutex_);
            if (gen != generation_)
                return false;
        }
        ++received_;
        if (block_in_section_.exchange(false)) {
            in_section_ = true;
            g_section_gate.Wait();
        }
        last_ = data;
        return true;
    }
    void Release(std::shared_ptr<Udp> udp) {
        if (udp == nullptr)
            return;
#if TRANSPORT_FIXED
        udp->Disconnect();
        if (!udp->CallbacksQuiesced()) {
            udp->OnMessage(nullptr);  // as MqttProtocol::ReleaseUdp()
            retired_.push_back(std::move(udp));
        }
#else
        udp.reset();
#endif
    }
#if TRANSPORT_FIXED
    bool RetiredQuiesced() {
        std::erase_if(retired_,
                      [](const std::shared_ptr<Udp>& u) { return u->CallbacksQuiesced(); });
        return retired_.empty();
    }
    std::vector<std::shared_ptr<Udp>> retired_;
    const std::shared_ptr<ReceiveGate<ProtocolModel>> rx_ =
        std::make_shared<ReceiveGate<ProtocolModel>>(this);
#endif
    std::function<void()> sink_ = [] {
        if (g_sink.block_next.exchange(false)) {
            g_sink.blocked = true;
            g_sink.gate.Wait();
        }
        ++g_sink.delivered;
    };
    std::mutex mutex_;
    uint64_t generation_ = 0;
    std::shared_ptr<Udp> udp_;
    std::string last_;
    int fd_ = -1;
};

void ProtocolDestroyIdle() {
    auto p = std::make_unique<ProtocolModel>();
    CHECK(p->Open());
    CHECK(fakenet::Deliver(p->fd(), "a"));
    CHECK(WaitFor([&] { return g_sink.delivered == 1; }, 2000));
    p.reset();
    Finish("protocol_destroy_idle");
}

// Protocol destroyed while a receive callback is blocked in the sink (upstream: the callback
// captures this; fixed: it is outside the gate and does not delay the destructor).
void ProtocolDestroyBlocked() {
    auto p = std::make_unique<ProtocolModel>();
    CHECK(p->Open());
    g_sink.block_next = true;
    CHECK(fakenet::Deliver(p->fd(), "a"));
    CHECK(WaitFor([&] { return g_sink.blocked.load(); }, 2000));
    const auto t0 = Clock::now();
    p.reset();
    const int ms = ElapsedMs(t0);
    for (int i = 0; i < 3; ++i)
        fakenet::Deliver(fakenet::LastSocket(), "after");
    std::thread opener([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        g_sink.gate.Open();  // upstream: the callback continues into the freed protocol
    });
    opener.join();
    CHECK(host_rtos::wait_no_tasks(3000));
#if TRANSPORT_FIXED
    // Bounded by the socket's stop wait (ESP_UDP_CALLBACK_WAIT_MS: 100 ms here), not by the
    // sink; nothing after the destruction reached the protocol or the sink.
    CHECK(ms < 600);
    CHECK(g_sink.delivered == 1);
#endif
    std::printf("protocol_destroy_blocked: destroyed in %d ms while a callback ran\n", ms);
    Finish("protocol_destroy_blocked");
}

#if TRANSPORT_FIXED
// A section stuck inside the gate past MODEL_GATE_CLOSE_WAIT_MS: last-resort fail stop.
void ProtocolDestroyInSection() {
    auto p = std::make_unique<ProtocolModel>();
    CHECK(p->Open());
    p->block_in_section_ = true;
    CHECK(fakenet::Deliver(p->fd(), "a"));
    CHECK(WaitFor([&] { return p->in_section_.load(); }, 2000));
    std::thread opener([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        g_section_gate.Open();  // never reached: fail stop before
    });
    opener.detach();
    p.reset();
    std::printf("protocol_destroy_in_section: destroyed under a section\n");
    CHECK(host_rtos::wait_no_tasks(3000));
}

// A section that leaves the gate within the wait: the destructor waits for it, no fail stop.
void ProtocolDestroyShortSection() {
    auto p = std::make_unique<ProtocolModel>();
    CHECK(p->Open());
    p->block_in_section_ = true;
    CHECK(fakenet::Deliver(p->fd(), "a"));
    CHECK(WaitFor([&] { return p->in_section_.load(); }, 2000));
    std::thread opener([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // < 200 ms gate wait
        g_section_gate.Open();
    });
    const auto t0 = Clock::now();
    p.reset();
    const int ms = ElapsedMs(t0);
    opener.join();
    CHECK(ms >= 40 && ms < 600);
    CHECK(g_sink.delivered == 1);  // the section completed and its sink ran
    Finish("protocol_destroy_short_section");
}

void ProtocolReopenWhileBusy() {
    auto p = std::make_unique<ProtocolModel>();
    CHECK(p->Open());
    g_sink.block_next = true;
    CHECK(fakenet::Deliver(p->fd(), "a"));
    CHECK(WaitFor([&] { return g_sink.blocked.load(); }, 2000));
    p->Close();
    p->Close();  // repeated close: idempotent
    // Repeated reopen with the callback pending: always refused, nothing accumulates.
    for (int i = 0; i < 20; ++i) {
        CHECK(!p->Open());
        CHECK(p->retired() == 1);
        CHECK(EspUdp::GetStats().live == 1);
    }
    CHECK(fakenet::OpenSockets() == 1);
    CHECK(p->gate_refs() == 2);  // the protocol and the running callback; not the retired socket
    g_sink.gate.Open();
    CHECK(host_rtos::wait_no_tasks(3000));
    // Task finished, no reopen yet: the retired entry is an empty shell, nothing is referenced.
    CHECK(p->retired() == 1 && p->gate_refs() == 1);
    CHECK(EspUdp::GetStats().live == 0 && fakenet::OpenSockets() == 0);
    CHECK(WaitFor([&] { return p->Open(); }, 2000));
    CHECK(p->retired() == 0);
    CHECK(fakenet::Deliver(p->fd(), "b"));
    CHECK(WaitFor([&] { return g_sink.delivered == 2; }, 2000));
    p.reset();
    Finish("protocol_reopen_while_busy");
}

// Many open/deliver/close cycles, with repeated closes and a reopen without close: no growth.
void ProtocolCycles() {
    auto p = std::make_unique<ProtocolModel>();
    for (int i = 0; i < 100; ++i) {
        CHECK(p->Open());
        CHECK(fakenet::Deliver(p->fd(), "a"));
        CHECK(WaitFor([&] { return g_sink.delivered == i + 1; }, 2000));
        if (i % 3 == 0) {
            p->Close();
            p->Close();
        }
        CHECK(p->retired() == 0);
        CHECK(EspUdp::GetStats().live <= ESP_UDP_MAX_RECEIVERS);
        CHECK(fakenet::OpenSockets() <= ESP_UDP_MAX_RECEIVERS);
    }
    p.reset();
    const auto st = EspUdp::GetStats();
    std::printf("protocol_cycles: peak=%d refused=%d stop_timeouts=%d\n", st.peak, st.refused,
                st.stop_timeouts);
    CHECK(st.peak <= ESP_UDP_MAX_RECEIVERS && st.refused == 0 && st.stop_timeouts == 0);
    Finish("protocol_cycles");
}

// ---- EspUdp resource bounds ----

// Receivers whose callbacks never return fill the cap: Connect() fails (bounded wait) instead
// of creating more sockets/tasks, and recovers once they finish.
void UdpCapExhaustion() {
    Gate gate;
    std::atomic<int> entered{0};
    std::vector<std::unique_ptr<EspUdp>> stuck;
    for (int i = 0; i < ESP_UDP_MAX_RECEIVERS; ++i) {
        auto udp = std::make_unique<EspUdp>();
        udp->OnMessage([&](const std::string&) {
            ++entered;
            gate.Wait();
        });
        CHECK(udp->Connect("server", 1).has_value());
        CHECK(fakenet::Deliver(fakenet::LastSocket(), "a"));
        CHECK(WaitFor([&] { return entered == i + 1; }, 2000));
        udp->Disconnect();
        CHECK(!udp->CallbacksQuiesced());
        stuck.push_back(std::move(udp));
    }
    stuck.clear();  // the owners go away; the tasks still hold their receivers
    CHECK(EspUdp::GetStats().live == ESP_UDP_MAX_RECEIVERS);
    std::atomic<int> got{0};
    auto fresh = std::make_unique<EspUdp>();
    fresh->OnMessage([&](const std::string&) { ++got; });
    const auto t0 = Clock::now();
    for (int i = 0; i < 5; ++i)
        CHECK(!fresh->Connect("server", 1).has_value());
    const int ms = ElapsedMs(t0);
    CHECK(ms < 5 * 100);  // each refusal bounded by ESP_UDP_CONNECT_WAIT_MS (30 ms here)
    const auto st = EspUdp::GetStats();
    CHECK(st.refused == 5 && st.live == ESP_UDP_MAX_RECEIVERS && st.peak == ESP_UDP_MAX_RECEIVERS);
    CHECK(fakenet::OpenSockets() == ESP_UDP_MAX_RECEIVERS);
    CHECK(host_rtos::live_tasks() == ESP_UDP_MAX_RECEIVERS);
    gate.Open();
    CHECK(WaitFor([] { return EspUdp::GetStats().live == 0; }, 2000));
    CHECK(fresh->Connect("server", 1).has_value());
    CHECK(fakenet::Deliver(fakenet::LastSocket(), "b"));
    CHECK(WaitFor([&] { return got == 1; }, 2000));
    CHECK(entered == ESP_UDP_MAX_RECEIVERS);
    fresh.reset();
    std::printf("udp_cap_exhaustion: refused=%d in %d ms\n", st.refused, ms);
    Finish("udp_cap_exhaustion");
}

// Stuck receivers whose owners are gone finish while the main context keeps reconnecting:
// a sampler sees the live count at every moment; it never exceeds the cap.
void UdpConcurrentClose() {
    std::atomic<bool> stop{false};
    std::atomic<int> max_live{0};
    std::thread sampler([&] {
        while (!stop) {
            const int live = EspUdp::GetStats().live;
            int seen = max_live.load();
            while (live > seen && !max_live.compare_exchange_weak(seen, live)) {
            }
            std::this_thread::yield();
        }
    });
    Gate gate;
    std::atomic<int> entered{0};
    {
        std::vector<std::unique_ptr<EspUdp>> stuck;
        for (int i = 0; i < ESP_UDP_MAX_RECEIVERS; ++i) {
            auto udp = std::make_unique<EspUdp>();
            udp->OnMessage([&](const std::string&) {
                ++entered;
                gate.Wait();
            });
            CHECK(udp->Connect("server", 1).has_value());
            CHECK(fakenet::Deliver(fakenet::LastSocket(), "a"));
            CHECK(WaitFor([&] { return entered == i + 1; }, 2000));
            stuck.push_back(std::move(udp));
        }
    }  // owners destroyed with callbacks running: the tasks keep their receivers
    std::thread releaser([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));  // > 3 refusals of 30 ms
        gate.Open();  // the three tasks finish concurrently with the reconnects below
    });
    std::atomic<int> got{0};
    auto udp = std::make_unique<EspUdp>();
    udp->OnMessage([&](const std::string&) { ++got; });
    int ok = 0, refused = 0;
    for (int i = 0; i < 40; ++i) {
        if (udp->Connect("server", 1).has_value()) {
            ++ok;
            CHECK(fakenet::Deliver(fakenet::LastSocket(), "b"));
            CHECK(WaitFor([&] { return got == ok; }, 2000));
        } else {
            ++refused;
        }
        CHECK(fakenet::OpenSockets() <= ESP_UDP_MAX_RECEIVERS);
    }
    releaser.join();
    udp.reset();
    CHECK(host_rtos::wait_no_tasks(3000));
    stop = true;
    sampler.join();
    std::printf("udp_concurrent_close: ok=%d refused=%d max_live=%d\n", ok, refused,
                max_live.load());
    CHECK(max_live <= ESP_UDP_MAX_RECEIVERS && EspUdp::GetStats().peak <= ESP_UDP_MAX_RECEIVERS);
    CHECK(refused >= 1 && ok >= 1);  // refused while full, connected once they finished
    Finish("udp_concurrent_close");
}

// Reconnect the same object rapidly: earlier tasks finish within one poll period, the cap is
// never exceeded and no connect is refused.
void UdpRapidReopen() {
    std::atomic<int> got{0};
    auto udp = std::make_unique<EspUdp>();
    udp->OnMessage([&](const std::string&) { ++got; });
    for (int i = 0; i < 50; ++i) {
        CHECK(udp->Connect("server", 1).has_value());
        CHECK(fakenet::Deliver(fakenet::LastSocket(), "a"));
        CHECK(WaitFor([&] { return got == i + 1; }, 2000));
        CHECK(EspUdp::GetStats().live <= ESP_UDP_MAX_RECEIVERS);
    }
    udp.reset();
    const auto st = EspUdp::GetStats();
    std::printf("udp_rapid_reopen: peak=%d refused=%d\n", st.peak, st.refused);
    CHECK(st.peak <= ESP_UDP_MAX_RECEIVERS && st.refused == 0);
    Finish("udp_rapid_reopen");
}
#endif

// ---- EspTcp (WebSocket transport; upstream in both builds) ----

void TcpNormalClose() {
    std::atomic<int> got{0};
    {
        auto tcp = std::make_unique<EspTcp>();
        tcp->OnStream([&](const std::string&) { ++got; });
        CHECK(tcp->Connect("server", 80).has_value());
        const int fd = fakenet::LastSocket();
        CHECK(fakenet::Deliver(fd, "bytes"));
        CHECK(WaitFor([&] { return got == 1; }, 2000));
    }
    Finish("tcp_normal_close");
}

void TcpBlockedCallback() {
    Gate gate;
    std::atomic<int> entered{0};
    auto tcp = std::make_unique<EspTcp>();
    tcp->OnStream([&](const std::string&) {
        if (entered++ == 0)
            gate.Wait();
    });
    CHECK(tcp->Connect("server", 80).has_value());
    const int fd = fakenet::LastSocket();
    CHECK(fakenet::Deliver(fd, "bytes"));
    CHECK(WaitFor([&] { return entered == 1; }, 2000));
    tcp.reset();  // join expires (10 s target), fd closed, event group deleted, object freed
    std::printf("tcp_blocked_callback: join expired=%zu\n", host_log::count("Failed to wait"));
    std::fflush(stdout);
    gate.Open();  // the task returns into the freed EspTcp
    CHECK(host_rtos::wait_no_tasks(3000));
    Finish("tcp_blocked_callback");
}

}  // namespace

int main(int argc, char** argv) {
    CHECK(argc == 2);
    const std::string s = argv[1];
    if (s == "normal_close")
        NormalClose();
    else if (s == "recv_timeout")
        RecvTimeout();
    else if (s == "wait_expiry")
        WaitExpiry();
#if TRANSPORT_FIXED
    else if (s == "blocked_callback_quiesce")
        BlockedCallbackQuiesce();
    else if (s == "protocol_reopen_while_busy")
        ProtocolReopenWhileBusy();
    else if (s == "protocol_destroy_in_section")
        ProtocolDestroyInSection();
    else if (s == "protocol_destroy_short_section")
        ProtocolDestroyShortSection();
    else if (s == "protocol_cycles")
        ProtocolCycles();
    else if (s == "udp_cap_exhaustion")
        UdpCapExhaustion();
    else if (s == "udp_concurrent_close")
        UdpConcurrentClose();
    else if (s == "udp_rapid_reopen")
        UdpRapidReopen();
#endif
    else if (s == "reopen_immediately")
        ReopenImmediately();
    else if (s == "two_generations")
        TwoGenerations();
    else if (s == "fd_reuse")
        FdReuse(true);
    else if (s == "fd_reuse_block")
        FdReuse(false);
    else if (s == "protocol_destroy_idle")
        ProtocolDestroyIdle();
    else if (s == "protocol_destroy_blocked")
        ProtocolDestroyBlocked();
    else if (s == "tcp_normal_close")
        TcpNormalClose();
    else if (s == "tcp_blocked_callback")
        TcpBlockedCallback();
    else {
        std::fprintf(stderr, "unknown scenario %s\n", s.c_str());
        return 2;
    }
    return 0;
}
