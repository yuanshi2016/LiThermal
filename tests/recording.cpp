// Real decoder, queue and muxer with a controllable pause at the cover write.
#include "cameraUtils.h"
#include "videoPlayer.h"
#include "utils/mediaFile.h"
#include <cassert>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#define TJE_IMPLEMENTATION
#include "utils/tiny_jpeg.h"

CameraUtils cameraUtils;
bool CameraUtils::checkCameraConnection() { return true; }
bool CameraUtils::setCameraIP() { return true; }

template <typename F>
static void waitFor(F predicate)
{
    const auto deadline = monotonicMs() + 5000;
    while (!predicate())
    {
        assert(monotonicMs() < deadline);
        usleep(2000);
    }
}

static std::atomic<bool> entered{false}, blocked{true}, fail{false};
bool writeNewFile(const std::string &path, const void *data, size_t size, MediaIdentity &identity)
{
    assert(data && size);
    entered = true;
    waitFor([] { return !blocked; });
    if (fail)
        return false;
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
    assert(fd >= 0);
    assert(write(fd, data, size) == static_cast<ssize_t>(size));
    assert(identity.remember(fd));
    assert(close(fd) == 0);
    return true;
}

static size_t makeInput(bool noise)
{
    std::vector<uint8_t> pixels(PreviewBytes, 42);
    if (noise)
    {
        uint32_t value = 1;
        for (auto &p : pixels)
        {
            value = value * 1664525u + 1013904223u;
            p = value >> 24;
        }
    }
    assert(tje_encode_to_file("seed.jpeg", PreviewWidth, PreviewHeight, 4, pixels.data()));
    std::ifstream seed("seed.jpeg", std::ios::binary);
    const std::string jpeg(std::istreambuf_iterator<char>(seed), {});
    assert(jpeg.size() > 4);
    std::ofstream stream("in.mjpeg", std::ios::binary);
    for (int i = 0; i < (noise ? 3 : 80); ++i)
        stream.write(jpeg.data(), jpeg.size());
    assert(stream.good());
    return jpeg.size();
}

static void checkOutput(size_t frameSize, bool byCount)
{
    struct stat file{};
    assert(stat("clip.mjpeg", &file) == 0 && file.st_size > 0);
    assert(file.st_size % frameSize == 0);
    assert(static_cast<size_t>(file.st_size) <= VideoRecorder::MaxBytes);
    const size_t frames = file.st_size / frameSize;
    if (byCount)
        assert(frames == VideoRecorder::MaxFrames);
    else
        assert(frames < VideoRecorder::MaxFrames);
    std::atomic<bool> stop{false};
    VideoCodec replay(stop);
    assert(replay.open("clip.mjpeg"));
    for (size_t i = 0; i < frames; ++i)
        assert(replay.readFrame());
    assert(!replay.readFrame());
    replay.closeInput();
    assert(stat("clip.jpeg", &file) == 0 && static_cast<size_t>(file.st_size) == frameSize);
    assert(unlink("clip.mjpeg") == 0 && unlink("clip.jpeg") == 0);
}

static void disconnectBeforeFirstFrame()
{
    VideoRecorder unseen;
    unseen.start();
    assert(unseen.requestStart("lost"));
    unseen.requestStop(true);
    assert(!unseen.shutdown());
    assert(unseen.poll() == RecordState::Error);
    assert(access("lost.mjpeg", F_OK) != 0 && access("lost.jpeg", F_OK) != 0);

    VideoRecorder reported;
    reported.start();
    assert(reported.requestStart("lost"));
    reported.requestStop(true);
    waitFor([&] { return reported.poll() == RecordState::Error; });
    assert(reported.shutdown());
    puts("PASS disconnect before first packet, unseen and reported shutdown outcomes");
}

static void slowStorage()
{
    const size_t frameSize = makeInput(false);
    VideoPlayer player;
    player.start("in.mjpeg");
    waitFor([&] { return player.poll().newFrame; });
    assert(player.startRecording("clip"));
    waitFor([] { return entered.load(); });
    assert(player.poll().recording == RecordState::Starting);
    VideoStatus status{};
    waitFor([&] { status = player.poll(); return status.recording == RecordState::Stopping; });
    assert(status.recordingDisplay() == RecordState::BufferFull);
    // Still receiving fresh frames even when the sink is completely stalled.
    waitFor([&] { status = player.poll(); return status.newFrame; });
    assert(status.recording == RecordState::Stopping && status.recordingDisplay() == RecordState::BufferFull);
    assert(!player.startRecording("other"));
    blocked = false;
    waitFor([&] { status = player.poll(); return status.recording == RecordState::BufferFull; });
    assert(status.stoppingError == RecordState::Idle && status.recordingDisplay() == RecordState::BufferFull);
    assert(player.stop());
    checkOutput(frameSize, true);
    puts("PASS blocked write, live preview, frame cap, drain and replay");
}

static void byteLimitAndShutdown()
{
    const size_t frameSize = makeInput(true);
    assert(frameSize * VideoRecorder::MaxFrames > VideoRecorder::MaxBytes);
    std::atomic<bool> stop{false};
    VideoCodec codec(stop);
    assert(codec.open("in.mjpeg") && codec.readFrame());
    VideoRecorder recorder;
    recorder.start();
    // Stop before any packet, then exercise the limit on a new recording.
    assert(recorder.requestStart("cancel"));
    recorder.requestStop();
    waitFor([&] { return recorder.poll() == RecordState::Idle; });
    assert(access("cancel.mjpeg", F_OK) != 0);
    blocked = true;
    entered = false;
    assert(recorder.requestStart("clip"));
    // Retain references to one large decoded packet to hit the byte bound.
    for (size_t i = 0; i < VideoRecorder::MaxFrames; ++i)
        recorder.submit(codec);
    waitFor([] { return entered.load(); });
    RecordState warning = RecordState::Idle;
    assert(recorder.poll(&warning) == RecordState::Stopping && warning == RecordState::BufferFull);
    codec.closeInput();
    blocked = false;
    waitFor([&] { return recorder.poll() == RecordState::BufferFull; });
    checkOutput(frameSize, false);
    puts("PASS early cancel, byte cap, independent packet lifetime and replay");

    assert(codec.open("in.mjpeg") && codec.readFrame());
    // MTP can replace the video between the first write and a failed cover.
    // Discarding our capture must leave the replacement in place.
    entered = false;
    blocked = true;
    fail = true;
    assert(recorder.requestStart("replaced"));
    recorder.submit(codec);
    waitFor([] { return entered.load(); });
    assert(unlink("replaced.mjpeg") == 0);
    std::ofstream("replaced.mjpeg") << "host-file";
    blocked = false;
    waitFor([&] { return recorder.poll() == RecordState::Error; });
    std::string contents;
    assert(std::ifstream("replaced.mjpeg") >> contents && contents == "host-file");
    assert(unlink("replaced.mjpeg") == 0);
    puts("PASS rollback preserves an externally replaced recording");

    // A warning during the drain is not acknowledgement of a later write error.
    entered = false;
    blocked = true;
    assert(recorder.requestStart("failed"));
    recorder.submit(codec);
    waitFor([] { return entered.load(); });
    recorder.requestStop(true);
    assert(recorder.poll(&warning) == RecordState::Stopping && warning == RecordState::Interrupted);
    blocked = false;
    assert(!recorder.shutdown()); // Shutdown must report an unseen, in-flight failure.
    assert(recorder.poll() == RecordState::Error);
    assert(access("failed.mjpeg", F_OK) != 0);
    assert(!recorder.requestStart("late"));
    puts("PASS rollback, pending error on shutdown, rejection of late start");
}

int main()
{
    av_log_set_level(AV_LOG_ERROR);
    char dir[] = "/tmp/lithermal-recorder-XXXXXX";
    assert(mkdtemp(dir) && chdir(dir) == 0);
    disconnectBeforeFirstFrame();
    slowStorage();
    byteLimitAndShutdown();
    assert(unlink("in.mjpeg") == 0 && unlink("seed.jpeg") == 0);
    assert(chdir("/") == 0 && rmdir(dir) == 0);
    return 0;
}
