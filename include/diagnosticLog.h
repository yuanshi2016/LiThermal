#pragma once
#include "cameraWorker.h"
#include "runtimeStats.h"
#include "systemTuning.h"
#include "videoPlayer.h"
#include <condition_variable>
#include <mutex>
#include <thread>

// Keep the input surface numeric. Never accept messages, URLs, frames,
// camera settings or individual readings from a caller.
enum class DiagnosticEvent : uint8_t
{
    VideoConnected, VideoDisconnected, VideoStalled, SampleFrozen, SampleFailed,
    ControlFailed, CalibrationFailed, RecordingStarted, RecordingSaved, RecordingFailed,
    PhotoSaved, PhotoFailed, SettingsFailed, StorageFailed, LowBattery, DisplayFailed, Count
};

struct DiagnosticSnapshot
{
    uint64_t uptimeMs = 0;
    uint32_t videoSession = 0;
    StartupStats boot{};
    SystemStats system{};
    VideoStats video{};
    SamplingStats sampling{};
    StorageInfo storage{};
    uint64_t flips = 0, cacheFailures = 0, blitFailures = 0;
    uint64_t panFailures = 0, cpuFallbacks = 0, dropped = 0;
};

enum class DiagnosticExport { Idle, Saving, Saved, Failed };
struct DiagnosticStatus
{
    DiagnosticExport state = DiagnosticExport::Idle;
    StorageError error = StorageError::None;
    char filename[16]{}; // Basename of a completed export only.
};

class DiagnosticLog
{
public:
    ~DiagnosticLog();
    void record(DiagnosticEvent event);
    bool requestExport(const DiagnosticSnapshot &snapshot);
    DiagnosticStatus status(); // Observing a failure acknowledges it.
    bool stop(); // Drain the accepted export. False for an unobserved failure.

private:
    static constexpr size_t capacity = 64;
    struct Entry
    {
        uint64_t ms;
        DiagnosticEvent event;
    };
    struct History
    {
        Entry entries[capacity]{};
        uint64_t total = 0, suppressed = 0;
    };
    std::mutex mutex;
    std::condition_variable finished;
    std::thread writer;
    uint64_t nextAllowed[static_cast<size_t>(DiagnosticEvent::Count)]{};
    History history{};
    DiagnosticStatus result{};
    bool stopped = false, unreported = false;

    static std::string report(const DiagnosticSnapshot &snapshot, const History &events, uint64_t now);
    void save(const DiagnosticSnapshot &snapshot, const History &events, uint64_t now);
};

extern DiagnosticLog diagnosticLog;
