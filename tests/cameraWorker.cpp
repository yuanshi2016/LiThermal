// Exercise the real scheduler and JPEG encoder with controllable, local I/O.
#include "cameraWorker.h"
#include "utils/mediaFile.h"
#include "videoCodec.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <unistd.h>

template <typename F>
static void waitFor(F ready)
{
    const auto deadline = monotonicMs() + 6000;
    while (!ready())
    {
        assert(monotonicMs() < deadline);
        usleep(2000);
    }
}

enum class Operation { None, Raw, Jpeg, Settings };
static std::atomic<Operation> blocked{Operation::None}, waiting{Operation::None};
static std::atomic<unsigned> reads{0}, allowed{UINT32_MAX}, waitingRead{0};
static std::atomic<unsigned> palettes{0}, centers{0}, cursors{0}, rawPhotos{0}, jpegs{0};
static std::atomic<unsigned> brightness{0};
static uint64_t firstAttempt, retry;
static thread_local CameraUtils *owner;
static thread_local bool measuring;

static void stall(Operation op)
{
    assert(owner && !measuring);
    if (op != blocked)
        return;
    waiting = op;
    waitFor([&] { return blocked != op; });
    waiting = Operation::None;
}

CameraUtils cameraUtils;
void CameraUtils::initHTTPClient()
{
    assert(this != &cameraUtils && !owner);
    owner = this;
}
bool CameraUtils::setColorPalette(int)
{
    assert(this == owner);
    measuring = true;
    if (!palettes)
        firstAttempt = monotonicMs();
    else if (palettes == 1)
        retry = monotonicMs();
    return ++palettes != 1; // Fail once. Other fields must still be applied.
}
bool CameraUtils::setCenterMeasure(bool) { assert(this == owner); ++centers; return true; }
bool CameraUtils::set4117Cursor(bool, bool) { assert(this == owner); ++cursors; return true; }
bool CameraUtils::calibrateManually() { assert(this == owner); return false; }

TemperatureSample CameraUtils::getTemperature()
{
    assert(this == owner && measuring);
    const unsigned n = ++reads;
    if (n > allowed)
    {
        waitingRead = n;
        waitFor([&] { return n <= allowed; });
        waitingRead = 0;
    }
    TemperatureSample sample;
    sample.state = TemperatureState::Valid;
    sample.receivedMs = monotonicMs();
    sample.value.maxTemperature = n;
    return sample;
}

bool CameraUtils::readJpegWithExtra(const std::string &)
{
    assert(this == owner);
    ++rawPhotos;
    stall(Operation::Raw);
    return true;
}
bool writeNewFile(const std::string &path, const void *data, size_t size)
{
    auto bytes = static_cast<const uint8_t *>(data);
    assert(path == "screen.jpeg" && size > 4 && bytes[0] == 0xff && bytes[1] == 0xd8);
    ++jpegs;
    stall(Operation::Jpeg);
    return true;
}
bool settings_write(const settingsStorage_t &settings)
{
    stall(Operation::Settings);
    brightness = settings.brightness;
    return settings.brightness != 42;
}

int main()
{
    CameraWorker worker;
    CameraEvents events;
    settingsStorage_t settings{};
    settings.enableCenterValueDisplay = settings.enableMaxValueDisplay = settings.use4117Cursors = 1;
    uint32_t id = 1;
    auto poll = [&](bool live = true) { return worker.update(id, live, settings, events); };
    auto fresh = [&](unsigned previous = 0) {
        TemperatureSample sample;
        waitFor([&] {
            sample = poll();
            return sample.state == TemperatureState::Valid && sample.sequence != previous;
        });
        assert(sample.session == id);
        return sample;
    };
    worker.start();
    auto idle = poll();
    assert(idle.state == TemperatureState::Idle && idle.status(monotonicMs(), id) == idle.state);
    waitFor([] { return palettes && centers && cursors; });
    settings.enableCenterValueDisplay = 0;
    waitFor([&] { poll(); return centers == 2; });
    assert(!reads && palettes == 1 && cursors == 1);
    settings.enableGraph = 1;
    auto checkInterval = [&](unsigned mode, unsigned minimum, unsigned maximum) {
        settings.graphRefreshInterval = mode;
        auto first = fresh();
        auto second = fresh(first.sequence);
        auto elapsed = second.receivedMs - first.receivedMs;
        assert(elapsed >= minimum && elapsed < maximum);
    };
    checkInterval(6, 250, 500);
    checkInterval(1, 100, 250);
    checkInterval(0, 40, 200);
    settings.enableGraph = 0;
    assert(poll().state == TemperatureState::Idle);
    // A failed configuration retries even when no local reads are needed.
    waitFor([&] { poll(); return palettes >= 2; });
    assert(palettes == 2 && retry - firstAttempt >= 2000);
    const auto paused = reads.load();
    usleep(150000);
    assert(reads == paused);
    puts("PASS remote-only idle, chart rates, independent configuration retries");

    settings.use4117Cursors = 0;
    fresh();
    for (bool reconnect : {false, true})
    {
        // Hold both sides of the transition so an erroneously published
        // stale result cannot be hidden by the first successful replacement.
        allowed = 0;
        waitFor([] { return waitingRead != 0; });
        const unsigned old = waitingRead;
        if (reconnect)
        {
            id = 0;
            assert(poll().state == TemperatureState::Stale);
            id = 2;
        }
        else
            assert(poll(false).state == TemperatureState::Idle);
        assert(poll().state == TemperatureState::Stale);
        allowed = old;
        waitFor([&] { return waitingRead > old; });
        assert(poll().state == TemperatureState::Stale);
        allowed = UINT32_MAX;
        assert(fresh().value.maxTemperature > old);
        assert(palettes == (reconnect ? 3u : 2u));
    }
    puts("PASS delayed responses discarded across same-session pause and reconnect");

    for (auto op : {Operation::Raw, Operation::Jpeg, Operation::Settings})
    {
        blocked = op;
        if (op == Operation::Settings)
            worker.requestSettingsSave(settings);
        else
        {
            assert(worker.capture("screen", std::vector<uint8_t>(op == Operation::Raw ? 0 : PreviewBytes)));
            assert(worker.capturePending() && !worker.capture("duplicate", {}));
        }
        waitFor([&] { return waiting == op; });
        auto first = fresh();
        const auto end = monotonicMs() + TemperatureFreshMs + 100;
        do
        {
            usleep(10000);
            assert(poll().state == TemperatureState::Valid);
        } while (monotonicMs() < end);
        assert(poll().sequence >= first.sequence + 4);
        if (op == Operation::Settings)
        {
            assert(worker.capture("obsolete", {}));
            ++id;
            assert(poll().state == TemperatureState::Stale);
        }
        blocked = Operation::None;
        waitFor([&] { return !worker.capturePending(); });
        poll();
        assert(events.photoSaved == (op != Operation::Settings));
        assert(events.photoFailed == (op == Operation::Settings));
    }
    assert(rawPhotos == 1 && jpegs == 1);
    puts("PASS live temperature during blocked RAW, JPEG and settings I/O, no queued RAW across sessions");

    blocked = Operation::Settings;
    worker.requestSettingsSave(settings);
    waitFor([] { return waiting == Operation::Settings; });
    settings.brightness = 42;
    worker.requestSettingsSave(settings);
    assert(worker.capture("screen", std::vector<uint8_t>(PreviewBytes)));
    std::atomic<bool> stopped{false};
    std::thread closer([&] { assert(!worker.stop()); stopped = true; });
    waitFor([&] { return poll(false).state == TemperatureState::Stale; });
    settings.brightness = 99;
    worker.requestSettingsSave(settings);
    assert(!stopped);
    blocked = Operation::None;
    closer.join();
    assert(stopped && jpegs == 2 && brightness == 42);
    assert(!worker.capturePending() && !worker.capture("late", {}));
    puts("PASS shutdown rejects new work, drains queued photo and reports pending settings failure");
    return 0;
}
