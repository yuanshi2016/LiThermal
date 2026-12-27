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
