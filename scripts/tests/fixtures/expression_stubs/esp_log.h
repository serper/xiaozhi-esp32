#pragma once
template <class... A>
inline void esp_log_unused(const A&...) {}
#define ESP_LOGI(tag, ...) esp_log_unused(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) esp_log_unused(tag, __VA_ARGS__)
#define ESP_LOGE(tag, ...) esp_log_unused(tag, __VA_ARGS__)
