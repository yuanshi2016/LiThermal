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

enum class Operation { None, Raw, Jpeg, Settings, Palette, Center, Cursors, Calibration };
enum class Role { Unassigned, Sample, Control, Save };
static std::atomic<Operation> blocked{Operation::None}, waiting{Operation::None};
static std::atomic<unsigned> reads{0}, allowed{UINT32_MAX}, waitingRead{0};
static std::atomic<unsigned> palettes{0}, centers{0}, cursors{0}, rawPhotos{0}, jpegs{0};
static std::atomic<unsigned> brightness{0};
static std::atomic<int> lastPalette{-1};
static std::atomic<TemperatureState> state{TemperatureState::Valid};
static uint64_t firstAttempt, retry;
static thread_local CameraUtils *owner;
static thread_local Role role;

static void checkRole(Role expected)
{
    assert(owner && (role == Role::Unassigned || role == expected));
    role = expected;
}

static void stall(Operation op)
{
    checkRole(op == Operation::Raw || op == Operation::Jpeg || op == Operation::Settings ?
              Role::Save : Role::Control);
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
bool CameraUtils::setColorPalette(int value)
{
    assert(this == owner);
    if (!palettes)
        firstAttempt = monotonicMs();
    else if (palettes == 1)
        retry = monotonicMs();
    ++palettes;
    stall(Operation::Palette);
    lastPalette = value;
    return palettes != 1; // Fail once. Other fields must still be submitted.
}
bool CameraUtils::setCenterMeasure(bool) { assert(this == owner); ++centers; stall(Operation::Center); return true; }
bool CameraUtils::set4117Cursor(bool, bool) { assert(this == owner); ++cursors; stall(Operation::Cursors); return true; }
bool CameraUtils::calibrateManually() { assert(this == owner); stall(Operation::Calibration); return false; }

TemperatureSample CameraUtils::getTemperature()
{
    assert(this == owner);
    checkRole(Role::Sample);
    const unsigned n = ++reads;
    if (n > allowed)
    {
        waitingRead = n;
        waitFor([&] { return n <= allowed; });
        waitingRead = 0;
    }
    TemperatureSample sample;
    sample.state = state;
    if (sample.state == TemperatureState::Stale)
        return {};
    sample.receivedMs = monotonicMs();
    if (sample.state == TemperatureState::Valid)
        sample.value.maxTemperature = n;
    return sample;
}

bool CameraUtils::readJpegWithExtra(const CaptureTarget &target, StorageError *error)
{
    assert(this == owner && error);
    ++rawPhotos;
    stall(Operation::Raw);
    if (target.base == "full")
    {
        *error = StorageError::Full;
        return false;
    }
    return true;
}
bool writePhoto(const CaptureTarget &target, const void *data, size_t size, StorageError *error)
{
    auto bytes = static_cast<const uint8_t *>(data);
    assert(target.base == "screen" && error && size > 4 && bytes[0] == 0xff && bytes[1] == 0xd8);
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
    auto poll = [&](bool live = true, bool recording = false) {
        return worker.update(id, live, settings, events, recording);
    };
    auto submitted = [&] {
        waitFor([&] { poll(); return events.control == CameraControlState::Submitted; });
    };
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
    assert(events.control == CameraControlState::Pending);
    assert(idle.state == TemperatureState::Idle && idle.status(monotonicMs(), id) == idle.state);
    waitFor([] { return palettes && centers && cursors; });
    settings.enableCenterValueDisplay = 0;
    waitFor([&] { poll(); return centers == 2; });
    assert(!reads && palettes == 1 && cursors == 1);
    assert(events.control == CameraControlState::Failed);
    assert(!events.sampling.requests);
    blocked = Operation::Palette;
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
    waitFor([&] { poll(); return waiting == Operation::Palette; });
    assert(palettes == 2 && retry - firstAttempt >= 2000);
    assert(events.control == CameraControlState::Retrying);
    blocked = Operation::None;
    submitted();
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
        poll();
        const auto completed = events.sampling.requests;
        if (reconnect)
        {
            id = 0;
            assert(poll().state == TemperatureState::Stale);
            assert(events.control == CameraControlState::Idle);
            id = 2;
        }
        else
            assert(poll(false).state == TemperatureState::Idle);
        assert(poll().state == TemperatureState::Stale);
        allowed = old;
        waitFor([&] { return waitingRead > old; });
        assert(poll().state == TemperatureState::Stale);
        assert(events.sampling.requests == completed);
        allowed = UINT32_MAX;
        assert(fresh().value.maxTemperature > old);
        submitted();
        assert(palettes == (reconnect ? 3u : 2u));
    }
    puts("PASS delayed responses discarded across same-session pause and reconnect");

    const auto stillFresh = [&] {
        auto first = fresh();
        const auto end = monotonicMs() + TemperatureFreshMs + 100;
        do
        {
            usleep(10000);
            assert(poll().state == TemperatureState::Valid);
        } while (monotonicMs() < end);
        assert(poll().sequence >= first.sequence + 4);
    };
    for (auto op : {Operation::Palette, Operation::Center, Operation::Calibration})
    {
        blocked = op;
        if (op == Operation::Calibration)
            worker.requestCalibration();
        else
        {
            if (op == Operation::Center)
                settings.enableCenterValueDisplay = 1;
            else
                settings.colorPalette = 1;
            poll();
            assert(events.control == CameraControlState::Pending);
        }
        waitFor([&] { return waiting == op; });
        stillFresh();
        if (op == Operation::Calibration)
        {
            // An unanswered shutter request is not itself evidence of a
            // freeze. Only the temperature endpoint can report or clear it.
            auto before = events.sampling;
            state = TemperatureState::Frozen;
            waitFor([&] { return poll().state == TemperatureState::Frozen; });
            assert(events.sampling.frozen > before.frozen && events.sampling.failures == before.failures);
            state = TemperatureState::Valid;
            fresh();
            assert(waiting == Operation::Calibration);
        }
        if (op == Operation::Palette)
        {
            // Coalesce changes, never confirm an obsolete in-flight value.
            settings.colorPalette = 2;
            poll();
            settings.colorPalette = 3;
            poll();
        }
        if (op == Operation::Center)
        {
            ++id;
            assert(poll().state == TemperatureState::Stale);
            assert(events.control == CameraControlState::Pending);
            fresh();
        }
        const auto before = centers.load();
        blocked = Operation::None;
        if (op == Operation::Calibration)
            waitFor([&] { poll(); return events.calibrationFailed; });
        submitted();
        assert(lastPalette == 3);
        if (op == Operation::Center)
            assert(centers > before);
    }
    puts("PASS slow controls and calibration do not starve samples, obsolete completions are discarded");

    // A pause in either consumer cannot publish an old sample on resume.
    // The other consumer still receives the read that was in progress.
    waitFor([&] { poll(true, true); return events.recordingSample.sequence != 0; });
    for (bool pauseDisplay : {true, false})
    {
        allowed = 0;
        waitFor([] { return waitingRead != 0; });
        const unsigned old = waitingRead;
        poll(!pauseDisplay, pauseDisplay);
        poll(true, true);
        allowed = old;
        waitFor([&] { return waitingRead > old; });
        const auto shown = poll(true, true);
        const auto logged = events.recordingSample;
        assert((pauseDisplay ? shown : logged).sequence == 0);
        assert((pauseDisplay ? logged : shown).value.maxTemperature == old);
        allowed = UINT32_MAX;
        waitFor([&] { return poll(true, true).value.maxTemperature > old &&
                             events.recordingSample.value.maxTemperature > old; });
    }
    auto logged = [&](TemperatureState want, uint32_t previous) {
        waitFor([&] {
            assert(poll(false, true).state == TemperatureState::Idle);
            const auto &s = events.recordingSample;
            return s.session == id && s.sequence && s.sequence != previous && s.receivedMs && s.state == want;
        });
        return events.recordingSample;
    };
    auto one = logged(TemperatureState::Valid, events.recordingSample.sequence);
    auto two = logged(TemperatureState::Valid, one.sequence);
    assert(two.receivedMs - one.receivedMs >= 100 && two.receivedMs - one.receivedMs < 400);
    state = TemperatureState::Frozen;
    auto frozen = logged(TemperatureState::Frozen, two.sequence);
    state = TemperatureState::Stale;
    auto failed = logged(TemperatureState::Stale, frozen.sequence);
    assert(events.sampling.failures && !events.sampling.timeouts);
    state = TemperatureState::Valid;
    auto recovered = logged(TemperatureState::Valid, failed.sequence);
    assert(!frozen.value.maxTemperature && !failed.value.maxTemperature && recovered.value.maxTemperature);
    assert(poll(false).state == TemperatureState::Idle && !events.recordingSample.sequence);
    puts("PASS independent display and recording demand, 100 ms hidden sampling, freeze, failure and recovery");

    allowed = 0;
    poll(true, true);
    waitFor([] { return waitingRead != 0; });
    const unsigned slow = waitingRead;
    const auto before = events.sampling;
    usleep((TemperatureFreshMs + 40) * 1000);
    allowed = slow;
    waitFor([&] { return waitingRead > slow; });
    const auto late = poll(true, true);
    const auto after = events.sampling;
    assert(late.state == TemperatureState::Stale && late.sequence && late.receivedMs);
    assert(events.recordingSample.state == late.state && events.recordingSample.sequence == late.sequence);
    assert(after.requests == before.requests + 1 && after.failures == before.failures + 1);
    assert(after.frozen == before.frozen && after.timeouts == 1 && after.maxMs >= TemperatureFreshMs);
    assert(after.elapsedMs == before.elapsedMs + after.maxMs);
    allowed = UINT32_MAX;
    fresh();
    puts("PASS sampling totals exclude cancelled reads and separate frozen, failed and timed-out requests");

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
        stillFresh();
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
        assert(events.photoError == (op == Operation::Settings ? StorageError::IO : StorageError::None));
    }
    assert(rawPhotos == 1 && jpegs == 1);
    assert(worker.capture("full", {}));
    waitFor([&] { return !worker.capturePending(); });
    poll();
    assert(events.photoFailed && events.photoError == StorageError::Full);
    poll();
    assert(!events.photoFailed && events.photoError == StorageError::None);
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
    worker.start();
    assert(poll(false).state == TemperatureState::Idle && !events.sampling.requests);
    assert(worker.stop());
    return 0;
}
