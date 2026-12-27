#include "cameraWorker.h"
#include "videoCodec.h"
#include "utils/mediaFile.h"
#include <unistd.h>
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
    cameraUtils.initHTTPClient();
    worker = std::thread(&CameraWorker::run, this);
}

bool CameraWorker::stop()
{
    stopping = true;
    if (worker.joinable())
        worker.join();
    return !pending.photoFailed && !pending.settingsFailed;
}

void CameraWorker::requestCalibration()
{
    std::lock_guard<std::mutex> lock(mutex);
    calibrate = true;
}

void CameraWorker::requestSettingsSave(const settingsStorage_t &settings)
{
    std::lock_guard<std::mutex> lock(mutex);
    toSave = settings;
    saveSettings = true;
}

bool CameraWorker::capturePending()
{
    std::lock_guard<std::mutex> lock(mutex);
    return capturing;
}

bool CameraWorker::capture(const std::string &base, std::vector<uint8_t> pixels)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!session || stopping || capturing || base.empty())
        return false;
    basename = base;
    snapshot = std::move(pixels);
    capturing = true;
    return true;
}

TemperatureSample CameraWorker::update(uint32_t id, bool poll, const settingsStorage_t &settings,
                                       CameraEvents &events)
{
    std::lock_guard<std::mutex> lock(mutex);
    session = id;
    measure = poll && id;
    desired = settings;
    events = pending;
    pending = {};
    if (!measure || latest.session != id)
        latest = {};
    auto sample = latest;
    sample.state = sample.status(monotonicMs(), id);
    return sample;
}

void CameraWorker::run()
{
    uint32_t previousSession = 0, sequence = 0;
    int palette = -1, center = -1, cursors = -1;
    uint64_t retryAfter = 0;
    for (;;)
    {
        uint32_t id;
        settingsStorage_t settings, saved;
        bool poll, manual, persist;
        std::string base;
        std::vector<uint8_t> pixels;
        {
            std::lock_guard<std::mutex> lock(mutex);
            id = session;
            settings = desired;
            poll = measure;
            manual = calibrate;
            calibrate = false;
            persist = saveSettings;
            saved = toSave;
            saveSettings = false;
            base.swap(basename);
            pixels.swap(snapshot);
        }
        if (persist && !settings_write(saved))
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.settingsFailed = true;
        }
        if (!base.empty())
        {
            bool ok = pixels.empty() ? cameraUtils.readJpegWithExtra(base) : encodePhoto(base, pixels);
            std::lock_guard<std::mutex> lock(mutex);
            if (ok)
                pending.photoSaved = true;
            else
                pending.photoFailed = true;
            capturing = false;
        }
        if (stopping)
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!capturing && !saveSettings)
                return;
            continue;
        }
        if (manual && (!id || !cameraUtils.calibrateManually()))
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.calibrationFailed = true;
        }
        if (previousSession != id)
        {
            palette = center = cursors = -1;
            previousSession = id;
            retryAfter = 0;
        }
        if (id && monotonicMs() >= retryAfter)
        {
            const int newPalette = settings.colorPalette;
            const int newCenter = settings.enableCenterValueDisplay != 0;
            const int newCursors = settings.use4117Cursors ?
                (settings.enableMinValueDisplay ? 1 : 0) | (settings.enableMaxValueDisplay ? 2 : 0) : 0;
            if (palette != newPalette && cameraUtils.setColorPalette(newPalette))
                palette = newPalette;
            if (!stopping && center != newCenter && cameraUtils.setCenterMeasure(newCenter))
                center = newCenter;
            if (!stopping && cursors != newCursors && cameraUtils.set4117Cursor(newCursors & 1, newCursors & 2))
                cursors = newCursors;
            if (palette != newPalette || center != newCenter || cursors != newCursors)
                retryAfter = monotonicMs() + 2000;
        }
        if (poll && !stopping)
        {
            auto sample = cameraUtils.getTemperature();
            sample.session = id;
            sample.sequence = ++sequence;
            std::lock_guard<std::mutex> lock(mutex);
            if (session == id && measure)
                latest = sample;
        }
        usleep(40000);
    }
}
