#include "systemTuning.h"
#include "runtimeStats.h"
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef LITHERMAL_PROC_ROOT
#define LITHERMAL_PROC_ROOT "/proc"
#endif

namespace
{
std::atomic<int> adjusted{0}, skipped{0};

bool backgroundEnabled()
{
    const char *value = std::getenv("LITHERMAL_BACKGROUND_NICE");
    return value && value[0] == '1' && !value[1];
}

// Only the first line(s) of each proc file are needed. Avoid allocating a
// buffer based on system size or reading every per-CPU line on large hosts.
using Buffer = char[1024];
bool readPrefix(const char *path, Buffer &data)
{
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    const ssize_t n = read(fd, data, sizeof(data) - 1);
    close(fd);
    if (n <= 0 || memchr(data, '\0', n))
        return false;
    data[n] = '\0';
    return strchr(data, '\n');
}

bool number(const char *&p, uint64_t &result)
{
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p < '0' || *p > '9')
        return false;
    errno = 0;
    char *end;
    result = std::strtoull(p, &end, 10);
    p = end;
    return !errno && (*p == ' ' || *p == '\t' || *p == '\n');
}

struct CpuTicks
{
    uint64_t busy = 0, idle = 0;
    bool valid = false;
};

CpuTicks cpuTicks()
{
    Buffer data;
    if (!readPrefix(LITHERMAL_PROC_ROOT "/stat", data) || strncmp(data, "cpu ", 4))
        return {};
    const char *p = data + 4;
    CpuTicks ticks;
    // user, nice, system, idle, iowait, irq, softirq, steal. Guest time
    // is already included in user/nice. Do not count it twice.
    for (int i = 0; i < 8; ++i)
    {
        uint64_t n;
        auto &counter = (i == 3 || i == 4) ? ticks.idle : ticks.busy;
        if (!number(p, n) || n > UINT64_MAX - counter)
            return {};
        counter += n;
    }
    ticks.valid = true;
    return ticks;
}

int availableKiB()
{
    Buffer data;
    if (!readPrefix(LITHERMAL_PROC_ROOT "/meminfo", data))
        return -1;
    const char *p = strstr(data, "MemAvailable:");
    if (!p || (p != data && p[-1] != '\n'))
        return -1;
    p += sizeof("MemAvailable:") - 1;
    uint64_t n;
    if (!number(p, n) || n > INT_MAX)
        return -1;
    while (*p == ' ' || *p == '\t')
        ++p;
    return strncmp(p, "kB\n", 3) ? -1 : static_cast<int>(n);
}

int rssKiB()
{
    Buffer data;
    if (!readPrefix(LITHERMAL_PROC_ROOT "/self/statm", data))
        return -1;
    const char *p = data;
    const long pageKiB = sysconf(_SC_PAGESIZE) / 1024;
    uint64_t total, resident;
    if (pageKiB <= 0 || !number(p, total) || !number(p, resident) ||
        resident > total || resident > uint64_t(INT_MAX / pageKiB))
        return -1;
    return static_cast<int>(resident * pageKiB);
}

double processMs()
{
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage))
        return -1;
    return 1000.0 * usage.ru_utime.tv_sec + 1000.0 * usage.ru_stime.tv_sec +
           (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000.0;
}
}

void tuneBackgroundThread()
{
    if (!backgroundEnabled())
        return;
    const int saved = errno;
    const auto tid = static_cast<pid_t>(syscall(SYS_gettid));
    // Linux permits targeting an individual TID. The supplied T113 musl's
    // sched_getscheduler wrapper is an ENOSYS stub. Query the kernel directly.
    bool changed = false;
    if (tid > 0 && tid != getpid() && syscall(SYS_sched_getscheduler, tid) == SCHED_OTHER)
    {
        const int current = getpriority(PRIO_PROCESS, tid);
        // Respect boosted, already lowered and unqueryable priorities.
        if (current >= 0 && current < 5)
            changed = setpriority(PRIO_PROCESS, tid, 5) == 0;
    }
    (changed ? adjusted : skipped).fetch_add(1, std::memory_order_relaxed);
    errno = saved;
}

SystemStats systemStats(uint64_t nowMs)
{
    static std::mutex mutex;
    static SystemStats cached;
    static bool sampled = false;
    static uint64_t previousMs = 0;
    static CpuTicks previousTicks;
    static double previousProcessMs = -1;

    std::unique_lock<std::mutex> lock(mutex);
    if (sampled && nowMs >= previousMs && nowMs - previousMs < 1000)
        return cached;

    SystemStats stats;
    const auto ticks = cpuTicks();
    const double cpuMs = processMs();
    const long cores = sysconf(_SC_NPROCESSORS_ONLN);
    if (cores > 0 && cores <= INT_MAX)
        stats.onlineCpus = static_cast<int>(cores);
    if (sampled && nowMs > previousMs && nowMs - previousMs <= INT64_MAX)
    {
        stats.windowMs = static_cast<int64_t>(nowMs - previousMs);
        if (ticks.valid && previousTicks.valid && ticks.busy >= previousTicks.busy &&
            ticks.idle >= previousTicks.idle)
        {
            const double busy = ticks.busy - previousTicks.busy;
            const double idle = ticks.idle - previousTicks.idle;
            if (busy + idle > 0)
                stats.busyPercent = static_cast<int>(100 * busy / (busy + idle) + 0.5);
        }
        if (previousProcessMs >= 0 && cpuMs >= previousProcessMs)
        {
            const double percent = 100 * (cpuMs - previousProcessMs) / stats.windowMs;
            if (percent <= INT_MAX - 1)
                stats.processPercent = static_cast<int>(percent + 0.5);
        }
    }
    previousTicks = ticks;
    previousProcessMs = cpuMs;
    previousMs = nowMs;
    sampled = true;
    stats.rssKiB = rssKiB();
    stats.availableKiB = availableKiB();
    stats.backgroundEnabled = backgroundEnabled();
    stats.backgroundAdjusted = adjusted.load(std::memory_order_relaxed);
    stats.backgroundSkipped = skipped.load(std::memory_order_relaxed);
    cached = stats;
    lock.unlock();
    if (runtimeStatsEnabled())
        fprintf(stderr, "[%llu ms] system window_ms=%lld cpus=%d busy_pct=%d process_pct=%d "
                "rss_kib=%d available_kib=%d background_nice=%d adjusted=%d skipped=%d\n",
                static_cast<unsigned long long>(nowMs), static_cast<long long>(stats.windowMs),
                stats.onlineCpus, stats.busyPercent, stats.processPercent, stats.rssKiB,
                stats.availableKiB, stats.backgroundEnabled, stats.backgroundAdjusted, stats.backgroundSkipped);
    return stats;
}
