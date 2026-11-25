#pragma once
#include "device_state.h"
class Application {
public:
    static Application& GetInstance();
    DeviceState GetDeviceState() const;
};
