#pragma once
#include "cameraUtils.h"
#include "settingsStorage.h"
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

// Independent completions may arrive between two UI ticks.
struct CameraEvents
{
    bool photoSaved = false;
    bool photoFailed = false;
    bool settingsFailed = false;
    bool calibrationFailed = false;
};

// The UI owns start/stop. Each thread owns its HTTP client, and neither holds
// the handoff mutex during a request, encoding or file I/O.
class CameraWorker
{
public:
    void start();
    bool stop();
    void requestCalibration();
    void requestSettingsSave(const settingsStorage_t &settings);
    bool capture(const std::string &base, std::vector<uint8_t> pixels);
    bool capturePending();
    TemperatureSample update(uint32_t session, bool live, const settingsStorage_t &settings,
                             CameraEvents &events);

private:
    std::thread worker, saver;
    std::mutex mutex;
    std::condition_variable cameraWake, saveWake;
    std::atomic<bool> running{false}; // Also observed during control HTTP I/O.
    uint32_t session = 0;
    CameraEvents pending{};

    uint32_t intervalMs = 0;
    uint32_t measurementEpoch = 0;
    bool calibrate = false;
    int palette = 0, center = 0, cursors = 0;
    TemperatureSample latest{};
    void run();

    // Coalesce settings to the newest copy. Only one photo may be outstanding.
    bool saveSettings = false;
    settingsStorage_t toSave{};
    uint32_t captureSession = 0;
    std::string basename;
    std::vector<uint8_t> snapshot;
    void save();
};

extern CameraWorker cameraWorker;
