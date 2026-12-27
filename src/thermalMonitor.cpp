#include "thermalMonitor.h"
#include <cmath>

void ThermalMonitor::Limit::check(float reading, int limit)
{
    threshold = limit;
    if (active)
        active = reading > limit - 1.f; // 1 degree release hysteresis.
    else
        active = candidate && reading >= limit;
    candidate = reading >= limit;
}

void ThermalMonitor::resetPeak()
{
    peakValid = false;
    maximum = 0;
}

void ThermalMonitor::update(const TemperatureSample &sample, uint32_t id, uint64_t now,
                            const settingsStorage_t &s)
{
    if (session != id)
    {
        *this = {};
        session = id;
    }
    if (!s.showPeak)
        resetPeak();
    if (!s.enableHighAlarm || hot.threshold != s.highLimitC)
        hot = {};
    if (!s.enableLowAlarm || cold.threshold != -s.lowLimitC)
        cold = {};

    const auto &v = sample.value;
    current = sample.sequence && sample.status(now, id) == TemperatureState::Valid &&
              std::isfinite(v.maxTemperature) && std::isfinite(v.minTemperature) &&
              v.maxTemperature >= v.minTemperature;
    if (!current)
    {
        hot = cold = {};
        return;
    }
    if (sequence == sample.sequence)
        return;
    if (sample.receivedMs - received >= TemperatureFreshMs)
        hot = cold = {};
    sequence = sample.sequence;
    received = sample.receivedMs;
    if (s.enableHighAlarm)
        hot.check(v.maxTemperature, s.highLimitC);
    if (s.enableLowAlarm)
        cold.check(-v.minTemperature, -s.lowLimitC);
    if (s.showPeak && (!peakValid || v.maxTemperature > maximum))
    {
        peakValid = true;
        maximum = v.maxTemperature;
    }
}
