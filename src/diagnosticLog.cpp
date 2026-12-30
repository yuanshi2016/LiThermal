#include "diagnosticLog.h"
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <system_error>

#ifndef LITHERMAL_DIAGNOSTIC_DIRECTORY
#define LITHERMAL_DIAGNOSTIC_DIRECTORY "/mnt/UDISK"
#endif
#ifndef LITHERMAL_REVISION
#define LITHERMAL_REVISION "local"
#endif

DiagnosticLog diagnosticLog;

namespace {
constexpr const char *events[] = {
    "video_connected", "video_disconnected", "video_stalled", "sample_frozen", "sample_failed",
    "control_failed", "calibration_failed", "recording_started", "recording_saved", "recording_failed",
    "photo_saved", "photo_failed", "settings_failed", "storage_failed", "low_battery", "display_failed"
};
constexpr size_t eventCount = sizeof(events) / sizeof(events[0]);
static_assert(eventCount == static_cast<size_t>(DiagnosticEvent::Count), "missing diagnostic event name");

uint64_t nowMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

const char *revision()
{
    static constexpr char id[] = LITHERMAL_REVISION;
    if (sizeof(id) <= 1 || sizeof(id) > 49)
        return "local";
    for (size_t i = 0; i + 1 < sizeof(id); ++i)
    {
        const char c = id[i];
        if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
            c != '-' && c != '.' && c != '_' && c != '+')
            return "local";
    }
    return id;
}

const char *errorName(StorageError error)
{
    switch (error)
    {
    case StorageError::None: return "none";
    case StorageError::Full: return "full";
    case StorageError::ReadOnly: return "read_only";
    case StorageError::Changed: return "changed";
    default: return "io";
    }
}

StorageError writeReport(const std::string &text, char (&filename)[16])
{
    // Pin the directory before checking capacity or searching for a free
    // 8.3 name. O_EXCL in writeMediaPart handles a concurrent MTP creation.
    CaptureTarget root(LITHERMAL_DIAGNOSTIC_DIRECTORY "/DIAG");
    if (!root.pin(openStorageDirectory(LITHERMAL_DIAGNOSTIC_DIRECTORY)))
        return storageError(errno);
    const int dir = root.directoryFd();
    const auto space = storageInfo(dir);
    if (space.error != StorageError::None)
        return space.error;
    if (text.size() > space.availableBytes - StorageReserveBytes)
        return StorageError::Full;
    for (unsigned i = 1; i <= 9999; ++i)
    {
        std::snprintf(filename, sizeof(filename), "DIAG%04u.TXT", i);
        struct stat info;
        if (fstatat(dir, filename, &info, AT_SYMLINK_NOFOLLOW) == 0)
            continue;
        if (errno != ENOENT)
            return storageError(errno);
        if (!root.current())
            return StorageError::Changed;
        MediaIdentity file;
        StorageError error = StorageError::None;
        const std::string name(filename);
        if (!writeMediaPart(dir, name, text.data(), text.size(), file, error))
            return error;
        if (syncStorage(dir, error, true) && file.verify(dir, name, text.data(), text.size()) &&
            root.current())
            return StorageError::None;
        file.rollback(dir, name, text.data(), text.size());
        return error == StorageError::None ? StorageError::Changed : error;
    }
    return StorageError::Full;
}
}

std::string DiagnosticLog::report(const DiagnosticSnapshot &s, const History &log, uint64_t now)
{
    // A fixed number of integer fields and at most 64 short event names.
    std::string text;
    text.reserve(6144);
    text += "LiThermal diagnostics v1\nrevision=";
    text += revision();
    text += '\n';
    const auto field = [&](const char *name, auto value) {
        text += name;
        text += '=';
        text += std::to_string(value);
        text += '\n';
    };
    field("clock_ms", now);
    field("uptime_ms", s.uptimeMs);
    field("app_start_ms", s.boot.startMs);
    field("drivers_ready_ms", s.boot.driversReadyMs);
    field("hal_ready_ms", s.boot.halReadyMs);
    field("video_started_ms", s.boot.videoStartedMs);
    field("usb_ready_ms", s.boot.usbReadyMs);
    field("stream_ready_ms", s.boot.streamReadyMs);
    field("first_decoded_ms", s.boot.decodedMs);
    field("first_preview_ms", s.boot.previewMs);
    field("first_sample_ms", s.boot.temperatureMs);
    field("cpu_online", s.system.onlineCpus);
    field("cpu_window_ms", s.system.windowMs);
    field("cpu_busy_pct", s.system.busyPercent);
    field("app_cpu_pct", s.system.processPercent);
    field("app_rss_kib", s.system.rssKiB);
    field("mem_available_kib", s.system.availableKiB);
    field("background_nice", s.system.backgroundEnabled);
    field("background_adjusted", s.system.backgroundAdjusted);
    field("background_skipped", s.system.backgroundSkipped);
    field("video_session", s.videoSession);
    field("video_stats_enabled", s.video.enabled);
    field("decoded", s.video.decoded);
    field("cedar_decoded", s.video.cedarDecoded);
    field("cedar_fallback", s.video.cedarFallback);
    field("jpeg_reused", s.video.reused);
    field("converted", s.video.converted);
    field("skipped", s.video.skipped);
    field("sr_merged", s.video.srMerged);
    field("sr_rejected", s.video.srRejected);
    field("sr_skipped", s.video.srSkipped);
    field("delivered", s.video.delivered);
    field("replaced", s.video.replaced);
    field("reconnects", s.video.reconnects);
    field("decode_us", s.video.decodeUs);
    field("convert_us", s.video.convertUs);
    field("delivery_us", s.video.deliveryUs);
    field("max_decode_us", s.video.maxDecodeUs);
    field("max_convert_us", s.video.maxConvertUs);
    field("max_delivery_us", s.video.maxDeliveryUs);
    field("sample_requests", s.sampling.requests);
    field("sample_failures", s.sampling.failures);
    field("sample_frozen", s.sampling.frozen);
    field("sample_elapsed_ms", s.sampling.elapsedMs);
    field("sample_max_ms", s.sampling.maxMs);
    field("sample_timeouts", s.sampling.timeouts);
    text += "storage_error=";
    text += errorName(s.storage.error);
    text += '\n';
    field("storage_checked_ms", s.storage.checkedMs);
    field("storage_available_bytes", s.storage.availableBytes);
    field("storage_estimate_valid", s.storage.estimateValid);
    field("storage_remaining_seconds", s.storage.remainingSeconds);
    field("flips", s.flips);
    field("cache_failures", s.cacheFailures);
    field("blit_failures", s.blitFailures);
    field("pan_failures", s.panFailures);
    field("cpu_fallbacks", s.cpuFallbacks);
    field("dropped", s.dropped);
    const uint64_t first = log.total > capacity ? log.total - capacity : 0;
    field("events_overwritten", first);
    field("events_suppressed", log.suppressed);
    text += "[monotonic_ms event]\n";
    for (uint64_t i = first; i < log.total; ++i)
    {
        const auto &entry = log.entries[i % capacity];
        text += std::to_string(entry.ms);
        text += ' ';
        text += events[static_cast<size_t>(entry.event)];
        text += '\n';
    }
    return text;
}

void DiagnosticLog::record(DiagnosticEvent event)
{
    const size_t index = static_cast<size_t>(event);
    std::lock_guard<std::mutex> lock(mutex);
    if (stopped || index >= eventCount)
        return;
    const auto now = nowMs();
    if (now < nextAllowed[index])
    {
        ++history.suppressed;
        return;
    }
    nextAllowed[index] = now + 1000;
    history.entries[history.total++ % capacity] = {now, event};
}

bool DiagnosticLog::requestExport(const DiagnosticSnapshot &snapshot)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (stopped || result.state == DiagnosticExport::Saving)
        return false;
    if (writer.joinable())
        writer.join(); // Only after the previous writer published completion.
    result = {};
    result.state = DiagnosticExport::Saving;
    try
    {
        // std::thread owns copies taken at the time of the user's request.
        writer = std::thread(&DiagnosticLog::save, this, snapshot, history, nowMs());
        return true;
    }
    catch (const std::exception &)
    {
        result.state = DiagnosticExport::Failed;
        result.error = StorageError::IO;
        unreported = true;
        return false;
    }
}

void DiagnosticLog::save(const DiagnosticSnapshot &snapshot, const History &log, uint64_t now)
{
    tuneBackgroundThread();
    DiagnosticStatus output;
    try
    {
        output.error = writeReport(report(snapshot, log, now), output.filename);
    }
    catch (const std::bad_alloc &)
    {
        output.error = StorageError::IO;
    }
    const bool ok = output.error == StorageError::None;
    output.state = ok ? DiagnosticExport::Saved : DiagnosticExport::Failed;
    if (!ok)
        output.filename[0] = '\0';
    std::lock_guard<std::mutex> lock(mutex);
    result = output;
    unreported = !ok;
    finished.notify_all();
}

DiagnosticStatus DiagnosticLog::status()
{
    std::lock_guard<std::mutex> lock(mutex);
    if (result.state != DiagnosticExport::Saving && writer.joinable())
        writer.join();
    unreported = false;
    return result;
}

bool DiagnosticLog::stop()
{
    std::unique_lock<std::mutex> lock(mutex);
    stopped = true;
    finished.wait(lock, [this] { return result.state != DiagnosticExport::Saving; });
    if (writer.joinable())
        writer.join();
    return !unreported;
}

DiagnosticLog::~DiagnosticLog()
{
    stop();
}
