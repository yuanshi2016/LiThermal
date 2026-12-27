#pragma once
#include <cstdint>

// Zero disables that feature. Times are measured on the monotonic clock.
struct PowerConfig
{
    uint32_t dimSeconds = 0, offSeconds = 0;
    uint32_t warnMv = 0, shutdownMv = 0;
};

constexpr uint32_t BatteryFreshMs = 1500;
constexpr bool validBatteryMv(int64_t mv) { return mv >= 1000 && mv <= 5500; }
struct PowerBattery
{
    uint32_t sequence = 0;
    int16_t millivolts = 0;
    bool charging = false;
    uint64_t receivedMs = 0;
};

// Alert makes the cancellation prompt visible even at a very low user setting.
enum class ScreenMode { Normal, Dim, Off, Alert };
struct PowerState
{
    ScreenMode screen = ScreenMode::Normal;
    bool warning = false;
    uint32_t countdown = 0; // Seconds remaining, zero if inactive.
    bool shutdown = false;  // One request for the main thread's normal shutdown.
};

// Main thread only. The policy never calls UART, display or shutdown code.
class PowerPolicy
{
public:
    // Consume the entire input gesture if it woke the LCD or cancelled an exit.
    bool activity(uint64_t nowMs);
    PowerState update(uint64_t nowMs, const PowerConfig &settings, const PowerBattery &battery);

private:
    PowerConfig config{};
    PowerState state{};
    PowerBattery last{};
    uint64_t lastActivity = 0, countdownStart = 0;
    bool initialized = false, cancelled = false;
    unsigned low = 0, critical = 0, recovered = 0;
    void interrupt();
};

int powerBrightness(ScreenMode mode, int brightness);
PowerBattery PowerManager_monitorBattery(bool enabled);
void Backlight_apply(ScreenMode mode);
void battery_power_status(const PowerState &state);
