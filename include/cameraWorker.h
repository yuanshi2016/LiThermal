#pragma once
#include "cameraUtils.h"
#include "settingsStorage.h"
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

// Submitted means HTTP success for this session's requested settings.
// The module's actual configuration has not been read back.
enum class CameraControlState { Idle, Pending, Failed, Retrying, Submitted };

// Cumulative since start(), including reconnects. Frozen readings are
// separate from failures. Timeouts are the subset taking at least 500 ms.
struct SamplingStats
{
    uint64_t requests = 0, failures = 0, frozen = 0;
    uint64_t elapsedMs = 0, maxMs = 0, timeouts = 0;
};

struct CameraEvents
{
    // Independent completions may arrive between two UI ticks.
    bool photoSaved = false;
    bool photoFailed = false;
    bool photoOutOfMemory = false;
    bool settingsFailed = false;
    bool calibrationFailed = false;
    StorageError photoError = StorageError::None;
    PhotoDetail detail = PhotoDetail::Off;
    // These are snapshots, not one-shot events. Sequence zero means no
    // recording sample has completed since the consumer or session changed.
    CameraControlState control = CameraControlState::Idle;
    TemperatureSample recordingSample{};
    SamplingStats sampling{};
};

// The UI owns start/stop. Sampling, controls and saving each own an HTTP
// client. The handoff mutex is never held over a request, encoding or file I/O.
class CameraWorker
{
public:
    void start();
    bool stop();
    void requestCalibration();
    void requestSettingsSave(const settingsStorage_t &settings);
    bool capture(const CaptureTarget &base, std::vector<uint8_t> pixels, bool enhanced = false);
    bool capturePending();
    // Single USB worker, one read at a time. A cancellation or failed
    // exposure completes with no bytes. Capture always takes priority.
    bool requestPlane();
    void cancelPlane();
    bool takePlane(std::string &bytes, uint64_t &received);
    TemperatureSample update(uint32_t session, bool live, const settingsStorage_t &settings,
                             CameraEvents &events, bool recordTemperature = false);

private:
    std::thread sampler, controller, saver;
    std::mutex mutex;
    std::condition_variable sampleWake, controlWake, saveWake;
    bool running = false;
    // Only the owning worker starts another request after cancellation.
    std::atomic<bool> sampleActive{false}, controlActive{false}, rawActive{false};
    std::atomic<bool> burstActive{false};
    bool captureEnhanced = false;
    std::atomic<bool> planeActive{false};
    bool planeReading = false;
    std::string plane;
    uint64_t planeTime = 0;
    void dropPlane();
    uint32_t session = 0;
    CameraEvents pending{};

    struct Consumer
    {
        bool enabled = false;
        bool accept = false; // May the in-flight request still publish here?
        TemperatureSample latest{};
    };
    Consumer display, recording;
    SamplingStats sampling{};
    uint32_t intervalMs = 0;
    void sample();

    // A mode and its active levels are submitted in the same PUT.
    struct ControlValue
    {
        uint32_t value = 0, level = 0, temporal = 0;
        bool operator==(const ControlValue &other) const
        {
            return value == other.value && level == other.level && temporal == other.temporal;
        }
    };
    struct Option
    {
        ControlValue wanted{};
        uint64_t nextAttempt = 0;
        CameraControlState state = CameraControlState::Idle;
    };
    Option palette, center, cursors, noise, detail;
    bool calibrate = false;
    bool calibrating = false;
    CameraControlState controlState() const;
    void control();

    // Coalesce settings to the newest copy. Only one photo may be outstanding.
    bool saveSettings = false;
    settingsStorage_t toSave{};
    uint32_t captureSession = 0;
    CaptureTarget basename;
    std::vector<uint8_t> snapshot;
    void save();
};

extern CameraWorker cameraWorker;
