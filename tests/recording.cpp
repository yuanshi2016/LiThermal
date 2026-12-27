// Real decoder, queue and muxer with a controllable pause at the cover write.
#include "cameraUtils.h"
#include "videoPlayer.h"
#include "recordingFile.h"
#include "utils/mediaFile.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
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
// Pause the actual first cover flush, without replacing the production writer.
extern "C" int fsync(int fd)
{
    struct stat info;
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && !entered.exchange(true))
    {
        waitFor([] { return !blocked; });
        if (fail)
        {
            errno = EIO;
            return -1;
        }
    }
    return static_cast<int>(syscall(SYS_fsync, fd));
}

static std::atomic<unsigned> freeBytes{64 * 1024 * 1024};
static std::atomic<bool> readOnly{false}, pauseProbe{false}, probing{false};
extern "C" int fstatvfs(int fd, struct statvfs *out) noexcept(noexcept(::fstatvfs(fd, out)))
{
    if (pauseProbe.exchange(false))
    {
        probing = true;
        waitFor([] { return !probing; });
    }
    *out = {};
    out->f_frsize = 1;
    out->f_bavail = freeBytes;
    out->f_flag = readOnly ? ST_RDONLY : 0;
    return 0;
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

static void capacityAndEstimate()
{
    fail = false;
    const unsigned frameSize = makeInput(false);
    std::atomic<bool> stop{false};
    VideoCodec codec(stop);
    assert(codec.open("in.mjpeg") && codec.readFrame() && codec.packetBytes() == frameSize);
    VideoRecorder recorder;
    recorder.start();
    StorageInfo storage;
    freeBytes = StorageReserveBytes + 25 * frameSize * 120;
    recorder.watchStorage(".");
    waitFor([&] { recorder.poll(nullptr, &storage); return storage.checkedMs != 0; });
    assert(!storage.estimateValid && storage.availableBytes == freeBytes);
    const auto now = monotonicMs();
    for (unsigned i = 0; i <= 25; ++i)
        recorder.submit(codec, now - 1000 + 40 * i);
    recorder.poll(nullptr, &storage);
    assert(storage.estimateValid && storage.remainingSeconds == 120);
    recorder.requestStop(true); // Never carry an old connection's rate into the next one.
    recorder.poll(nullptr, &storage);
    assert(!storage.estimateValid);

    // A blocking idle query must not stand between a press and the first frame.
    pauseProbe = true;
    recorder.watchStorage(".");
    waitFor([] { return probing.load(); });
    assert(recorder.requestStart("probe"));
    recorder.submit(codec);
    waitFor([&] { return recorder.poll() == RecordState::Recording; });
    recorder.requestStop();
    waitFor([&] { return recorder.poll() == RecordState::Saved; });
    probing = false;
    assert(unlink("probe.mjpeg") == 0 && unlink("probe.jpeg") == 0);
    recorder.watchStorage(nullptr);
    puts("PASS actual compressed rate, reserve, discontinuity and stalled idle storage query");

    readOnly = true;
    assert(recorder.requestStart("locked"));
    recorder.submit(codec);
    waitFor([&] { return recorder.poll() == RecordState::StorageReadOnly; });
    readOnly = false;
    freeBytes = StorageReserveBytes + 2 * frameSize - 1;
    assert(recorder.requestStart("full"));
    recorder.submit(codec);
    waitFor([&] { return recorder.poll() == RecordState::StorageFull; });
    for (auto *name : {"locked.mjpeg", "locked.jpeg", "full.mjpeg", "full.jpeg"})
        assert(access(name, F_OK) < 0);

    // The first packet and its cover fit, but the next packet would eat into
    // the reserve. Stop and keep the already complete recording playable.
    freeBytes = StorageReserveBytes + 3 * frameSize - 1;
    assert(recorder.requestStart("short"));
    recorder.submit(codec);
    waitFor([&] { return recorder.poll() == RecordState::Recording; });
    freeBytes = StorageReserveBytes + frameSize - 1;
    recorder.submit(codec);
    waitFor([&] { return recorder.poll() == RecordState::StorageFull; });
    VideoCodec replay(stop);
    assert(replay.open("short.mjpeg") && replay.readFrame() && !replay.readFrame());
    replay.closeInput();
    assert(unlink("short.mjpeg") == 0 && unlink("short.jpeg") == 0);
    assert(recorder.shutdown());
    freeBytes = 64 * 1024 * 1024;
    puts("PASS read-only, low space before start and early stop at a complete frame");
}

static void changedStorage()
{
    makeInput(false);
    std::atomic<bool> stop{false};
    VideoCodec codec(stop);
    assert(codec.open("in.mjpeg") && codec.readFrame());
    assert(mkdir("card", 0700) == 0);
    CaptureTarget target("card/clip");
    assert(target.pin(openStorageDirectory("card")));
    VideoRecorder recorder;
    recorder.start();
    assert(recorder.requestStart(target));
    assert(rename("card", "old") == 0 && mkdir("card", 0700) == 0);
    recorder.submit(codec);
    waitFor([&] { return recorder.poll() == RecordState::StorageChanged; });
    assert(rmdir("card") == 0 && rmdir("old") == 0);
    assert(recorder.shutdown());

    RecordingFile file;
    for (const char *changed : {"edit.jpeg", "edit.mjpeg"})
    {
        assert(file.open("edit", codec.referenceFrame(true)));
        const int host = open(changed, O_WRONLY);
        assert(host >= 0 && pwrite(host, "HOST", 4, 0) == 4 && close(host) == 0);
        assert(!file.finish() && file.error() == StorageError::Changed);
        char data[4];
        std::ifstream input(changed, std::ios::binary);
        assert(input.read(data, 4) && std::string(data, 4) == "HOST");
        assert(unlink("edit.jpeg") == 0 && unlink("edit.mjpeg") == 0);
    }
    puts("PASS queued card swap and equal-length in-place video or cover edits");
}

int main()
{
    av_log_set_level(AV_LOG_ERROR);
    char dir[] = "/tmp/lithermal-recorder-XXXXXX";
    assert(mkdtemp(dir) && chdir(dir) == 0);
    disconnectBeforeFirstFrame();
    slowStorage();
    byteLimitAndShutdown();
    capacityAndEstimate();
    changedStorage();
    assert(unlink("in.mjpeg") == 0 && unlink("seed.jpeg") == 0);
    assert(chdir("/") == 0 && rmdir(dir) == 0);
    return 0;
}
