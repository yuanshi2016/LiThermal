// The test build must redirect exports into the private directory below.
#include "diagnosticLog.h"
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <fcntl.h>
#include <iterator>
#include <sstream>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>

using Event = DiagnosticEvent;
using State = DiagnosticExport;
static const char *first = "UDISK/DIAG0001.TXT";
static const char *second = "UDISK/DIAG0002.TXT";
static const char *third = "UDISK/DIAG0003.TXT";
enum class Action { Normal, Stall, Fail, Replace, Swap };
static std::atomic<Action> syncAction{Action::Normal};
static std::atomic<bool> stalled{false}, readOnly{false};
static std::atomic<unsigned> available{32 * 1024 * 1024};

template<class Predicate>
static void waitFor(Predicate ready)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready())
    {
        assert(std::chrono::steady_clock::now() < end);
        usleep(1000);
    }
}

static void createHostFile()
{
    std::ofstream file(first);
    file << "host";
    file.close();
    assert(file);
}

static std::string contents(const char *path)
{
    std::ifstream file(path);
    assert(file);
    return {std::istreambuf_iterator<char>(file), {}};
}

extern "C" int fstatvfs(int fd, struct statvfs *info) noexcept(noexcept(::fstatvfs(fd, info)))
{
    assert(fd >= 0);
    *info = {};
    info->f_frsize = 1;
    info->f_bavail = available.load();
    info->f_flag = readOnly ? ST_RDONLY : 0;
    return 0;
}

// Replace the containing directory after the final read-back, when the
// file descriptor is still bound to the old medium.
static std::atomic<bool> changeOnVerify{false};
extern "C" int __real_close(int);
extern "C" int __wrap_close(int fd)
{
    if (changeOnVerify && (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY)
    {
        struct stat st, expected;
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && !stat(first, &expected) &&
            st.st_dev == expected.st_dev && st.st_ino == expected.st_ino && changeOnVerify.exchange(false))
        {
            assert(rename("UDISK", "old") == 0 && mkdir("UDISK", 0700) == 0);
            createHostFile();
        }
    }
    return __real_close(fd);
}

extern "C" int fsync(int fd)
{
    switch (syncAction.exchange(Action::Normal))
    {
    case Action::Stall:
        stalled = true;
        waitFor([] { return !stalled; });
        break;
    case Action::Fail:
        errno = EIO;
        return -1;
    case Action::Replace:
        assert(unlink(first) == 0);
        createHostFile();
        break;
    case Action::Swap:
        assert(rename("UDISK", "old") == 0 && mkdir("UDISK", 0700) == 0);
        createHostFile();
        break;
    default: break;
    }
    return static_cast<int>(syscall(SYS_fsync, fd));
}

static DiagnosticStatus completion(DiagnosticLog &log)
{
    DiagnosticStatus result;
    waitFor([&] {
        result = log.status();
        return result.state != State::Saving;
    });
    return result;
}

static void snapshot()
{
    DiagnosticLog log;
    assert(log.status().state == State::Idle);
    for (unsigned i = 0; i < 100; ++i)
        log.record(Event::VideoConnected);
    log.record(Event::SampleFrozen);
    log.record(Event::Count);
    log.record(static_cast<Event>(255));
    assert(access("UDISK", F_OK) != 0 && mkdir("UDISK", 0700) == 0);
    createHostFile();
    assert(symlink("DIAG0001.TXT", second) == 0);
    DiagnosticSnapshot sample;
    sample.uptimeMs = UINT64_MAX;
    sample.videoSession = 17;
    sample.boot.previewMs = 735;
    sample.system.rssKiB = 23000;
    sample.video.cedarDecoded = 800;
    sample.video.reused = 19;
    sample.video.enabled = true;
    sample.video.decoded = 3584;
    sample.video.maxDeliveryUs = 49187;
    sample.sampling.requests = 291;
    sample.sampling.frozen = 12;
    sample.storage.error = StorageError::Changed;
    sample.storage.availableBytes = uint64_t{8} << 30;
    sample.flips = 54;
    sample.cpuFallbacks = 7;
    syncAction = Action::Stall;
    assert(log.requestExport(sample));
    sample = {};
    waitFor([] { return stalled.load(); });
    assert(!log.requestExport(sample) && log.status().state == State::Saving);
    log.record(Event::PhotoFailed);
    stalled = false;
    auto result = completion(log);
    assert(result.state == State::Saved && result.error == StorageError::None);
    assert(!strcmp(result.filename, "DIAG0003.TXT"));
    assert(contents(first) == "host" && contents(second) == "host");
    const auto text = contents(third);
    for (auto field : {"uptime_ms=18446744073709551615", "video_session=17", "decoded=3584",
                       "first_preview_ms=735", "first_sample_ms=-1", "app_rss_kib=23000",
                       "cpu_window_ms=-1", "cedar_decoded=800", "cedar_fallback=0", "jpeg_reused=19",
                       "max_delivery_us=49187", "sample_requests=291", "sample_frozen=12",
                       "storage_error=changed", "storage_available_bytes=8589934592",
                       "flips=54", "cpu_fallbacks=7", "events_suppressed=99",
                       " video_connected", " sample_frozen"})
        assert(text.find(field) != std::string::npos);
#ifndef LITHERMAL_REVISION
    assert(text.find("revision=local\n") != std::string::npos);
#endif
    for (auto forbidden : {"://", "@", "password", "authorization", "temperature", "photo_failed", "UDISK"})
        assert(text.find(forbidden) == std::string::npos);
    assert(unlink(third) == 0 && unlink(second) == 0 && unlink(first) == 0);
    assert(log.requestExport(sample) && completion(log).state == State::Saved);
    assert(contents(first).find(" photo_failed") != std::string::npos && unlink(first) == 0);
    assert(log.stop());
    puts("PASS explicit snapshot, redacted fields, duplicate suppression and no replacement of files or links");
}

static void wrap()
{
    DiagnosticLog log;
    constexpr unsigned kinds = static_cast<unsigned>(Event::Count);
    constexpr unsigned rounds = 64 / kinds + 1;
    for (unsigned i = 0; i < rounds; ++i)
    {
        if (i)
            usleep(1020000);
        for (unsigned n = 0; n < kinds; ++n)
            log.record(static_cast<Event>(n));
    }
    assert(log.requestExport({}) && completion(log).state == State::Saved);
    const auto text = contents(first);
    assert(text.size() < 6144);
    assert(text.find("events_overwritten=" + std::to_string(kinds * rounds - 64) + "\n") != std::string::npos);
    const std::string marker = "[monotonic_ms event]\n";
    const auto start = text.find(marker);
    assert(start != std::string::npos);
    std::istringstream rows(text.substr(start + marker.size()));
    uint64_t previous = 0, stamp;
    std::string name;
    unsigned count = 0;
    while (rows >> stamp >> name)
    {
        assert(stamp >= previous);
        previous = stamp;
        ++count;
    }
    assert(count == 64 && unlink(first) == 0);
    puts("PASS bounded event history in monotonic order after rollover");
}

static void failures()
{
    DiagnosticLog log;
    auto fail = [&](StorageError error) {
        assert(log.requestExport({}));
        const auto result = completion(log);
        assert(result.state == State::Failed && result.error == error && !result.filename[0]);
    };
    available = StorageReserveBytes + 32;
    fail(StorageError::Full);
    available = StorageReserveBytes + 65536;
    readOnly = true;
    fail(StorageError::ReadOnly);
    readOnly = false;
    syncAction = Action::Fail;
    fail(StorageError::IO);
    assert(access(first, F_OK) != 0);
    for (auto action : {Action::Replace, Action::Swap})
    {
        syncAction = action;
        fail(StorageError::Changed);
        assert(contents(first) == "host" && unlink(first) == 0);
    }
    assert(rmdir("old") == 0);
    changeOnVerify = true;
    fail(StorageError::Changed);
    assert(!changeOnVerify && contents(first) == "host" && unlink(first) == 0);
    assert(rmdir("old") == 0 && rmdir("UDISK") == 0 && symlink(".", "UDISK") == 0);
    assert(log.requestExport({}) && completion(log).state == State::Failed);
    assert(access("DIAG0001.TXT", F_OK) != 0 && unlink("UDISK") == 0 && mkdir("UDISK", 0700) == 0);
    assert(log.stop()); // All failed exports were already observed.
    puts("PASS capacity reserve, read-only, sync failure, MTP replacement, directory swap and symlink rejection");
}

static void shutdown()
{
    DiagnosticLog log;
    syncAction = Action::Stall;
    assert(log.requestExport({}));
    waitFor([] { return stalled.load(); });
    std::atomic<bool> done{false};
    std::thread closer([&] { assert(log.stop()); done = true; });
    std::thread producers[3];
    for (auto &producer : producers)
        producer = std::thread([&] {
            for (int i = 0; i < 500; ++i)
                log.record(Event::DisplayFailed);
        });
    for (auto &producer : producers)
        producer.join();
    usleep(30000);
    assert(!done && log.status().state == State::Saving && !log.requestExport({}));
    stalled = false;
    closer.join();
    assert(done && log.status().state == State::Saved && !log.requestExport({}));
    assert(unlink(first) == 0);
    syncAction = Action::Fail;
    assert(diagnosticLog.requestExport({}) && !diagnosticLog.stop());
    assert(diagnosticLog.status().state == State::Failed && diagnosticLog.stop());
    puts("PASS asynchronous write, shutdown drain, stopped rejection and unseen failure reporting");
}

int main()
{
    assert(!strcmp(LITHERMAL_DIAGNOSTIC_DIRECTORY, "UDISK"));
    char root[] = "/tmp/lithermal-diag-XXXXXX";
    assert(mkdtemp(root) && chdir(root) == 0);
    snapshot();
    wrap();
    failures();
    shutdown();
    assert(rmdir("UDISK") == 0 && chdir("/") == 0 && rmdir(root) == 0);
}
