#pragma once
#include "cameraUtils.h"
#include <cstdio>
#include <cstdlib>

// Opt-in diagnostics use a common monotonic timeline. Never print addresses,
// login data, captured images or sensor values.
inline bool runtimeStatsEnabled()
{
    static const bool enabled = [] {
        const char *value = std::getenv("LITHERMAL_STATS");
        return value && value[0] == '1' && !value[1];
    }();
    return enabled;
}

inline void traceEvent(const char *event)
{
    if (runtimeStatsEnabled())
        fprintf(stderr, "[%llu ms] %s\n", static_cast<unsigned long long>(monotonicMs()), event);
}

// Elapsed times start at main(). Keep the first success across retries.
// A missing milestone is distinct from a 0 ms one.
enum class StartupStage
{
    DriversReady, HalReady, VideoStarted, UsbReady, StreamReady, Decoded, Preview, Temperature, Count
};

struct StartupStats
{
    int64_t startMs = -1; // Absolute monotonic timestamp. All other values are elapsed.
    int64_t driversReadyMs = -1, halReadyMs = -1, videoStartedMs = -1;
    int64_t usbReadyMs = -1, streamReadyMs = -1, decodedMs = -1;
    int64_t previewMs = -1, temperatureMs = -1;
};

void startupBegin(uint64_t nowMs); // Once, before starting any worker.
void startupMark(StartupStage stage, uint64_t nowMs);
StartupStats startupStats();
