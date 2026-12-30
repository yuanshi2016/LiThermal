#include "cameraWorker.h"
#include "videoCodec.h"
#include "utils/mediaFile.h"
#include <algorithm>
#include <chrono>
#include <new>
#include "utils/tiny_jpeg.h"

CameraWorker cameraWorker;

// Do not let a transient allocation failure on an HTTP or storage worker
// terminate a concurrent recording. A default sample is invalid.
template <typename Request>
static auto attempt(Request request, bool *exhausted = nullptr) -> decltype(request())
{
    try { return request(); }
    catch (const std::bad_alloc &)
    {
        if (exhausted)
            *exhausted = true;
        return {};
    }
}

static bool encodePhoto(const CaptureTarget &base, const std::vector<uint8_t> &pixels, StorageError *error)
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
           writePhoto(base, jpeg.data(), jpeg.size(), error);
}

void CameraWorker::start()
{
    std::lock_guard<std::mutex> lock(mutex);
    if (running)
        return;
    running = true;
    session = intervalMs = 0;
    display = recording = {};
    sampling = {};
    palette = center = cursors = noise = detail = {};
    pending = {};
    calibrate = calibrating = false;
    sampler = std::thread(&CameraWorker::sample, this);
    controller = std::thread(&CameraWorker::control, this);
    saver = std::thread(&CameraWorker::save, this);
}

bool CameraWorker::stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        running = false;
        dropPlane();
        sampleActive = false;
        controlActive = false;
        burstActive = false;
        // The saver still owns its accepted photo, including its RAW deadline.
    }
    sampleWake.notify_one();
    controlWake.notify_one();
    saveWake.notify_one();
    if (sampler.joinable())
        sampler.join();
    if (controller.joinable())
        controller.join();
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
    dropPlane();
    calibrate = true;
    burstActive = false;
    controlWake.notify_one();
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

bool CameraWorker::capture(const CaptureTarget &base, std::vector<uint8_t> pixels, bool enhanced)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!running || !session || captureSession || base.empty())
        return false;
    dropPlane();
    basename = base;
    rawActive = pixels.empty();
    captureEnhanced = enhanced && pixels.empty();
    burstActive = captureEnhanced && !calibrate && !calibrating;
    snapshot = std::move(pixels);
    captureSession = session;
    saveWake.notify_one();
    return true;
}

void CameraWorker::dropPlane()
{
    planeActive = false;
    planeTime = 0;
    plane.clear();
}

void CameraWorker::cancelPlane()
{
    std::lock_guard<std::mutex> lock(mutex);
    dropPlane();
}

bool CameraWorker::requestPlane()
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!running || !session || captureSession || calibrating || calibrate || planeActive || planeReading)
        return false;
    planeActive = true;
    saveWake.notify_one();
    return true;
}

bool CameraWorker::takePlane(std::string &bytes, uint64_t &received)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (planeActive && !planeTime)
        return false;
    bytes.swap(plane);
    received = planeTime;
    dropPlane();
    return true;
}

static uint32_t pollInterval(const settingsStorage_t &settings)
{
    if ((!settings.use4117Cursors && (settings.enableMaxValueDisplay || settings.enableMinValueDisplay)) ||
        (settings.enableGraph && settings.graphRefreshInterval == 0))
        return 40;
    if (settings.enableHighAlarm || settings.enableLowAlarm || settings.showPeak ||
        (settings.enableGraph && settings.graphRefreshInterval == 1))
        return 100;
    // Leave time for network latency even between slow chart ticks.
    return settings.enableGraph ? TemperatureFreshMs / 2 : 0;
}

CameraControlState CameraWorker::controlState() const
{
    if (!session)
        return CameraControlState::Idle;
    auto state = CameraControlState::Submitted;
    for (auto option : {&palette, &center, &cursors, &noise, &detail})
    {
        if (option->state == CameraControlState::Retrying)
            return CameraControlState::Retrying;
        if (option->state == CameraControlState::Failed)
            state = CameraControlState::Failed;
        else if (option->state == CameraControlState::Pending && state == CameraControlState::Submitted)
            state = CameraControlState::Pending;
    }
    return state;
}

TemperatureSample CameraWorker::update(uint32_t id, bool live, const settingsStorage_t &settings,
                                       CameraEvents &events, bool recordTemperature)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!running)
    {
        events = {};
        return {};
    }
    events = pending;
    pending = {};
    events.sampling = sampling;
    const bool changed = session != id;
    if (changed)
    {
        session = id;
        dropPlane();
        controlActive = false;
        rawActive = false;
        burstActive = false;
        palette = center = cursors = noise = detail = {};
        events.calibrationFailed |= calibrate;
        calibrate = false;
    }

    bool configure = changed;
    auto request = [&](Option &option, ControlValue wanted, bool send = true) {
        if (!send)
        {
            option.state = CameraControlState::Idle;
            return;
        }
        if (option.state != CameraControlState::Idle && option.wanted == wanted)
            return;
        option.wanted = wanted;
        option.state = CameraControlState::Pending;
        configure = true;
    };
    request(palette, {settings.colorPalette});
    request(center, {settings.enableCenterValueDisplay != 0});
    request(cursors, {settings.use4117Cursors ?
        (settings.enableMinValueDisplay ? 1u : 0u) | (settings.enableMaxValueDisplay ? 2u : 0u) : 0u});
    // Mode zero leaves the module untouched. Ignore inactive levels so
    // editing them cannot retrigger a close or a general-mode command.
    request(noise, {settings.noiseMode, settings.noiseMode >= 2 ? settings.noiseSpatial : 0,
                    settings.noiseMode == 3 ? settings.noiseTemporal : 0}, settings.noiseMode != 0);
    request(detail, {settings.detailMode, settings.detailMode == 2 ? settings.detailStrength : 0},
            settings.detailMode != 0);
    if (configure)
        controlWake.notify_one();
    events.control = controlState();

    // A consumer can stop and resume within one GET. Even then it must not
    // inherit that response, while the other consumer may still need it.
    const auto demand = [changed](Consumer &consumer, bool enable) {
        if (changed || !enable)
            consumer = {};
        consumer.enabled = enable;
    };
    uint32_t interval = id && live ? pollInterval(settings) : 0;
    demand(display, interval != 0);
    demand(recording, id && recordTemperature);
    if (recording.enabled && (!interval || interval > 100))
        interval = 100;
    const bool restart = sampleActive && !display.accept && !recording.accept;
    if (restart)
        sampleActive = false;
    if (changed || restart || intervalMs != interval)
    {
        intervalMs = interval;
        sampleWake.notify_one();
    }

    const auto now = monotonicMs();
    events.recordingSample = recording.latest;
    events.recordingSample.state = recording.latest.status(now, id);
    auto result = display.latest;
    if (id && !display.enabled)
    {
        result.session = id;
        result.state = TemperatureState::Idle;
    }
    else
        result.state = result.status(now, id);
    return result;
}

void CameraWorker::sample()
{
    CameraUtils camera(sampleActive);
    attempt([&] { camera.initHTTPClient(); return true; });
    uint32_t sequence = 0;
    uint64_t lastRead = 0;
    std::unique_lock<std::mutex> lock(mutex);
    while (running)
    {
        if (!intervalMs)
        {
            sampleWake.wait(lock);
            continue;
        }
        const auto now = monotonicMs();
        const auto due = lastRead + intervalMs;
        if (sampleActive && due > now)
        {
            sampleWake.wait_for(lock, std::chrono::milliseconds(due - now));
            continue;
        }
        display.accept = display.enabled;
        recording.accept = recording.enabled;
        sampleActive = true;
        lock.unlock();
        const auto started = monotonicMs();
        auto result = attempt([&] { return camera.getTemperature(); });
        lastRead = monotonicMs();
        lock.lock();
        if (!sampleActive)
            continue;
        const auto elapsed = lastRead - started;
        ++sampling.requests;
        sampling.elapsedMs += elapsed;
        sampling.maxMs = std::max(sampling.maxMs, elapsed);
        if (elapsed >= TemperatureFreshMs)
        {
            ++sampling.timeouts;
            result = {};
        }
        if (result.state == TemperatureState::Frozen)
            ++sampling.frozen;
        else if (result.state != TemperatureState::Valid)
            ++sampling.failures;
        // Keep failed attempts identifiable in a recording too. They carry
        // no temperature, only the time at which the failure became known.
        if (!result.receivedMs && result.state == TemperatureState::Stale)
            result.receivedMs = lastRead;
        result.session = session;
        if (!++sequence)
            ++sequence;
        result.sequence = sequence;
        if (display.accept)
            display.latest = result;
        if (recording.accept)
            recording.latest = result;
    }
}

void CameraWorker::save()
{
    CameraUtils camera(rawActive);
    attempt([&] { camera.initHTTPClient(); return true; });
    for (;;)
    {
        std::unique_lock<std::mutex> lock(mutex);
        saveWake.wait(lock, [&] { return !running || captureSession || saveSettings || (planeActive && !planeTime); });
        if (captureSession)
        {
            auto base = std::move(basename);
            auto pixels = std::move(snapshot);
            const bool sameSession = rawActive && session == captureSession;
            const bool enhanced = captureEnhanced;
            lock.unlock();
            // A copied screen is self-contained. A queued RAW request must
            // never be sent to a replacement camera connection.
            StorageError error = StorageError::None;
            PhotoBurst burst{burstActive};
            bool outOfMemory = false;
            const bool ok = attempt([&] {
                return pixels.empty() ? sameSession && camera.readJpegWithExtra(base, &error, enhanced ? &burst : nullptr) :
                                        encodePhoto(base, pixels, &error);
            }, &outOfMemory);
            lock.lock();
            if (ok)
            {
                pending.photoSaved = true;
                pending.detail = enhanced ? burst.result : PhotoDetail::Off;
            }
            else
            {
                pending.photoFailed = true;
                pending.photoOutOfMemory = outOfMemory;
                pending.photoError = error == StorageError::None ? StorageError::IO : error;
            }
            rawActive = false;
            burstActive = false;
            captureSession = 0;
            lock.unlock();
        }
        else if (saveSettings)
        {
            auto settings = toSave;
            saveSettings = false;
            lock.unlock();
            const bool ok = attempt([&] { return settings_write(settings); });
            lock.lock();
            if (!ok)
                pending.settingsFailed = true;
        }
        else if (planeActive && !planeTime)
        {
            // Reuse the saver HTTP client. Its dedicated cancellation
            // token lets a local capture interrupt even a stalled read.
            planeReading = true;
            rawActive = true;
            lock.unlock();
            std::string bytes;
            const uint64_t start = monotonicMs();
            const bool good = attempt([&] { return camera.readPlane(bytes, planeActive); });
            const uint64_t received = monotonicMs();
            lock.lock();
            planeReading = false;
            if (!captureSession)
                rawActive = false;
            if (planeActive)
            {
                planeTime = received;
                if (good && received - start < TemperatureFreshMs)
                    plane.swap(bytes);
            }
        }
        else
            return; // All work accepted before stop() has been drained.
    }
}

void CameraWorker::control()
{
    CameraUtils camera(controlActive);
    attempt([&] { camera.initHTTPClient(); return true; });
    std::unique_lock<std::mutex> lock(mutex);
    while (running)
    {
        if (calibrate)
        {
            calibrate = false;
            calibrating = true;
            controlActive = true;
            lock.unlock();
            const bool ok = attempt([&] { return camera.calibrateManually(); });
            lock.lock();
            calibrating = false;
            if (controlActive && !ok)
                pending.calibrationFailed = true;
            continue;
        }

        const uint64_t now = monotonicMs();
        uint64_t due = UINT64_MAX;
        // Each field backs off independently even with no local sampling.
        auto configure = [&](Option &option, auto write) {
            if (!session || option.state == CameraControlState::Idle || option.state == CameraControlState::Submitted)
                return false;
            if (now < option.nextAttempt)
            {
                due = std::min(due, option.nextAttempt);
                return false;
            }
            const auto wanted = option.wanted;
            if (option.state == CameraControlState::Failed)
                option.state = CameraControlState::Retrying;
            controlActive = true;
            lock.unlock();
            const bool ok = attempt([&] { return write(wanted); });
            lock.lock();
            if (controlActive)
            {
                if (option.state != CameraControlState::Idle && option.wanted == wanted)
                    option.state = ok ? CameraControlState::Submitted : CameraControlState::Failed;
                option.nextAttempt = monotonicMs() + (ok ? 100 : 2000);
            }
            return true;
        };
        if (configure(palette, [&](ControlValue v) { return camera.setColorPalette(v.value); }) ||
            configure(center, [&](ControlValue v) { return camera.setCenterMeasure(v.value); }) ||
            configure(cursors, [&](ControlValue v) { return camera.set4117Cursor(v.value & 1, v.value & 2); }) ||
            configure(noise, [&](ControlValue v) {
                return v.value >= 1 && v.value <= 3 && v.level <= 100 && v.temporal <= 100 &&
                       camera.setDigitalNoiceReduce(v.value - 1, v.level, v.temporal);
            }) ||
            configure(detail, [&](ControlValue v) {
                return v.value >= 1 && v.value <= 2 && v.level <= 100 &&
                       camera.setDigitalDetailEnhancement(v.value == 2, v.level);
            }))
            continue;

        if (due == UINT64_MAX)
            controlWake.wait(lock);
        else if (due > now)
            controlWake.wait_for(lock, std::chrono::milliseconds(due - now));
    }
}
