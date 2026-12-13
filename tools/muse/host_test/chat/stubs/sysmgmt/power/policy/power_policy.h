#pragma once
#include <cstdint>
enum class PowerNeed : uint8_t { LocalMic, LocalPlayback, StandbyInhibit, AudioSession };
class PowerNeedHold {
public:
    explicit PowerNeedHold(PowerNeed) {}
};
