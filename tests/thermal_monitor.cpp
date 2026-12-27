#include "thermalMonitor.h"
#include <cassert>
#include <cmath>
#include <cstdio>

int main()
{
    ThermalMonitor monitor;
    settingsStorage_t s{};
    s.lowLimitC = -10;
    s.highLimitC = 80;
    TemperatureSample t{};
    uint64_t now = 1000;
    uint32_t id = 1;
    auto feed = [&](float max, float min, TemperatureState state = TemperatureState::Valid) {
        t.state = state;
        t.session = id;
        t.value.maxTemperature = max;
        t.value.minTemperature = min;
        ++t.sequence;
        now += 100;
        t.receivedMs = now;
        monitor.update(t, id, now, s);
    };
    feed(95, -30);
    feed(97, -40);
    assert(!monitor.high() && !monitor.low() && !monitor.hasPeak());
    s.enableHighAlarm = s.enableLowAlarm = s.showPeak = 1;
    feed(80, -10);
    assert(!monitor.high() && !monitor.low() && monitor.hasPeak() && monitor.peak() == 80);
    for (int i = 0; i < 10; ++i)
        monitor.update(t, id, now, s);
    assert(!monitor.high() && !monitor.low());
    feed(92, -12);
    assert(monitor.high() && monitor.low() && monitor.peak() == 92);
    feed(79.1f, -9.5f);
    assert(monitor.high() && monitor.low());
    feed(79.f, -9.f);
    assert(!monitor.high() && !monitor.low() && monitor.peak() == 92);
    feed(105, -99, TemperatureState::Frozen);
    assert(!monitor.high() && !monitor.low() && !monitor.hasPeak());
    feed(81, -14);
    assert(!monitor.high() && !monitor.low() && monitor.peak() == 92);
    now += TemperatureFreshMs;
    feed(85, -15);
    assert(!monitor.high() && !monitor.low());
    feed(85, -15);
    assert(monitor.high() && monitor.low());
    s.highLimitC = 84;
    monitor.update(t, id, now, s);
    assert(!monitor.high() && monitor.low());
    monitor.update(t, id, now + TemperatureFreshMs, s);
    assert(!monitor.high() && !monitor.low() && !monitor.hasPeak());
    now += TemperatureFreshMs;
    feed(-4, -8);
    assert(monitor.hasPeak() && monitor.peak() == 92);
    monitor.resetPeak();
    monitor.update(t, id, now, s);
    assert(!monitor.hasPeak());
    feed(-5, -6);
    assert(monitor.hasPeak() && monitor.peak() == -5);
    feed(NAN, -100);
    assert(!monitor.hasPeak() && !monitor.low());
    monitor.update(t, ++id, now, s);
    assert(!monitor.hasPeak() && !monitor.high() && !monitor.low());
    feed(-12, -13);
    assert(!monitor.low() && monitor.peak() == -12);
    feed(-9, -12);
    assert(monitor.low() && monitor.peak() == -9);
    s.showPeak = s.enableLowAlarm = 0;
    monitor.update(t, id, now, s);
    assert(!monitor.low() && !monitor.hasPeak());
    puts("PASS alarm debounce, hysteresis, timeouts, independent limits and per-session peaks");
}
