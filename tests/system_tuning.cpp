#include "runtimeStats.h"
#include "systemTuning.h"
#include <cassert>
#include <cerrno>
#include <cstring>
#include <sys/resource.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

static void milestones()
{
    constexpr uint64_t start = uint64_t{1} << 40;
    startupMark(StartupStage::DriversReady, start);
    startupBegin(UINT64_MAX);
    assert(startupStats().startMs == -1 && startupStats().driversReadyMs == -1);
    startupBegin(start);
    startupBegin(start + 1);
    startupMark(StartupStage::DriversReady, start - 1);
    startupMark(StartupStage::Count, start);
    startupMark(StartupStage::Preview, UINT64_MAX);
    assert(startupStats().driversReadyMs == -1 && startupStats().previewMs == -1);
    startupMark(StartupStage::DriversReady, start);
    startupMark(StartupStage::HalReady, start + 2);
    startupMark(StartupStage::VideoStarted, start + 4);
    std::thread decoder([] {
        startupMark(StartupStage::UsbReady, start + 5);
        startupMark(StartupStage::StreamReady, start + 6);
        startupMark(StartupStage::Decoded, start + 7);
        startupMark(StartupStage::UsbReady, start + 5000);
    });
    for (int i = 0; i < 100; ++i)
    {
        const auto partial = startupStats();
        if (partial.decodedMs >= 0)
            assert(partial.usbReadyMs == 5 && partial.streamReadyMs == 6);
    }
    decoder.join();
    startupMark(StartupStage::Preview, start + 10);
    startupMark(StartupStage::Temperature, start + 14);
    startupMark(StartupStage::Preview, start + 6000);
    const auto s = startupStats();
    assert(s.startMs == start && s.driversReadyMs == 0 && s.halReadyMs == 2);
    assert(s.videoStartedMs == 4 && s.usbReadyMs == 5 && s.streamReadyMs == 6);
    assert(s.decodedMs == 7 && s.previewMs == 10 && s.temperatureMs == 14);
}

static void put(const char *path, const char *data)
{
    FILE *out = fopen(path, "wb");
    assert(out && fputs(data, out) >= 0 && fclose(out) == 0);
}

static void sampling()
{
    const auto absent = systemStats(0);
    assert(absent.windowMs == -1 && absent.processPercent == -1 && absent.busyPercent == -1);
    assert(absent.availableKiB == -1 && absent.rssKiB == -1);
    assert(!absent.backgroundEnabled && !absent.backgroundAdjusted && !absent.backgroundSkipped);
    assert(mkdir("proc", 0700) == 0 && mkdir("proc/self", 0700) == 0);
    put("proc/stat", "cpu  10 2 3 40 5 1 2 0 0 0\ncpu0 1 0 0 10 0 0 0 0 0 0\n");
    put("proc/meminfo", "MemTotal:  131072 kB\nMemFree: 1 kB\nMemAvailable:   50000 kB\n");
    put("proc/self/statm", "300 20 5 0 0 0 0\n");
    const auto base = systemStats(1000);
    assert(base.onlineCpus > 0 && base.availableKiB == 50000);
    assert(base.rssKiB == 20 * sysconf(_SC_PAGESIZE) / 1024);
    assert(base.busyPercent == -1 && base.processPercent >= 0);

    put("proc/stat", "cpu  20 3 7 90 30 4 9 0 10 0\n");
    put("proc/meminfo", "MemAvailable: 0 kB\n");
    put("proc/self/statm", "0 0\n");
    assert(systemStats(1999).availableKiB == 50000);
    const auto current = systemStats(2000);
    assert(current.windowMs == 1000 && current.busyPercent == 25);
    assert(current.availableKiB == 0 && current.rssKiB == 0);
    put("proc/stat", "cpu  20 3 7 98 32 4 9 0\n");
    assert(systemStats(3000).busyPercent == 0);
    put("proc/stat", "cpu  30 3 7 98 32 4 9 0\n");
    assert(systemStats(4000).busyPercent == 100);
    assert(systemStats(5000).busyPercent == -1); // No CPU ticks.
    put("proc/stat", "cpu  10 2 3 40 5 1 2 0\n");
    assert(systemStats(6000).busyPercent == -1); // Counters reset.
    put("proc/stat", "cpu  10 2 3\ncpu0 10 2 3 40 5 1 2 0\n");
    put("proc/meminfo", "MemAvailable: -1 kB\n");
    put("proc/self/statm", "10 100\n");
    const auto malformed = systemStats(7000);
    assert(malformed.availableKiB == -1 && malformed.rssKiB == -1 && malformed.busyPercent == -1);
    put("proc/stat", "cpu  18446744073709551615 1 0 0 0 0 0 0\n");
    put("proc/meminfo", "MemAvailable: 4294967296 kB\n");
    put("proc/self/statm", "18446744073709551615 18446744073709551615\n");
    const auto overflow = systemStats(8000);
    assert(overflow.availableKiB == -1 && overflow.rssKiB == -1 && overflow.busyPercent == -1);
    put("proc/stat", "cpu  10 2 3 40 5 1 2 0\n");
    put("proc/meminfo", "MemAvailable: 222 MB\n");
    const auto reset = systemStats(100);
    assert(reset.windowMs == -1 && reset.processPercent == -1 && reset.busyPercent == -1);
    assert(reset.availableKiB == -1);
    assert(unlink("proc/stat") == 0 && unlink("proc/meminfo") == 0 && unlink("proc/self/statm") == 0);
    assert(rmdir("proc/self") == 0 && rmdir("proc") == 0);
}

static void priorities()
{
    const auto mainNice = getpriority(PRIO_PROCESS, 0);
    assert(setenv("LITHERMAL_BACKGROUND_NICE", "10", 1) == 0);
    std::thread optOut([] {
        const auto before = getpriority(PRIO_PROCESS, 0);
        tuneBackgroundThread();
        assert(getpriority(PRIO_PROCESS, 0) == before);
    });
    optOut.join();
    const auto off = systemStats(2000);
    assert(!off.backgroundEnabled && !off.backgroundAdjusted && !off.backgroundSkipped);
    assert(setenv("LITHERMAL_BACKGROUND_NICE", "1", 1) == 0);
    tuneBackgroundThread(); // Explicitly protected main thread.
    assert(getpriority(PRIO_PROCESS, 0) == mainNice);
    bool changed = false;
    std::thread worker([&] {
        const auto before = getpriority(PRIO_PROCESS, 0);
        errno = EAGAIN;
        tuneBackgroundThread();
        assert(errno == EAGAIN);
        const auto after = getpriority(PRIO_PROCESS, 0);
        changed = before != after;
        if (changed)
            assert(before >= 0 && before < 5 && after == 5);
        tuneBackgroundThread();
        assert(getpriority(PRIO_PROCESS, 0) == after);
    });
    worker.join();
    const auto on = systemStats(3000);
    assert(on.backgroundEnabled && on.backgroundAdjusted == int(changed));
    assert(on.backgroundSkipped == 3 - int(changed));
    assert(getpriority(PRIO_PROCESS, 0) == mainNice);
}

int main()
{
    assert(!strcmp(LITHERMAL_PROC_ROOT, "proc"));
    char folder[] = "/tmp/lithermal-system-XXXXXX";
    assert(mkdtemp(folder) && chdir(folder) == 0);
    assert(unsetenv("LITHERMAL_BACKGROUND_NICE") == 0);
    milestones();
    sampling();
    priorities();
    assert(chdir("/") == 0 && rmdir(folder) == 0);
    puts("PASS first startup milestones, bounded proc sampling and opt-in per-thread nice");
}
