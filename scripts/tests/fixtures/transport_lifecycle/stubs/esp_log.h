// Host stand-in for esp_log.h: error logs are kept so tests can assert on them.
#pragma once

#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace host_log {
struct Log {
    std::mutex mutex;
    std::vector<std::string> errors;
};
inline Log& log() {
    static Log* l = new Log();  // never destroyed: detached threads may log late
    return *l;
}
template <typename... Args>
inline void error(const char* tag, const char* format, Args... args) {
    char text[256];
    if constexpr (sizeof...(Args) == 0) {
        std::snprintf(text, sizeof(text), "%s", format);
    } else {
        std::snprintf(text, sizeof(text), format, args...);
    }
    std::lock_guard<std::mutex> lock(log().mutex);
    log().errors.push_back(std::string(tag) + ": " + text);
}
inline size_t count(const std::string& needle) {
    std::lock_guard<std::mutex> lock(log().mutex);
    size_t n = 0;
    for (const auto& e : log().errors)
        n += e.find(needle) != std::string::npos;
    return n;
}
template <typename... Args>
inline void ignore(const char*, const char*, const Args&...) {}
}  // namespace host_log

#define ESP_LOGE(tag, format, ...) host_log::error(tag, format, ##__VA_ARGS__)
#define ESP_LOGW(tag, format, ...) host_log::ignore(tag, format, ##__VA_ARGS__)
#define ESP_LOGI(tag, format, ...) host_log::ignore(tag, format, ##__VA_ARGS__)
#define ESP_LOGD(tag, format, ...) host_log::ignore(tag, format, ##__VA_ARGS__)
