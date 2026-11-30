// Host stand-in for FreeRTOS tasks: each task is a detached std::thread. The registry counts
// live tasks so tests can wait until the last receive task has finished (and check that its
// resources were released only then).
#pragma once

#include "FreeRTOS.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct HostTask {
    std::string name;
};
using TaskHandle_t = HostTask*;
using TaskFunction_t = void (*)(void*);

namespace host_rtos {
struct Registry {
    std::mutex mutex;
    std::condition_variable cv;
    int live = 0;
    int created = 0;
    int deleted_self = 0;
    std::vector<HostTask*> handles;  // kept reachable: handles stay valid for comparisons
};
inline Registry& registry() {
    static Registry* r = new Registry();  // never destroyed: detached threads may outlive main
    return *r;
}
inline HostTask*& current() {
    thread_local HostTask* task = nullptr;
    return task;
}
inline HostTask* main_task() {
    static HostTask* t = new HostTask{"main"};
    return t;
}
inline int live_tasks() {
    std::lock_guard<std::mutex> lock(registry().mutex);
    return registry().live;
}
// Waits (real time) until no task created by xTaskCreate is running.
inline bool wait_no_tasks(int timeout_ms) {
    std::unique_lock<std::mutex> lock(registry().mutex);
    return registry().cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                  [] { return registry().live == 0; });
}
}  // namespace host_rtos

inline BaseType_t xTaskCreate(TaskFunction_t fn, const char* name, uint32_t, void* arg, UBaseType_t,
                              TaskHandle_t* handle) {
    auto* task = new HostTask{name};
    if (handle != nullptr) {
        *handle = task;
    }
    {
        std::lock_guard<std::mutex> lock(host_rtos::registry().mutex);
        host_rtos::registry().handles.push_back(task);
        ++host_rtos::registry().live;
        ++host_rtos::registry().created;
    }
    std::thread([fn, arg, task] {
        host_rtos::current() = task;
        fn(arg);
        std::lock_guard<std::mutex> lock(host_rtos::registry().mutex);
        --host_rtos::registry().live;
        host_rtos::registry().cv.notify_all();
    }).detach();
    return pdPASS;
}

// vTaskDelete(NULL) is the last statement of every task function here: the thread then returns.
inline void vTaskDelete(TaskHandle_t task) {
    if (task == nullptr) {
        std::lock_guard<std::mutex> lock(host_rtos::registry().mutex);
        ++host_rtos::registry().deleted_self;
    }
}

inline TaskHandle_t xTaskGetCurrentTaskHandle() {
    HostTask* t = host_rtos::current();
    return t != nullptr ? t : host_rtos::main_task();
}

inline void vTaskDelay(TickType_t ticks) {
    std::this_thread::sleep_for(std::chrono::microseconds(int64_t(ticks) * host_rtos::kTickRealUs));
}
