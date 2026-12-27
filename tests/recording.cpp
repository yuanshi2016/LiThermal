// Real decoder, queue and muxer with a controllable pause at the cover write.
#include "cameraUtils.h"
#include "videoPlayer.h"
#include "recordingFile.h"
#include "utils/mediaFile.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <new>
#include <sys/stat.h>
#include <sys/inotify.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>
#define TJE_IMPLEMENTATION
#include "utils/tiny_jpeg.h"

CameraUtils cameraUtils;
bool CameraUtils::checkCameraConnection() { return true; }
bool CameraUtils::setCameraIP() { return true; }

// Only this executable replaces C++ allocation. FFmpeg's packet allocator
// stays live while a full writer queue is tested under heap pressure.
static thread_local bool testThread, refuseAllocation;
static std::atomic<bool> refuseWorkerAllocation{false};

void *operator new(size_t bytes)
{
    if (refuseAllocation || (!testThread && refuseWorkerAllocation.exchange(false)))
        throw std::bad_alloc();
    if (auto memory = std::malloc(bytes ? bytes : 1))
        return memory;
    throw std::bad_alloc();
}

// Keep the paired allocator visible to GCC's mismatched allocation check.
__attribute__((noinline)) void operator delete(void *memory) noexcept { std::free(memory); }
__attribute__((noinline)) void operator delete(void *memory, size_t) noexcept { std::free(memory); }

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
static std::atomic<bool> failTimelineSync{false}, shortTimelineWrite{false};

static bool isLog(int fd)
{
    struct stat path, actual;
    return stat("limit.t.csv", &path) == 0 && fstat(fd, &actual) == 0 &&
           path.st_ino == actual.st_ino && path.st_dev == actual.st_dev;
}

static thread_local bool noWatch;
extern "C" int inotify_init1(int flags) noexcept(noexcept(::inotify_init1(flags)))
{
    if (noWatch)
    {
        errno = ENOSYS;
        return -1;
    }
    return static_cast<int>(syscall(SYS_inotify_init1, flags));
}

// Simulate an external write between our append and its post-write fstat.
// A check of the appended bytes alone misses edits to previous frames.
static thread_local const char *editPath;
static thread_local off_t editOffset;
static void editEarlierBytes(int fd, size_t appended)
{
    struct stat path, actual;
    if (stat(editPath, &path) || fstat(fd, &actual) ||
        path.st_dev != actual.st_dev || path.st_ino != actual.st_ino ||
        actual.st_size - off_t(appended) <= editOffset + 4)
        return;
    const int host = open(editPath, O_WRONLY);
    assert(host >= 0 && pwrite(host, "EDIT", 4, editOffset) == 4 && close(host) == 0);
    editPath = nullptr;
}

extern "C" ssize_t write(int fd, const void *data, size_t bytes)
{
    if (shortTimelineWrite && isLog(fd))
    {
        if (!lseek(fd, 0, SEEK_CUR))
            bytes = std::min<size_t>(bytes, 9);
        else
        {
            shortTimelineWrite = false;
            errno = ENOSPC;
            return -1;
        }
    }
    const auto n = syscall(SYS_write, fd, data, bytes);
    if (editPath && n > 0)
        editEarlierBytes(fd, n);
    return n;
}

// Pause the actual first cover flush, without replacing the production writer.
extern "C" int fsync(int fd)
{
    if (failTimelineSync && isLog(fd))
    {
        errno = EIO;
        return -1;
    }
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
    assert(access("probe.t.csv", F_OK) != 0);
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

static TemperatureSample reading(uint32_t session, uint32_t sequence, uint64_t at,
                                 TemperatureState state = TemperatureState::Valid)
{
    TemperatureSample result;
    result.session = session;
    result.sequence = sequence;
    result.state = state;
    result.receivedMs = at;
    result.value = {26.5f, -12.25f, 17.875f, {0.75f, 1.f}, {0, 0.5f}};
    return result;
}

static std::string contents(const char *name)
{
    std::ifstream input(name, std::ios::binary);
    assert(input);
    return {std::istreambuf_iterator<char>(input), {}};
}

static void admissionAndRestart()
{
    const auto size = makeInput(false);
    std::atomic<bool> stop{false};
    VideoCodec codec(stop);
    assert(codec.open("in.mjpeg") && codec.readFrame());
    VideoRecorder recorder;
    recorder.start();
    entered = false;
    blocked = true;
    fail = false;
    assert(recorder.requestStart("ring", 11));
    recorder.setTemperature(reading(11, 77, 990));
    recorder.submit(codec, 1000);
    waitFor([] { return entered.load(); });
    refuseAllocation = true;
    for (size_t i = 1; i < VideoRecorder::MaxFrames; ++i)
        recorder.submit(codec, 1000 + i);
    refuseAllocation = false;
    recorder.requestStop();
    blocked = false;
    waitFor([&] { return recorder.poll() == RecordState::Saved; });
    assert(contents("ring.mjpeg").size() == size * VideoRecorder::MaxFrames);
    const auto csv = contents("ring.t.csv");
    assert(std::count(csv.begin(), csv.end(), '\n') == int(VideoRecorder::MaxFrames) + 1);
    assert(csv.find(",77,10,valid,") != std::string::npos);
    assert(unlink("ring.jpeg") == 0 && unlink("ring.mjpeg") == 0 && unlink("ring.t.csv") == 0);

    // Same camera and less than 500 ms since the previous clip. Neither an
    // old sample nor the empty update before a new GET may supply a reading.
    assert(recorder.requestStart("again", 11));
    recorder.setTemperature({});
    recorder.submit(codec, 1100);
    recorder.requestStop();
    waitFor([&] { return recorder.poll() == RecordState::Saved; });
    assert(contents("again.t.csv").find(",,,missing,,,,,,,\r\n") != std::string::npos);
    assert(unlink("again.jpeg") == 0 && unlink("again.mjpeg") == 0 && unlink("again.t.csv") == 0);
    puts("PASS all 16 slots without C++ allocation and fresh samples required on rapid restart");

    // Use a long name so neither the request nor the disk worker can rely
    // on the implementation's inline string buffer. Both failures are recoverable.
    const CaptureTarget target(std::string(88, 'a'));
    const auto video = target.leaf(".mjpeg"), cover = target.leaf(".jpeg");
    refuseAllocation = true;
    const bool accepted = recorder.requestStart(target);
    refuseAllocation = false;
    assert(!accepted && recorder.requestStart(target));
    refuseWorkerAllocation = true;
    recorder.submit(codec);
    waitFor([&] { return recorder.poll() == RecordState::Error; });
    assert(!refuseWorkerAllocation && access(video.c_str(), F_OK) != 0 && access(cover.c_str(), F_OK) != 0);
    assert(recorder.requestStart(target));
    recorder.submit(codec);
    recorder.requestStop();
    waitFor([&] { return recorder.poll() == RecordState::Saved; });
    assert(contents(video.c_str()).size() == size);
    assert(unlink(video.c_str()) == 0 && unlink(cover.c_str()) == 0);

    // Force a later allocation failure when the optional log copies the path
    // after the first packet. The clip stays usable and the warning is delivered.
    entered = false;
    blocked = true;
    assert(recorder.requestStart(target, 11));
    recorder.submit(codec);
    waitFor([] { return entered.load(); });
    refuseWorkerAllocation = true;
    recorder.requestStop();
    blocked = false;
    waitFor([&] { return recorder.poll() == RecordState::Saved; });
    bool warning = false;
    recorder.poll(nullptr, nullptr, &warning);
    assert(!refuseWorkerAllocation && warning && recorder.shutdown());
    assert(contents(video.c_str()).size() == size && access(target.leaf(RecordingTimelineSuffix).c_str(), F_OK) < 0);
    assert(unlink(video.c_str()) == 0 && unlink(cover.c_str()) == 0);

    RecordingFile file;
    assert(file.open(target, codec.referenceFrame(true)));
    refuseAllocation = true;
    const bool saved = file.finish();
    refuseAllocation = false;
    assert(saved && unlink(video.c_str()) == 0 && unlink(cover.c_str()) == 0);
    puts("PASS allocation failure before file creation, worker recovery and allocation-free finalization");
}

static void timelineRecording()
{
    const auto size = makeInput(false);
    std::atomic<bool> stop{false};
    VideoCodec codec(stop);
    assert(codec.open("in.mjpeg") && codec.readFrame());
    auto packet = codec.referenceFrame(false);
    VideoRecorder recorder;
    recorder.start();
    entered = false;
    blocked = true;
    fail = false;
    assert(recorder.requestStart("log", 11));
    recorder.setTemperature(reading(12, 41, 998));
    recorder.setTemperature(reading(11, 42, 1100)); // A future sample cannot be used yet.
    recorder.submit(codec, 1000);
    waitFor([] { return entered.load(); });
    recorder.setTemperature(reading(11, 43, 1010));
    recorder.submit(codec, 1030);
    recorder.setTemperature(reading(11, 44, 1040, TemperatureState::Frozen));
    recorder.submit(codec, 1060);
    recorder.submit(codec, 1120); // Newest eligible sample is now 42.
    recorder.setTemperature(reading(11, 45, 1150));
    recorder.submit(codec, 1650); // Exactly at the freshness limit.
    recorder.setTemperature(reading(11, 46, 1660, TemperatureState::Idle));
    recorder.submit(codec, 1670);
    recorder.setTemperature(reading(11, 47, 1700));
    recorder.requestStop();
    blocked = false;
    waitFor([&] { return recorder.poll() == RecordState::Saved; });
    bool failed = true;
    recorder.poll(nullptr, nullptr, &failed);
    assert(!failed && recorder.shutdown());
    const auto video = contents("log.mjpeg");
    const auto csv = contents("log.t.csv");
    assert(video.size() == 6 * size && contents("log.jpeg") == contents("seed.jpeg"));
    assert(std::count(csv.begin(), csv.end(), '\n') == 7);
    assert(csv.find("\r\n0,0,") != std::string::npos && csv.find("\r\n5,670,") != std::string::npos);
    assert(csv.find(",,,missing,,,,,,,\r\n") != std::string::npos);
    assert(csv.find(",43,20,valid,26.500000,-12.250000,17.875000,0.750000,1.000000,0.000000,0.500000\r\n") != std::string::npos);
    assert(csv.find(",44,20,frozen,,,,,,,\r\n") != std::string::npos);
    assert(csv.find(",42,20,valid,") != std::string::npos && csv.find(",45,500,stale,,,,,,,\r\n") != std::string::npos);

    timeline::Reader reader;
    timeline::Playback row;
    assert(reader.open(open("log.t.csv", O_RDONLY), video.size()));
    const unsigned intervals[] = {30, 30, 60, 530, 20, 20};
    for (unsigned i = 0; i < 6; ++i)
    {
        assert(reader.next(packet.packet->data, size, row));
        assert(row.delayMs == intervals[i] && row.valid == (i == 1 || i == 3));
        if (row.valid)
            assert(row.value.minTemperature == -12.25f && row.value.MaxTemperaturePoint.positionX == .75f);
    }
    assert(!reader.active());
    assert(!reader.open(open("log.t.csv", O_RDONLY), video.size() + 1));
    assert(reader.open(open("log.t.csv", O_RDONLY), video.size()));
    std::vector<uint8_t> edited(packet.packet->data, packet.packet->data + size);
    edited[size / 2] ^= 1;
    assert(!reader.next(edited.data(), size, row) && !row.valid && row.delayMs == 40);
    std::string corrupt = csv;
    corrupt.replace(corrupt.find("0.750000"), 8, "1.100000");
    std::ofstream("log.t.csv") << corrupt;
    assert(reader.open(open("log.t.csv", O_RDONLY), video.size()));
    assert(!reader.next(packet.packet->data, size, row) && !row.valid && row.delayMs == 40);
    std::ofstream("log.t.csv") << csv.substr(0, csv.size() - 1);
    assert(!reader.open(open("log.t.csv", O_RDONLY), video.size()));
    assert(unlink("log.t.csv") == 0 && unlink("log.mjpeg") == 0 && unlink("log.jpeg") == 0);
    puts("PASS recorded frame timestamps, session, future sample, freeze, stale and checked CSV playback");
}

static void concurrentAppend()
{
    const unsigned bytes = makeInput(false);
    std::atomic<bool> stop{false};
    VideoCodec codec(stop);
    assert(codec.open("in.mjpeg") && codec.readFrame());
    auto packet = codec.referenceFrame(false);
    for (int unavailable = 0; unavailable <= 1; ++unavailable)
    {
        noWatch = unavailable;
        RecordingFile video;
        assert(video.open("foreign", codec.referenceFrame(true)));
        assert(video.write(packet));
        editOffset = bytes + 5;
        editPath = "foreign.mjpeg";
        assert(video.write(packet) && !editPath);
        assert(!video.finish() && video.error() == StorageError::Changed);
        assert(contents("foreign.mjpeg").substr(editOffset, 4) == "EDIT");
        assert(unlink("foreign.mjpeg") == 0 && unlink("foreign.jpeg") == 0);

        // An extra reader triggers validation but cannot damage a sound clip.
        assert(video.open("foreign", codec.referenceFrame(true)));
        assert(contents("foreign.mjpeg").size() == bytes);
        for (int n = 0; n < 20; ++n)
            assert(video.write(packet));
        assert(video.finish() && !video.takeTimelineError());
        assert(unlink("foreign.mjpeg") == 0 && unlink("foreign.jpeg") == 0);
    }
    noWatch = false;
    RecordingFile video;
    timeline::Moment moment{1010, 5, reading(5, 1, 1000)};
    assert(video.open("foreign", codec.referenceFrame(true), moment));
    editOffset = 0;
    editPath = "foreign.t.csv";
    for (int n = 1; n < 200; ++n)
    {
        moment.receivedMs += 40;
        assert(video.write(packet, moment));
    }
    assert(!editPath && video.finish() && video.takeTimelineError() && !video.takeTimelineError());
    assert(contents("foreign.t.csv").substr(0, 4) == "EDIT");
    assert(contents("foreign.mjpeg").size() == bytes * 200);
    assert(unlink("foreign.mjpeg") == 0 && unlink("foreign.jpeg") == 0 && unlink("foreign.t.csv") == 0);
    puts("PASS simultaneous edits to older MJPEG and CSV bytes, read-only access and no inotify");
}

static void timelineFailures()
{
    const unsigned bytes = makeInput(false);
    std::atomic<bool> stop{false};
    VideoCodec codec(stop);
    assert(codec.open("in.mjpeg") && codec.readFrame());
    for (int fault = 0; fault < 4; ++fault)
    {
        VideoRecorder recorder;
        recorder.start();
        assert(recorder.requestStart("limit", 5));
        freeBytes = fault == 0 ? StorageReserveBytes + 2 * bytes : 64 * 1024 * 1024;
        recorder.setTemperature(reading(5, 45, 500));
        recorder.submit(codec, 501);
        waitFor([&] { return recorder.poll() == RecordState::Recording; });
        if (fault == 1)
        {
            assert(unlink("limit.t.csv") == 0);
            std::ofstream("limit.t.csv") << "external";
        }
        if (fault == 2)
        {
            // Close of the main clip must succeed. Fail only the CSV fsync.
            failTimelineSync = true;
        }
        if (fault == 3)
            shortTimelineWrite = true;
        recorder.requestStop();
        waitFor([&] { return recorder.poll() == RecordState::Saved; });
        assert(contents("limit.mjpeg").size() == bytes && contents("limit.jpeg") == contents("seed.jpeg"));
        if (fault == 0)
            assert(!recorder.shutdown()); // Without a UI consumer, shutdown reports the warning.
        else
        {
            bool error = false;
            assert(recorder.poll(nullptr, nullptr, &error) == RecordState::Saved && error);
            recorder.poll(nullptr, nullptr, &error);
            assert(!error && recorder.shutdown());
        }
        if (fault == 1)
            assert(contents("limit.t.csv") == "external");
        if (fault == 1 || fault == 2)
            assert(unlink("limit.t.csv") == 0);
        else
            assert(access("limit.t.csv", F_OK) != 0);
        assert(unlink("limit.mjpeg") == 0 && unlink("limit.jpeg") == 0);
        fail = false;
        failTimelineSync = false;
    }
    freeBytes = 64 * 1024 * 1024;
    puts("PASS low space, host replacement, sync and short CSV writes preserve video and signal once");

    RecordingFile file;
    timeline::Moment moment{1010, 5, reading(5, 1, 1000)};
    assert(file.open("many", codec.referenceFrame(true), moment));
    const auto packet = codec.referenceFrame(false);
    constexpr int frames = 200;
    for (int i = 1; i < frames; ++i)
    {
        moment.receivedMs += 40;
        assert(file.write(packet, moment));
    }
    assert(file.finish() && !file.takeTimelineError());
    const auto rows = contents("many.t.csv");
    assert(rows.size() > 8192 && std::count(rows.begin(), rows.end(), '\n') == frames + 1);
    timeline::Reader reader;
    assert(reader.open(open("many.t.csv", O_RDONLY), bytes * frames));
    for (int i = 0; i < frames; ++i)
    {
        timeline::Playback frame;
        assert(reader.next(packet.packet->data, bytes, frame) && frame.delayMs == 40);
        assert(frame.valid == (10 + 40 * i < int(TemperatureFreshMs)));
    }
    assert(unlink("many.jpeg") == 0 && unlink("many.mjpeg") == 0 && unlink("many.t.csv") == 0);
    puts("PASS multi-batch timeline and bounded sequential playback across 200 frames");
}

int main()
{
    testThread = true;
    av_log_set_level(AV_LOG_ERROR);
    char dir[] = "/tmp/lithermal-recorder-XXXXXX";
    assert(mkdtemp(dir) && chdir(dir) == 0);
    disconnectBeforeFirstFrame();
    slowStorage();
    byteLimitAndShutdown();
    capacityAndEstimate();
    changedStorage();
    admissionAndRestart();
    timelineRecording();
    timelineFailures();
    concurrentAppend();
    assert(unlink("in.mjpeg") == 0 && unlink("seed.jpeg") == 0);
    assert(chdir("/") == 0 && rmdir(dir) == 0);
    return 0;
}
