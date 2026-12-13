#pragma once
#include <functional>
inline bool BluetoothAudio_WaitModeReady(int = 2000, std::function<bool()> still_needed = {}) {
    return !still_needed || still_needed();
}
