// Linux regression tests with real FFmpeg and a local, synthetic MJPEG stream.
// Mock only the board-facing services. Never configure usb0 or contact a camera.
#include "cameraWorker.h"
#include "runtimeStats.h"
#include "videoPlayer.h"
#include "recordingFile.h"
#include "utils/mediaFile.h"
#include "utils/tiny_jpeg.h"
#include <algorithm>
#include <cassert>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <netinet/in.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

static const std::string valid = R"({"ThermometryRulesTemperatureInfoList":{
"ThermometryRulesTemperatureInfo":[{"maxTemperature":45.4,"minTemperature":-5.5,
"averageTemperature":20,"MaxTemperaturePoint":{"positionX":1,"positionY":0.25},
"MinTemperaturePoint":{"positionX":0,"positionY":1},"isFreezedata":false}]}})";

static std::atomic<int> paletteWrites{0};
static std::atomic<bool> stalled{false};
CameraUtils cameraUtils;
static std::atomic<unsigned> missedLinks{0};
bool CameraUtils::checkCameraConnection()
{
    if (!missedLinks)
        return true;
    --missedLinks;
    return false;
}
bool CameraUtils::setCameraIP() { return true; }
void CameraUtils::initHTTPClient() {}
bool CameraUtils::readPlane(std::string &, const std::atomic<bool> &) { return false; }
bool CameraUtils::setCenterMeasure(bool) { return true; }
bool CameraUtils::set4117Cursor(bool, bool) { return true; }
bool CameraUtils::setColorPalette(int) { ++paletteWrites; return true; }
bool CameraUtils::setDigitalNoiceReduce(int, int, int) { return true; }
bool CameraUtils::setDigitalDetailEnhancement(bool, int) { return true; }
bool CameraUtils::calibrateManually() { return false; }
bool CameraUtils::readJpegWithExtra(const CaptureTarget &, StorageError *, PhotoBurst *) { return false; }
bool settings_write(const settingsStorage_t &s) { return s.brightness != 42; }
TemperatureSample CameraUtils::getTemperature()
{
    if (stalled)
        usleep(650000);
    auto sample = parseTemperature(valid);
    sample.receivedMs = monotonicMs();
    return sample;
}

template <typename F>
static void waitFor(F condition)
{
    const uint64_t until = monotonicMs() + 5000;
    while (!condition())
    {
        assert(monotonicMs() < until);
        usleep(5000);
    }
}

static void temperatureTests()
{
    auto sample = parseTemperature(valid);
    assert(sample.state == TemperatureState::Valid && sample.value.minTemperature == -5.5f);
    sample.session = 4;
    sample.receivedMs = 100;
    assert(sample.status(599, 4) == TemperatureState::Valid);
    assert(sample.status(600, 4) == TemperatureState::Stale);
    assert(sample.status(101, 5) == TemperatureState::Stale);
    for (const auto &bad : {"", "{", "null", "{}",
         "{\"ThermometryRulesTemperatureInfoList\":{\"ThermometryRulesTemperatureInfo\":[]}}"})
        assert(parseTemperature(bad).state == TemperatureState::Stale);
    auto changed = [](std::string from, std::string to) {
        auto json = valid;
        json.replace(json.find(from), from.size(), to);
        return parseTemperature(json).state;
    };
    assert(changed("false", "true") == TemperatureState::Frozen);
    assert(changed("false", "1") == TemperatureState::Stale);
    assert(changed("0.25", "1.01") == TemperatureState::Stale);
    assert(changed("45.4", "1e400") == TemperatureState::Stale);
    assert(changed("45.4", "\"9\"") == TemperatureState::Stale);
    assert(changed("minTemperature", "missing") == TemperatureState::Stale);
    assert(changed("45.4", "-10") == TemperatureState::Stale);

    CameraWorker worker;
    worker.start();
    CameraEvents events;
    settingsStorage_t settings{};
    settings.enableMaxValueDisplay = 1;
    auto poll = [&](unsigned id) { return worker.update(id, true, settings, events); };
    waitFor([&] { return poll(1).state == TemperatureState::Valid; });
    stalled = true;
    waitFor([&] { return poll(1).state == TemperatureState::Stale; });
    assert(poll(2).state == TemperatureState::Stale);
    stalled = false;
    waitFor([&] { return poll(2).state == TemperatureState::Valid; });
    waitFor([&] { return paletteWrites == 2; });
    worker.requestCalibration();
    waitFor([&] { poll(2); return events.calibrationFailed; });
    assert(worker.capture("snapshot", std::vector<uint8_t>(PreviewBytes, 80)));
    assert(worker.stop()); // A pending snapshot must be encoded and saved on shutdown.
    assert(access("snapshot.jpeg", R_OK) == 0);
    CameraWorker other;
    other.start();
    other.update(3, true, settings, events);
    settings.brightness = 42;
    other.requestSettingsSave(settings);
    assert(other.capture("second", std::vector<uint8_t>(PreviewBytes, 10)));
    assert(!other.stop()); // Successful photo cannot mask a failed settings write.
    assert(unlink("second.jpeg") == 0);
    puts("PASS temperature validation, freshness, session change, settings, snapshot drain");
}

static std::string contents(const char *path)
{
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

static void codecTests()
{
    std::atomic<bool> stop{false};
    VideoCodec codec(stop);
    RecordingFile output;
    std::vector<uint8_t> pixels(PreviewBytes + 64, 17);
    const auto jpeg = contents("snapshot.jpeg");
    assert(!writeCapturePair("snapshot", "raw", jpeg));
    assert(access("snapshot.raw", F_OK) != 0 && contents("snapshot.jpeg") == jpeg);
    assert(writeCapturePair("pair", "raw", jpeg));
    assert(!writeCapturePair("pair", "other", "other"));
    assert(contents("pair.raw") == "raw" && contents("pair.jpeg") == jpeg);
    assert(unlink("pair.raw") == 0 && unlink("pair.jpeg") == 0);
    assert(jpeg.size() > 4);
    std::string stream;
    for (int i = 0; i < 30; ++i)
        stream += jpeg;
    assert(writeNewFile("input.mjpeg", stream.data(), stream.size()));
    assert(!codec.open("missing.mjpeg"));
    assert(codec.open("input.mjpeg"));
    assert(codec.readFrame());
    assert(codec.packetBytes() == jpeg.size());
    assert(!codec.convert(pixels.data(), PreviewBytes - 1));
    assert(codec.convert(pixels.data(), PreviewBytes));
    assert(pixels[PreviewBytes] == 17 && pixels[3] == 255);
    assert(!output.open("nonexistent/clip", codec.referenceFrame(true)));
    assert(!output.open("snapshot", codec.referenceFrame(true))); // Existing cover must survive.
    assert(contents("snapshot.jpeg") == jpeg && access("snapshot.mjpeg", F_OK) != 0);
    assert(output.open("clip", codec.referenceFrame(true)));
    assert(codec.readFrame());
    assert(output.write(codec.referenceFrame(false)));
    assert(output.finish());
    assert(!output.open("clip", codec.referenceFrame(true)));
    assert(contents("clip.jpeg") == jpeg && contents("clip.mjpeg") == jpeg + jpeg);
    codec.closeInput();
    codec.closeInput();
    assert(codec.packetBytes() == 0);
    assert(codec.open("clip.mjpeg"));
    assert(codec.readFrame() && codec.readFrame() && !codec.readFrame());
    codec.closeInput();

    for (int i = 0; i < 50; ++i)
    {
        assert(codec.open("input.mjpeg") && codec.readFrame());
        auto packet = codec.referenceFrame(true);
        codec.closeInput(); // Even the first packet can outlive its connection.
        assert(output.open("repeat", std::move(packet)) && output.finish());
        assert(codec.open("repeat.mjpeg"));
        assert(codec.readFrame() && !codec.readFrame());
        codec.closeInput();
        assert(unlink("repeat.jpeg") == 0 && unlink("repeat.mjpeg") == 0);
    }
    puts("PASS 50 open/record/close/replay cycles, no duplicate frame, no overwrite");

    // A host changing the active files should not produce a false "saved".
    assert(codec.open("input.mjpeg") && codec.readFrame());
    assert(output.open("shortened", codec.referenceFrame(true)));
    assert(truncate("shortened.mjpeg", 0) == 0 && !output.finish());
    assert(unlink("shortened.mjpeg") == 0 && unlink("shortened.jpeg") == 0);
    assert(output.open("missing-cover", codec.referenceFrame(true)));
    assert(unlink("missing-cover.jpeg") == 0 && !output.finish());
    assert(contents("missing-cover.mjpeg") == jpeg);
    assert(unlink("missing-cover.mjpeg") == 0);
    codec.closeInput();
    puts("PASS external truncation and missing cover reported, remaining recording intact");

    // Force a filesystem error without filling the disk. Restore this process's soft limit.
    assert(codec.open("input.mjpeg") && codec.readFrame());
    struct rlimit oldLimit;
    assert(getrlimit(RLIMIT_FSIZE, &oldLimit) == 0);
    auto limit = oldLimit;
    limit.rlim_cur = jpeg.size() + jpeg.size() / 2; // Fail partway through the second frame.
    auto oldHandler = signal(SIGXFSZ, SIG_IGN);
    assert(prlimit(0, RLIMIT_FSIZE, &limit, nullptr) == 0);
    assert(output.open("limited", codec.referenceFrame(true)));
    assert(codec.readFrame() && !output.write(codec.referenceFrame(false)));
    assert(!output.finish());
    assert(prlimit(0, RLIMIT_FSIZE, &oldLimit, nullptr) == 0);
    signal(SIGXFSZ, oldHandler);
    codec.closeInput();
    assert(contents("limited.mjpeg") == jpeg);
    assert(codec.open("limited.mjpeg") && codec.readFrame() && !codec.readFrame());
    codec.closeInput();
    puts("PASS mid-frame write failure, tail removal and replay of previous frame");
}

// Leave the peer connected without sending more bytes. This exercises the
// interrupt callback in FFmpeg itself, including a stall after valid frames.
enum class Stall { Cancel, Open, Read };
static void blockedStreamTest(Stall at)
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(address);
    assert(bind(listener, reinterpret_cast<sockaddr *>(&address), size) == 0);
    assert(listen(listener, 1) == 0);
    assert(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &size) == 0);
    const auto url = "tcp://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
    std::atomic<bool> stop{false};
    VideoCodec codec(stop);
    const uint64_t start = monotonicMs();
    std::thread opener([&] { assert(codec.open(url.c_str()) == (at == Stall::Read)); });
    pollfd waiting{listener, POLLIN, 0};
    assert(poll(&waiting, 1, 2000) == 1);
    int peer = accept(listener, nullptr, nullptr);
    assert(peer >= 0);
    if (at == Stall::Read)
    {
        // Probing a raw MJPEG stream without a filename can consume a full MiB.
        const auto bytes = contents("input.mjpeg");
        const int batches = 1 + (1100 * 1024) / bytes.size();
        for (int i = 0; i < batches; ++i)
        {
            size_t offset = 0;
            while (offset < bytes.size())
            {
                ssize_t n = send(peer, bytes.data() + offset, bytes.size() - offset, MSG_NOSIGNAL);
                assert(n > 0);
                offset += n;
            }
        }
        opener.join();
        int frames = 0;
        uint64_t readStart;
        do
        {
            readStart = monotonicMs();
            if (!codec.readFrame())
                break;
            ++frames;
        } while (frames <= batches * 30);
        const auto elapsed = monotonicMs() - readStart;
        fprintf(stderr, "Read %d frames before stall, last read took %llu ms\n",
                frames, static_cast<unsigned long long>(elapsed));
        assert(frames > 0 && frames <= batches * 30 && elapsed >= 1900 && elapsed < 4000);
        puts("PASS deadline for stalled live frame read");
    }
    else
    {
        usleep(100000);
        if (at == Stall::Cancel)
            stop = true;
        opener.join();
        const auto elapsed = monotonicMs() - start;
        assert(at == Stall::Cancel ? elapsed < 2000 : (elapsed >= 3900 && elapsed < 6000));
        puts(at == Stall::Cancel ? "PASS cancellation during blocked open" : "PASS deadline during blocked open");
    }
    close(peer);
    close(listener);
}

static void hiddenPreviewTest()
{
    const auto jpeg = contents("snapshot.jpeg");
    const auto stream = contents("input.mjpeg") + contents("input.mjpeg");
    assert(writeNewFile("background.mjpeg", stream.data(), stream.size()));
    VideoPlayer player;
    player.setStatsEnabled(true);
    player.setPreviewVisible(false);
    player.start("background.mjpeg");
    player.watchStorage(".");
    VideoStatus status{};
    waitFor([&] {
        status = player.poll();
        assert(!status.newFrame && !status.fresh(monotonicMs()));
        return status.session && player.stats().skipped >= 3;
    });
    const uint32_t session = status.session;
    auto counts = player.stats();
    assert(counts.enabled && counts.decoded == counts.skipped && !counts.converted && !counts.delivered);
    assert(counts.reused == counts.decoded - 1);
    assert(player.startRecording("covered"));
    waitFor([&] { return player.poll().recording == RecordState::Recording; });
    const uint64_t resume = monotonicMs();
    waitFor([&] {
        player.setPreviewVisible(true); // Repeated UI updates cannot clear a pending frame.
        status = player.poll();
        return status.newFrame;
    });
    assert(status.session == session && status.continuousSinceMs >= resume);
    assert(status.fresh(monotonicMs()));
    const auto *displayed = status.newFrame;
    const std::vector<uint8_t> snapshot(displayed, displayed + PreviewBytes);
    waitFor([&] { return player.stats().replaced >= 2; }); // Leave a pending frame.
    player.setPreviewVisible(false);
    status = player.poll();
    assert(!status.newFrame && !status.frameMs && !status.continuousSinceMs);
    const auto before = player.stats();
    waitFor([&] { return player.stats().skipped > before.skipped; });
    counts = player.stats(); // Even a conversion already in flight is now finished.
    waitFor([&] {
        status = player.poll();
        assert(!status.newFrame && !status.fresh(monotonicMs()));
        return player.stats().skipped >= counts.skipped + 5;
    });
    assert(status.session == session && status.recording == RecordState::Recording);
    assert(player.stats().converted == counts.converted);
    assert(std::equal(snapshot.begin(), snapshot.end(), displayed));
    player.stopRecording();
    waitFor([&] { return player.poll().recording == RecordState::Saved; });
    const auto recording = contents("covered.mjpeg");
    assert(recording.size() >= 5 * jpeg.size() && recording.size() % jpeg.size() == 0);
    assert(contents("covered.jpeg") == jpeg);

    // Local EOF must tear down and reconnect even if no preview is requested.
    waitFor([&] { return !player.poll().session; });
    waitFor([&] {
        status = player.poll();
        return status.session > session && status.storage.checkedMs;
    });
    assert(!status.newFrame && !status.fresh(monotonicMs()));
    counts = player.stats();
    assert(counts.reconnects && counts.decoded == counts.skipped + counts.converted);
    assert(counts.delivered && counts.maxDeliveryUs && counts.deliveryUs >= counts.maxDeliveryUs);
    assert(counts.maxDecodeUs && counts.decodeUs >= counts.maxDecodeUs);
    assert(counts.maxConvertUs && counts.convertUs >= counts.maxConvertUs);
    player.setStatsEnabled(false);
    const auto frozen = player.stats();
    player.setPreviewVisible(true);
    waitFor([&] { return player.poll().newFrame; });
    assert(!player.stats().enabled && player.stats().decoded == frozen.decoded);
    player.setStatsEnabled(true);
    for (int i = 0; i < 50; ++i)
    {
        player.setPreviewVisible(false);
        assert(!player.poll().newFrame);
        player.setPreviewVisible(true);
        usleep(300);
    }
    waitFor([&] { return player.poll().newFrame && player.stats().delivered; });
    assert(player.stats().enabled && !player.stats().reconnects);
    player.setPreviewVisible(false);
    assert(player.stop() && !player.poll().session);
    for (const char *path : {"background.mjpeg", "covered.jpeg", "covered.mjpeg"})
        assert(unlink(path) == 0);
    puts("PASS hidden preview, live recording, discarded pending frames, reconnect and timing windows");
}

static void playerTests()
{
    startupBegin(monotonicMs());
    missedLinks = 2; // The video worker starts before the simulated NCM link.
    VideoPlayer player;
    player.start("input.mjpeg");
    VideoStatus status{};
    waitFor([&] { status = player.poll(); return status.session && status.newFrame; });
    const auto startup = startupStats();
    assert(!missedLinks && startup.usbReadyMs >= 180 && startup.usbReadyMs < 1200);
    assert(startup.streamReadyMs >= startup.usbReadyMs && startup.decodedMs >= startup.streamReadyMs);
    const unsigned id = status.session;
    assert(status.fresh(status.frameMs + PreviewTimeoutMs - 1));
    assert(!status.fresh(status.frameMs + PreviewTimeoutMs));
    assert(player.startRecording("missing/record"));
    waitFor([&] { return player.poll().recording == RecordState::Error; });
    assert(player.startRecording("manual"));
    waitFor([&] { return player.poll().recording == RecordState::Recording; });
    player.stopRecording();
    waitFor([&] { return player.poll().recording == RecordState::Saved; });
    assert(player.startRecording("lost"));
    waitFor([&] { return player.poll().recording == RecordState::Recording; });
    waitFor([&] { status = player.poll(); return !status.session && status.recording == RecordState::Interrupted; });
    assert(!player.startRecording("offline"));
    waitFor([&] { status = player.poll(); return status.session > id && status.newFrame; });
    assert(startupStats().decodedMs == startup.decodedMs);
    assert(player.startRecording("shutdown"));
    waitFor([&] { return player.poll().recording == RecordState::Recording; });
    assert(player.stop());
    assert(!player.poll().session && player.poll().recording == RecordState::Saved);
    assert(contents("shutdown.mjpeg").size() >= contents("snapshot.jpeg").size());
    VideoPlayer retry;
    retry.start("input.mjpeg");
    waitFor([&] { return retry.poll().session != 0; });
    assert(retry.startRecording("missing/bad"));
    waitFor([&] { return retry.poll().recording == RecordState::Error; });
    assert(retry.stop()); // Previously reported failure is not a new shutdown error.
    puts("PASS start error, manual stop, disconnect, automatic reconnect, shutdown");
}

int main()
{
    av_log_set_level(AV_LOG_ERROR);
    char dir[] = "/tmp/lithermal-test-XXXXXX";
    assert(mkdtemp(dir) && chdir(dir) == 0);
    temperatureTests();
    codecTests();
    blockedStreamTest(Stall::Cancel);
    blockedStreamTest(Stall::Open);
    blockedStreamTest(Stall::Read);
    playerTests();
    hiddenPreviewTest();
    for (auto file : {"snapshot.jpeg", "input.mjpeg", "clip.mjpeg", "clip.jpeg",
                      "limited.mjpeg", "limited.jpeg", "manual.jpeg", "manual.mjpeg",
                      "lost.jpeg", "lost.mjpeg", "shutdown.jpeg", "shutdown.mjpeg"})
        assert(unlink(file) == 0);
    assert(chdir("/") == 0 && rmdir(dir) == 0);
    return 0;
}
