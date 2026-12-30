#include "runtimeStats.h"
#include <mutex>

namespace
{
std::mutex startupMutex;
StartupStats startup;
struct Milestone
{
    const char *name;
    int64_t StartupStats::*elapsed;
};
constexpr Milestone milestones[] = {
    {"drivers ready", &StartupStats::driversReadyMs},
    {"HAL ready", &StartupStats::halReadyMs},
    {"video started", &StartupStats::videoStartedMs},
    {"USB ready", &StartupStats::usbReadyMs},
    {"stream ready", &StartupStats::streamReadyMs},
    {"first decoded frame", &StartupStats::decodedMs},
    {"first preview delivered to LVGL", &StartupStats::previewMs},
    {"first valid temperature", &StartupStats::temperatureMs}
};
static_assert(sizeof(milestones) / sizeof(milestones[0]) == unsigned(StartupStage::Count),
              "Missing startup milestone");
}

void startupBegin(uint64_t nowMs)
{
    std::lock_guard<std::mutex> lock(startupMutex);
    if (startup.startMs < 0 && nowMs <= INT64_MAX)
        startup.startMs = static_cast<int64_t>(nowMs);
}

void startupMark(StartupStage stage, uint64_t nowMs)
{
    if (unsigned(stage) >= unsigned(StartupStage::Count) || nowMs > INT64_MAX)
        return;
    const auto &mark = milestones[unsigned(stage)];
    int64_t elapsed;
    {
        std::lock_guard<std::mutex> lock(startupMutex);
        if (startup.startMs < 0 || nowMs < uint64_t(startup.startMs) || startup.*mark.elapsed >= 0)
            return;
        elapsed = static_cast<int64_t>(nowMs) - startup.startMs;
        startup.*mark.elapsed = elapsed;
    }
    // Never hold the shared timeline lock while writing to a slow console.
    if (runtimeStatsEnabled())
        fprintf(stderr, "[%llu ms] startup +%lld ms from main: %s\n",
                static_cast<unsigned long long>(nowMs), static_cast<long long>(elapsed), mark.name);
}

StartupStats startupStats()
{
    std::lock_guard<std::mutex> lock(startupMutex);
    return startup;
}
