#pragma once
#include "cameraUtils.h"
#include "settingsStorage.h"
#include <atomic>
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

// UI posts immutable requests. The worker owns the HTTP client and performs slow writes.
class CameraWorker
{
public:
    void start();
    bool stop();
    void requestCalibration();
    void requestSettingsSave(const settingsStorage_t &settings);
    bool capture(const std::string &base, std::vector<uint8_t> pixels);
    bool capturePending();
    TemperatureSample update(uint32_t session, bool measure, const settingsStorage_t &settings,
                             CameraEvents &events);

private:
    std::thread worker;
    std::atomic<bool> stopping{false};
    std::mutex mutex;
    uint32_t session = 0;
    bool measure = false;
    bool calibrate = false;
    bool saveSettings = false;
    bool capturing = false;
    settingsStorage_t desired{};
    settingsStorage_t toSave{};
    TemperatureSample latest{};
    CameraEvents pending{};
    std::string basename;
    std::vector<uint8_t> snapshot;
    void run();
};

extern CameraWorker cameraWorker;
