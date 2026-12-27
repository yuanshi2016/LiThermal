#pragma once
#include "cameraUtils.h"
#include "settingsStorage.h"

// Only distinct, current rule readings count toward a warning.
class ThermalMonitor
{
public:
    void update(const TemperatureSample &sample, uint32_t session, uint64_t now,
                const settingsStorage_t &settings);
    void resetPeak();
    bool high() const { return hot.active; }
    bool low() const { return cold.active; }
    bool hasPeak() const { return peakValid && current; }
    float peak() const { return maximum; }

private:
    struct Limit
    {
        bool active = false, candidate = false;
        int threshold = 0;
        void check(float reading, int limit);
    };
    Limit hot, cold;
    uint32_t session = 0, sequence = 0;
    uint64_t received = 0;
    bool peakValid = false, current = false;
    float maximum = 0;
};
