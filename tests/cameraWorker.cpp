// Exercise the real scheduler and JPEG encoder with controllable, local I/O.
#include "cameraWorker.h"
#include "utils/mediaFile.h"
#include "videoCodec.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <new>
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

enum class Operation { None, Raw, Jpeg, Settings, Palette, Center, Cursors, Noise, Detail, Calibration };
enum class Role { Unassigned, Sample, Control, Save };
static std::atomic<Operation> blocked{Operation::None}, waiting{Operation::None};
static std::atomic<unsigned> reads{0}, allowed{UINT32_MAX}, waitingRead{0};
static std::atomic<unsigned> palettes{0}, centers{0}, cursors{0}, rawPhotos{0}, jpegs{0};
static std::atomic<unsigned> noiseWrites{0}, detailWrites{0};
static std::atomic<int> noiseMode{-1}, spatial{-1}, temporal{-1}, detailLevel{-1};
static std::atomic<bool> detailEnabled{false}, failNoise{false};
static std::atomic<unsigned> brightness{0};
static std::atomic<int> lastPalette{-1};
static std::atomic<TemperatureState> state{TemperatureState::Valid};
static uint64_t firstAttempt, retry;
static thread_local CameraUtils *owner;
static thread_local Role role;
static std::atomic<bool> refuseJpegBuffer{false};

// Fail the encoder's first vector growth on the actual worker, leaving the
// UI snapshot and worker startup intact.
void *operator new(size_t n)
{
    if (role == Role::Save && n >= 256 && refuseJpegBuffer.exchange(false))
        throw std::bad_alloc();
    if (auto memory = std::malloc(n ? n : 1))
        return memory;
    throw std::bad_alloc();
}
__attribute__((noinline)) void operator delete(void *p) noexcept { std::free(p); }
__attribute__((noinline)) void operator delete(void *p, size_t) noexcept { std::free(p); }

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

static std::atomic<bool> holdPlane{false}, readingPlane{false};
bool CameraUtils::readPlane(std::string &bytes, const std::atomic<bool> &enabled)
{
    assert(this == owner);
    checkRole(Role::Save);
    readingPlane = true;
    waitFor([&] { return !holdPlane || !enabled; });
    bytes = "plane";
    readingPlane = false;
    return true; // A late success after cancellation must still be ignored.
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

bool CameraUtils::setDigitalNoiceReduce(int mode, int frame, int interFrame)
{
    assert(this == owner);
    noiseMode = mode;
    spatial = frame;
    temporal = interFrame;
    ++noiseWrites;
    stall(Operation::Noise);
    return !failNoise;
}
bool CameraUtils::setDigitalDetailEnhancement(bool enabled, int level)
{
    assert(this == owner);
    detailEnabled = enabled;
    detailLevel = level;
    ++detailWrites;
    stall(Operation::Detail);
    return true;
}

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

bool CameraUtils::readJpegWithExtra(const CaptureTarget &target, StorageError *error, PhotoBurst *burst)
{
    assert(this == owner && error);
    if (burst)
    {
        if (target.base == "during-calibration")
            assert(!burst->active);
        else
        {
            assert(target.base == "before-calibration" && burst->active);
            stall(Operation::Raw);
            assert(!burst->active);
        }
        return true;
    }
    if (target.base == "no-memory")
        throw std::bad_alloc();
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
    if (target.base == "no-memory")
        throw std::bad_alloc();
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
    assert(!worker.requestPlane());
    worker.start();
    assert(!worker.requestPlane());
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

    for (auto flag : {&settings.enableHighAlarm, &settings.enableLowAlarm, &settings.showPeak})
    {
        *flag = 1;
        checkInterval(6, 100, 250); // No graph, module-side cursors only.
        assert(poll(false).state == TemperatureState::Idle);
        *flag = 0;
        assert(poll().state == TemperatureState::Idle);
    }
    settings.showPeak = settings.enableGraph = 1;
    checkInterval(6, 100, 250);
    checkInterval(0, 40, 100);
    settings.showPeak = settings.enableGraph = 0;
    assert(poll().state == TemperatureState::Idle);
    puts("PASS high alarm, low alarm and peak independently request 100 ms, fast graph keeps 40 ms");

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
            assert(worker.capture("during-calibration", {}, true));
            waitFor([&] { return !worker.capturePending(); });
            poll();
            assert(events.photoSaved && events.detail == PhotoDetail::Unavailable);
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

    blocked = Operation::Raw;
    assert(worker.capture("before-calibration", {}, true));
    waitFor([] { return waiting == Operation::Raw; });
    worker.requestCalibration();
    blocked = Operation::None;
    waitFor([&] { return !worker.capturePending(); });
    poll();
    assert(events.photoSaved && events.detail == PhotoDetail::Unavailable);
    puts("PASS calibration skips new bursts and cancels optional frames of an active burst");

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

    std::string plane = "old exposure";
    uint64_t received = 0;
    assert(worker.requestPlane() && !worker.requestPlane());
    waitFor([&] { return worker.takePlane(plane, received); });
    assert(plane == "plane" && received);
    holdPlane = true;
    assert(worker.requestPlane());
    waitFor([] { return readingPlane.load(); });
    assert(!worker.takePlane(plane, received));
    worker.cancelPlane();
    assert(worker.takePlane(plane, received) && plane.empty() && !received);
    waitFor([&] { return worker.requestPlane(); });
    waitFor([] { return readingPlane.load(); });
    ++id;
    poll();
    assert(worker.takePlane(plane, received) && plane.empty() && !received);
    waitFor([&] { return worker.requestPlane(); });
    waitFor([] { return readingPlane.load(); });
    puts("PASS USB RAW reads are single-flight, cancelled on host or camera replacement");

    for (auto op : {Operation::Raw, Operation::Jpeg, Operation::Settings})
    {
        blocked = op;
        if (op == Operation::Settings)
            worker.requestSettingsSave(settings);
        else
        {
            assert(worker.capture("screen", std::vector<uint8_t>(op == Operation::Raw ? 0 : PreviewBytes)));
            assert(worker.capturePending() && !worker.capture("duplicate", {}) && !worker.requestPlane());
            assert(worker.takePlane(plane, received) && plane.empty() && !received);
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
    for (unsigned bytes : {0u, unsigned(PreviewBytes)})
    {
        assert(worker.capture("no-memory", std::vector<uint8_t>(bytes)));
        waitFor([&] { return !worker.capturePending(); });
        poll();
        assert(events.photoFailed && events.photoOutOfMemory && !events.photoSaved);
    }
    refuseJpegBuffer = true;
    assert(worker.capture("screen", std::vector<uint8_t>(PreviewBytes)));
    waitFor([&] { return !worker.capturePending(); });
    poll();
    assert(events.photoFailed && events.photoOutOfMemory && !refuseJpegBuffer && jpegs == 1);
    puts("PASS RAW and JPEG allocation failures are reported without stopping the worker");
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
    submitted();
    assert(!noiseWrites && !detailWrites);

    settings.noiseMode = settings.detailMode = 1;
    submitted();
    assert(noiseWrites == 1 && noiseMode == IR_DNR_MODE_CLOSE && !detailEnabled && detailWrites == 1);
    settings.noiseSpatial = 37;
    settings.noiseTemporal = 12;
    settings.detailStrength = 89;
    poll();
    assert(events.control == CameraControlState::Submitted);
    failNoise = true;
    settings.noiseMode = settings.detailMode = 2;
    waitFor([&] { poll(); return events.control == CameraControlState::Failed && detailWrites == 2; });
    assert(detailEnabled && detailLevel == 89 && noiseWrites == 2);
    assert(noiseMode == IR_DNR_MODE_GENERAL && spatial == 37 && temporal == 0);
    settings.noiseTemporal = 18;
    blocked = Operation::Noise;
    failNoise = false;
    waitFor([&] { poll(); return waiting == Operation::Noise && events.control == CameraControlState::Retrying; });
    stillFresh();
    blocked = Operation::None;
    submitted();
    assert(noiseWrites == 3 && detailWrites == 2 && temporal == 0);
    settings.noiseMode = 3;
    settings.detailMode = 0;
    submitted();
    assert(noiseMode == IR_DNR_MODE_ADVANCED && spatial == 37 && temporal == 18);
    assert(noiseWrites == 4 && detailWrites == 2);
    ++id;
    submitted();
    assert(noiseWrites == 5 && detailWrites == 2);
    blocked = Operation::Noise;
    settings.noiseTemporal = 100;
    poll();
    waitFor([] { return waiting == Operation::Noise; });
    assert(temporal == 100 && noiseWrites == 6);
    // The old failure cannot re-enable retries after "leave unchanged".
    failNoise = true;
    settings.noiseMode = 0;
    submitted();
    blocked = Operation::None;
    waitFor([] { return waiting == Operation::None; });
    settings.detailMode = 2;
    submitted();
    assert(noiseWrites == 6 && detailWrites == 3 && detailLevel == 89);
    assert(worker.stop());
    puts("PASS optional DNR and DDE mode mapping, independent retry, inactive levels, reapply and opt-out");
    return 0;
}
