#pragma once
#include <cstdint>

struct SystemStats
{
    // -1 means unavailable. Process CPU uses one core as 100%. System CPU
    // is normalized across all cores, with idle and I/O wait excluded.
    int64_t windowMs = -1;
    int onlineCpus = -1, busyPercent = -1, processPercent = -1;
    int rssKiB = -1, availableKiB = -1;
    int backgroundEnabled = 0, backgroundAdjusted = 0, backgroundSkipped = 0;
};

// Call on demand. CPU utilization requires two samples at least 1 s apart.
SystemStats systemStats(uint64_t nowMs);

// Call once at the start of a dedicated, noncritical background worker.
// Only LITHERMAL_BACKGROUND_NICE=1 enables the per-thread change. It ends
// with that worker. Never call from video, sensor, recording or UI threads.
void tuneBackgroundThread();
