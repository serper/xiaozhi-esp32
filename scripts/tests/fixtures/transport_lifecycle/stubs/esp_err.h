// Host stand-in for esp_err.h (only the type is needed by network_error.h).
#pragma once

using esp_err_t = int;
#define ESP_OK 0
#define ESP_FAIL -1
