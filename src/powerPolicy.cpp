#include "powerPolicy.h"
#include <algorithm>

namespace {
constexpr unsigned confirmations = 3, countdownSeconds = 15;

unsigned count(unsigned previous, bool matches)
{
    return matches ? std::min(previous + 1, confirmations) : 0;
}
}

int powerBrightness(ScreenMode mode, int brightness)
{
    const int level = std::max(0, std::min(255, brightness));
    if (mode == ScreenMode::Off)
        return 0;
    if (mode == ScreenMode::Dim)
        // Gamma maps 0..11 to black. Never brighten an already dark setting.
        return std::min(level, std::max(12, level / 2));
    if (mode == ScreenMode::Alert)
        return std::max(80, level);
    return level;
}

bool PowerPolicy::activity(uint64_t now)
{
    const bool consume = state.screen != ScreenMode::Normal || state.countdown;
    if (state.countdown)
    {
        cancelled = true;
        state.countdown = 0;
    }
    state.screen = ScreenMode::Normal;
    initialized = true;
    lastActivity = now;
    return consume;
}

void PowerPolicy::interrupt()
{
    // A missing read must never undo the user's cancellation.
    last = {};
    low = critical = recovered = 0;
    state.countdown = 0;
}

PowerState PowerPolicy::update(uint64_t now, const PowerConfig &settings, const PowerBattery &battery)
{
    state.shutdown = false;
    if (!initialized || now < lastActivity || settings.dimSeconds != config.dimSeconds ||
        settings.offSeconds != config.offSeconds)
        lastActivity = now;
    initialized = true;
    if (settings.shutdownMv != config.shutdownMv)
    {
        interrupt();
        cancelled = false;
    }
    else if (settings.warnMv != config.warnMv)
        low = 0; // A warning-only edit cannot rearm a cancelled shutdown.
    config = settings;
    const bool enabled = (config.warnMv || config.shutdownMv) &&
                         (!config.warnMv || validBatteryMv(config.warnMv)) &&
                         (!config.shutdownMv || validBatteryMv(config.shutdownMv)) &&
                         (!config.warnMv || config.shutdownMv <= config.warnMv);
    const bool fresh = battery.sequence && battery.receivedMs && battery.receivedMs <= now &&
                       now - battery.receivedMs < BatteryFreshMs;
    if (!enabled || !fresh || battery.charging || !validBatteryMv(battery.millivolts))
        interrupt();
    else if (last.sequence != battery.sequence)
    {
        // A missed transaction may have reported charging, failure or recovery.
        if (last.sequence && (last.sequence + 1 != battery.sequence || battery.receivedMs <= last.receivedMs ||
                              battery.receivedMs - last.receivedMs >= BatteryFreshMs))
            interrupt();
        last = battery;
        const auto mv = static_cast<uint32_t>(battery.millivolts);
        low = count(low, mv <= config.warnMv);
        critical = count(critical, mv <= config.shutdownMv);
        recovered = count(recovered, mv > config.shutdownMv);
        if (recovered == confirmations)
            cancelled = false;
        if (critical < confirmations)
            state.countdown = 0;
        else if (!cancelled && !state.countdown)
        {
            countdownStart = now;
            state.countdown = countdownSeconds;
        }
        else if (state.countdown && battery.receivedMs >= countdownStart &&
                 battery.receivedMs - countdownStart >= countdownSeconds * 1000)
        {
            // Even at expiry, require a new discharging sample taken after
            // the deadline. A last known good value alone cannot power off.
            state.shutdown = cancelled = true;
            state.countdown = 0;
        }
    }

    const bool warning = low == confirmations || critical == confirmations;
    if ((warning && !state.warning) || state.countdown || state.shutdown)
        lastActivity = now;
    state.warning = warning;
    const auto idleSeconds = (now - lastActivity) / 1000;
    if (state.countdown || state.shutdown)
    {
        state.screen = ScreenMode::Alert;
        if (state.countdown)
        {
            const auto elapsed = (now - countdownStart) / 1000;
            state.countdown = elapsed >= countdownSeconds ? 1 : countdownSeconds - static_cast<unsigned>(elapsed);
        }
    }
    else if (config.offSeconds && idleSeconds >= config.offSeconds)
        state.screen = ScreenMode::Off;
    else if (config.dimSeconds && idleSeconds >= config.dimSeconds)
        state.screen = ScreenMode::Dim;
    else
        state.screen = ScreenMode::Normal;
    return state;
}
