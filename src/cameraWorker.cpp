#include "cameraWorker.h"
#include "videoCodec.h"
#include "utils/mediaFile.h"
#include <algorithm>
#include <chrono>
#define TJE_IMPLEMENTATION
#include "utils/tiny_jpeg.h"

CameraWorker cameraWorker;

static bool encodePhoto(const std::string &base, const std::vector<uint8_t> &pixels)
{
    if (pixels.size() != PreviewBytes)
        return false;
    std::vector<uint8_t> jpeg;
    auto append = [](void *context, void *data, int size) {
        auto &out = *static_cast<std::vector<uint8_t> *>(context);
        auto *bytes = static_cast<uint8_t *>(data);
        out.insert(out.end(), bytes, bytes + size);
    };
    return tje_encode_with_func(append, &jpeg, 3, PreviewWidth, PreviewHeight, 4, pixels.data()) &&
           writeNewFile(base + ".jpeg", jpeg.data(), jpeg.size());
}

void CameraWorker::start()
{
    std::lock_guard<std::mutex> lock(mutex);
    if (running)
        return;
    running = true;
    session = intervalMs = 0;
    latest = {};
    pending = {};
    calibrate = false;
    worker = std::thread(&CameraWorker::run, this);
    saver = std::thread(&CameraWorker::save, this);
}

bool CameraWorker::stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        running = false;
    }
    cameraWake.notify_one();
    saveWake.notify_one();
    if (worker.joinable())
        worker.join();
    if (saver.joinable())
        saver.join();
    return !pending.photoFailed && !pending.settingsFailed;
}

void CameraWorker::requestCalibration()
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!running)
        return;
    if (!session)
    {
        pending.calibrationFailed = true;
        return;
    }
    calibrate = true;
    cameraWake.notify_one();
}

void CameraWorker::requestSettingsSave(const settingsStorage_t &settings)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!running)
        return;
    toSave = settings;
    saveSettings = true;
    saveWake.notify_one();
}

bool CameraWorker::capturePending()
{
    std::lock_guard<std::mutex> lock(mutex);
    return captureSession != 0;
}

bool CameraWorker::capture(const std::string &base, std::vector<uint8_t> pixels)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!running || !session || captureSession || base.empty())
        return false;
    basename = base;
    snapshot = std::move(pixels);
    captureSession = session;
    saveWake.notify_one();
    return true;
}

static uint32_t pollInterval(const settingsStorage_t &settings)
{
    if (!settings.use4117Cursors && (settings.enableMaxValueDisplay || settings.enableMinValueDisplay))
        return 40;
    if (!settings.enableGraph)
        return 0;
    // Chart modes are 40, 100, 500 ms and slower. Leave time for network
    // latency before a valid sample expires, even between slow chart ticks.
    if (settings.graphRefreshInterval == 0)
        return 40;
    return settings.graphRefreshInterval == 1 ? 100 : TemperatureFreshMs / 2;
}

TemperatureSample CameraWorker::update(uint32_t id, bool live, const settingsStorage_t &settings,
                                       CameraEvents &events)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!running)
    {
        events = {};
        return {};
    }
    events = pending;
    pending = {};
    const uint32_t interval = id && live ? pollInterval(settings) : 0;
    const int newPalette = settings.colorPalette;
    const int newCenter = settings.enableCenterValueDisplay != 0;
    const int newCursors = settings.use4117Cursors ?
        (settings.enableMinValueDisplay ? 1 : 0) | (settings.enableMaxValueDisplay ? 2 : 0) : 0;
    if (session != id && calibrate)
    {
        calibrate = false;
        events.calibrationFailed = true;
    }
    if (session != id || (intervalMs == 0) != (interval == 0))
    {
        // A short pause can begin and end during one GET, without changing id.
        ++measurementEpoch;
        latest = {};
    }
    if (session != id || intervalMs != interval || palette != newPalette ||
        center != newCenter || cursors != newCursors)
    {
        session = id;
        intervalMs = interval;
        palette = newPalette;
        center = newCenter;
        cursors = newCursors;
        cameraWake.notify_one();
    }
    auto sample = latest;
    if (id && !interval)
    {
        sample.session = id;
        sample.state = TemperatureState::Idle;
    }
    else
        sample.state = sample.status(monotonicMs(), id);
    return sample;
}

void CameraWorker::save()
{
    CameraUtils camera;
    camera.initHTTPClient();
    for (;;)
    {
        std::unique_lock<std::mutex> lock(mutex);
        saveWake.wait(lock, [&] { return !running || captureSession || saveSettings; });
        if (captureSession)
        {
            auto base = std::move(basename);
            auto pixels = std::move(snapshot);
            const bool sameSession = session == captureSession;
            lock.unlock();
            // A copied screen is self-contained. A queued RAW request must
            // never be sent to a replacement camera connection.
            const bool ok = pixels.empty() ? sameSession && camera.readJpegWithExtra(base) :
                                             encodePhoto(base, pixels);
            lock.lock();
            if (ok)
                pending.photoSaved = true;
            else
                pending.photoFailed = true;
            captureSession = 0;
            lock.unlock();
        }
        else if (saveSettings)
        {
            auto settings = toSave;
            saveSettings = false;
            lock.unlock();
            const bool ok = settings_write(settings);
            lock.lock();
            if (!ok)
                pending.settingsFailed = true;
        }
        else
            return; // All work accepted before stop() has been drained.
    }
}

void CameraWorker::run()
{
    CameraUtils camera(running);
    camera.initHTTPClient();
    struct Option
    {
        int applied = -1;
        uint64_t nextAttempt = 0;
    };
    Option paletteState, centerState, cursorState;
    uint32_t previousSession = 0, lastEpoch = 0, sequence = 0;
    uint64_t lastRead = 0;
    std::unique_lock<std::mutex> lock(mutex);
    while (running)
    {
        const bool connected = session != previousSession;
        if (connected)
        {
            previousSession = session;
            paletteState = centerState = cursorState = {};
        }
        if (calibrate)
        {
            calibrate = false;
            lock.unlock();
            const bool ok = camera.calibrateManually();
            lock.lock();
            if (!ok)
                pending.calibrationFailed = true;
            continue;
        }

        const uint64_t now = monotonicMs();
        uint64_t due = UINT64_MAX;
        if (intervalMs)
            due = lastEpoch == measurementEpoch ? lastRead + intervalMs : 0;
        // Start a new connection with its palette. Between subsequent
        // configuration requests give any due temperature read priority.
        if (!connected && now >= due)
        {
            lastEpoch = measurementEpoch;
            lock.unlock();
            auto sample = camera.getTemperature();
            lastRead = monotonicMs();
            lock.lock();
            if (running && lastEpoch == measurementEpoch)
            {
                sample.session = session;
                sample.sequence = ++sequence;
                latest = sample;
            }
            continue;
        }

        // Each field backs off independently. An unchanged UI tick cannot
        // resubmit a failed request or postpone the next measurement.
        auto configure = [&](Option &option, int wanted, auto write) {
            if (!session || option.applied == wanted)
                return false;
            if (now < option.nextAttempt)
            {
                due = std::min(due, option.nextAttempt);
                return false;
            }
            lock.unlock();
            const bool ok = write(wanted);
            if (ok)
                option.applied = wanted;
            option.nextAttempt = monotonicMs() + (ok ? 100 : 2000);
            lock.lock();
            return true;
        };
        if (configure(paletteState, palette, [&](int v) { return camera.setColorPalette(v); }) ||
            configure(centerState, center, [&](int v) { return camera.setCenterMeasure(v); }) ||
            configure(cursorState, cursors, [&](int v) { return camera.set4117Cursor(v & 1, v & 2); }))
            continue;

        if (due == UINT64_MAX)
            cameraWake.wait(lock);
        else if (due > now)
            cameraWake.wait_for(lock, std::chrono::milliseconds(due - now));
    }
}
