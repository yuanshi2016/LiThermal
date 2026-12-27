#include "powerPolicy.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

static void idle()
{
    PowerPolicy policy;
    PowerConfig config{};
    const uint64_t start = uint64_t{1} << 40;
    auto screen = [&](uint64_t ms) { return policy.update(start + ms, config, {}).screen; };
    assert(screen(0) == ScreenMode::Normal && screen(90000) == ScreenMode::Normal);
    config = {10, 20, 0, 0};
    assert(screen(90000) == ScreenMode::Normal);
    assert(screen(99999) == ScreenMode::Normal && screen(100000) == ScreenMode::Dim);
    assert(policy.activity(start + 100001));
    assert(screen(100001) == ScreenMode::Normal && !policy.activity(start + 100002));
    assert(screen(120001) == ScreenMode::Dim && screen(120002) == ScreenMode::Off);
    assert(policy.activity(start + 120003) && screen(120003) == ScreenMode::Normal);
    config.dimSeconds = 0;
    assert(screen(121000) == ScreenMode::Normal && screen(141000) == ScreenMode::Off);
    config = {5, 0, 0, 0};
    assert(screen(142000) == ScreenMode::Normal && screen(942000) == ScreenMode::Dim);
    config = {};
    assert(screen(942001) == ScreenMode::Normal);
    for (int saved = 0; saved <= 255; ++saved)
    {
        const int dim = powerBrightness(ScreenMode::Dim, saved);
        assert(dim >= 0 && dim <= saved && (saved <= 12 || (dim >= 12 && dim < saved)));
        assert(powerBrightness(ScreenMode::Off, saved) == 0);
        assert(powerBrightness(ScreenMode::Alert, saved) >= 80);
        assert(powerBrightness(ScreenMode::Normal, saved) == saved);
    }
    puts("PASS independent idle timers, wake gesture, monotonic time and reversible backlight");
}

struct Fixture
{
    PowerPolicy policy;
    PowerConfig config{0, 0, 3500, 3300};
    PowerBattery battery{};
    uint64_t now = 0;

    PowerState poll() { return policy.update(now, config, battery); }
    PowerState sample(int16_t mv = 3300, bool charging = false)
    {
        now += 500;
        battery = {battery.sequence + 1, mv, charging, now};
        return poll();
    }
    void start()
    {
        assert(!sample().countdown && !sample().countdown);
        const auto state = sample();
        assert(state.warning && state.countdown == 15 && state.screen == ScreenMode::Alert);
    }
};

static void invalid()
{
    for (unsigned reason = 0; reason < 8; ++reason)
    {
        Fixture f;
        f.start();
        for (int i = 0; i < 29; ++i)
            assert(!f.sample().shutdown);
        f.now += 500;
        ++f.battery.sequence;
        f.battery.receivedMs = f.now;
        switch (reason)
        {
        case 0: f.battery.charging = true; break;
        case 1: f.battery = {}; break;
        case 2: f.battery.receivedMs -= BatteryFreshMs; break;
        case 3: ++f.battery.receivedMs; break;
        case 4: f.battery.millivolts = 999; break;
        case 5: f.battery.millivolts = 5501; break;
        case 6: ++f.battery.sequence; break; // Missed transaction.
        case 7: f.battery.receivedMs = f.now += BatteryFreshMs; break;
        }
        auto state = f.poll();
        assert(!state.shutdown && !state.countdown && !state.warning);
        assert(!f.sample().countdown);
    }
    for (PowerConfig cfg : {PowerConfig{}, PowerConfig{0, 0, 3100, 3400},
                            PowerConfig{0, 0, 0, 65535}, PowerConfig{0, 0, 999, 3300}})
    {
        Fixture f;
        f.config = cfg;
        for (int i = 0; i < 40; ++i)
        {
            auto state = f.sample(3000);
            assert(!state.warning && !state.shutdown && !state.countdown);
        }
    }
    puts("PASS disabled or invalid limits, charging, missing, stale, out-of-range and skipped reads");
}

static void voltage()
{
    Fixture f;
    f.config = {1, 2, 3500, 0};
    assert(!f.sample(3500).warning);
    for (int i = 0; i < 100; ++i)
        assert(!f.poll().warning);
    assert(!f.sample(3500).warning && f.sample(3500).warning);
    for (int i = 0; i < 40; ++i)
    {
        const auto state = f.sample();
        assert(state.warning && !state.countdown && !state.shutdown);
    }
    assert(!f.sample(3501).warning && f.poll().screen == ScreenMode::Off);
    f.config.shutdownMv = 3300;
    f.start();
    for (int i = 1; i < 30; ++i)
    {
        const auto state = f.sample();
        assert(state.countdown == 15u - unsigned(i / 2));
        assert(!state.shutdown && state.screen == ScreenMode::Alert);
    }
    f.now += 500;
    auto state = f.poll();
    assert(!state.shutdown && state.countdown == 1); // No post-deadline read yet.
    assert(f.sample().shutdown);
    assert(!f.poll().shutdown && !f.sample().shutdown);
    puts("PASS distinct reads, warning only, wake for countdown and one fresh exit request");
}

static void cancel()
{
    Fixture f;
    f.config.warnMv = 0; // A countdown always has a warning of its own.
    f.start();
    assert(f.policy.activity(f.now));
    assert(!f.poll().countdown && !f.policy.activity(f.now));
    for (int i = 0; i < 40; ++i)
    {
        const auto state = f.sample(i == 12 ? 0 : 3299);
        assert(!state.shutdown && !state.countdown);
    }
    for (int i = 0; i < 3; ++i)
        f.sample(3500);
    f.start();
    f.config.shutdownMv = 0;
    assert(!f.poll().countdown && !f.poll().warning);
    puts("PASS cancellation survives a missing read, three recovered samples rearm, opt-out aborts");
}

static void editWarning()
{
    Fixture f;
    f.start();
    assert(f.policy.activity(f.now));
    for (uint32_t limit : {3600u, 0u, 3400u})
    {
        f.config.warnMv = limit;
        for (int i = 0; i < 40; ++i)
        {
            const auto state = f.sample(3200);
            assert(state.warning && !state.countdown && !state.shutdown);
        }
    }
    // A warning edit must neither rearm early nor discard good recovery reads.
    f.sample(3400);
    f.sample(3400);
    f.config.warnMv = 3550;
    f.sample(3400);
    f.start();
    assert(f.policy.activity(f.now));
    f.config.shutdownMv = 3350;
    f.start();
    puts("PASS warning-only edits preserve cancellation, recovery and explicit cutoff changes rearm");
}

int main()
{
    idle();
    invalid();
    voltage();
    cancel();
    editWarning();
}
