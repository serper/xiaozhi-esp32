// Fake socket layer (see fake_net.h). Compiled without the fake_* renaming macros.
#include "fake_net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>

#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>

#include "freertos/task.h"

namespace {
struct Sock {
    std::deque<std::string> queue;
    bool closed = false;
    bool shut = false;
    bool foreign = false;
    int timeout_real_us = 0;  // 0: no timeout
    int in_recv = 0;
};
struct Net {
    std::mutex mutex;
    std::condition_variable cv;
    std::map<int, std::shared_ptr<Sock>> table;  // number -> socket (reserved while closing)
    std::function<void(int)> hook;
    int last = -1, stolen = 0, bad_closes = 0;
};
Net& net() {
    static Net* n = new Net();  // never destroyed: detached threads may outlive main
    return *n;
}
constexpr int kFirstFd = 3;

int Allocate(bool foreign) {
    // caller holds the mutex
    int fd = kFirstFd;
    while (net().table.count(fd))
        ++fd;
    auto s = std::make_shared<Sock>();
    s->foreign = foreign;
    net().table[fd] = s;
    net().last = fd;
    return fd;
}

bool IsReceiveTask() {
    HostTask* t = host_rtos::current();
    return t != nullptr && t->name.find("_receive") != std::string::npos;
}
}  // namespace

namespace fakenet {
void SetRecvEntryHook(std::function<void(int fd)> hook) {
    std::lock_guard<std::mutex> lock(net().mutex);
    net().hook = std::move(hook);
}
bool Deliver(int fd, const std::string& data) {
    std::lock_guard<std::mutex> lock(net().mutex);
    auto it = net().table.find(fd);
    if (it == net().table.end() || it->second->closed)
        return false;
    it->second->queue.push_back(data);
    net().cv.notify_all();
    return true;
}
int OpenForeign() {
    std::lock_guard<std::mutex> lock(net().mutex);
    return Allocate(true);
}
bool IsOpen(int fd) {
    std::lock_guard<std::mutex> lock(net().mutex);
    auto it = net().table.find(fd);
    return it != net().table.end() && !it->second->closed;
}
int LastSocket() {
    std::lock_guard<std::mutex> lock(net().mutex);
    return net().last;
}
int OpenSockets() {
    std::lock_guard<std::mutex> lock(net().mutex);
    int n = 0;
    for (auto& [fd, s] : net().table)
        n += !s->closed && !s->foreign;
    return n;
}
int Stolen() {
    std::lock_guard<std::mutex> lock(net().mutex);
    return net().stolen;
}
int BadCloses() {
    std::lock_guard<std::mutex> lock(net().mutex);
    return net().bad_closes;
}
void CloseForeign(int fd) {
    std::lock_guard<std::mutex> lock(net().mutex);
    auto it = net().table.find(fd);
    if (it == net().table.end())
        return;
    it->second->closed = true;
    if (it->second->in_recv == 0)
        net().table.erase(it);
    net().cv.notify_all();
}
void Reset() {
    std::lock_guard<std::mutex> lock(net().mutex);
    net().hook = nullptr;
}
}  // namespace fakenet

// C linkage: the renamed libc declarations seen by the production sources are extern "C".
extern "C" {
int fake_socket(int, int, int) {
    std::lock_guard<std::mutex> lock(net().mutex);
    return Allocate(false);
}

int fake_setsockopt(int fd, int level, int name, const void* value, socklen_t) {
    std::lock_guard<std::mutex> lock(net().mutex);
    auto it = net().table.find(fd);
    if (it == net().table.end()) {
        errno = EBADF;
        return -1;
    }
    if (level == SOL_SOCKET && name == SO_RCVTIMEO) {
        const auto* tv = static_cast<const struct timeval*>(value);
        const int64_t target_us = int64_t(tv->tv_sec) * 1000000 + tv->tv_usec;
        it->second->timeout_real_us = target_us ? int(std::max<int64_t>(1, target_us / 10)) : 0;
    }
    return 0;
}

int fake_getsockopt(int, int level, int name, void* value, socklen_t* len) {
    if (level == SOL_SOCKET && name == SO_ERROR && value != nullptr && len != nullptr) {
        *static_cast<int*>(value) = 0;
    }
    return 0;
}

int fake_connect(int fd, const struct sockaddr*, socklen_t) {
    std::lock_guard<std::mutex> lock(net().mutex);
    if (!net().table.count(fd)) {
        errno = EBADF;
        return -1;
    }
    return 0;
}

int fake_fcntl(int, int, ...) { return 0; }

int fake_select(int, fd_set*, fd_set*, fd_set*, struct timeval*) { return 1; }

int fake_shutdown(int fd, int) {
    std::lock_guard<std::mutex> lock(net().mutex);
    auto it = net().table.find(fd);
    if (it == net().table.end()) {
        errno = EBADF;
        return -1;
    }
    it->second->shut = true;
    net().cv.notify_all();
    return 0;
}

ssize_t fake_send(int fd, const void*, size_t n, int) {
    std::lock_guard<std::mutex> lock(net().mutex);
    auto it = net().table.find(fd);
    if (it == net().table.end() || it->second->closed) {
        errno = EBADF;
        return -1;
    }
    return ssize_t(n);
}

ssize_t fake_recv(int fd, void* buf, size_t size, int) {
    std::function<void(int)> hook;
    {
        std::lock_guard<std::mutex> lock(net().mutex);
        hook = net().hook;
    }
    if (hook)
        hook(fd);  // preemption point before the number is looked up
    std::unique_lock<std::mutex> lock(net().mutex);
    auto it = net().table.find(fd);
    if (it == net().table.end() || it->second->closed) {
        errno = EBADF;
        return -1;
    }
    std::shared_ptr<Sock> s = it->second;
    ++s->in_recv;
    auto ready = [&] { return !s->queue.empty() || s->closed || s->shut; };
    bool ok;
    if (s->timeout_real_us > 0)
        ok = net().cv.wait_for(lock, std::chrono::microseconds(s->timeout_real_us), ready);
    else {
        net().cv.wait(lock, ready);
        ok = true;
    }
    --s->in_recv;
    ssize_t result;
    if (s->closed) {
        errno = EBADF;
        result = -1;
    } else if (!s->queue.empty()) {
        std::string d = std::move(s->queue.front());
        s->queue.pop_front();
        const size_t n = std::min(size, d.size());
        std::memcpy(buf, d.data(), n);
        if (s->foreign && IsReceiveTask())
            ++net().stolen;
        result = ssize_t(n);
    } else if (s->shut) {
        result = 0;
    } else {
        (void)ok;
        errno = EAGAIN;
        result = -1;
    }
    if (s->closed && s->in_recv == 0) {
        auto cur = net().table.find(fd);
        if (cur != net().table.end() && cur->second == s)
            net().table.erase(cur);  // deferred release of the reserved number
    }
    return result;
}

int fake_close(int fd) {
    std::lock_guard<std::mutex> lock(net().mutex);
    auto it = net().table.find(fd);
    if (it == net().table.end() || it->second->closed) {
        ++net().bad_closes;
        errno = EBADF;
        return -1;
    }
    it->second->closed = true;
    if (it->second->in_recv == 0)
        net().table.erase(it);  // number free at once
    net().cv.notify_all();
    return 0;
}

int fake_getaddrinfo(const char*, const char*, const struct addrinfo*, struct addrinfo** res) {
    auto* ai = static_cast<struct addrinfo*>(std::calloc(1, sizeof(struct addrinfo)));
    auto* sa = static_cast<struct sockaddr_in*>(std::calloc(1, sizeof(struct sockaddr_in)));
    sa->sin_family = AF_INET;
    sa->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ai->ai_family = AF_INET;
    ai->ai_addr = reinterpret_cast<struct sockaddr*>(sa);
    ai->ai_addrlen = sizeof(*sa);
    *res = ai;
    return 0;
}

void fake_freeaddrinfo(struct addrinfo* ai) {
    std::free(ai->ai_addr);
    std::free(ai);
}
}
