#pragma once
#include "videoCodec.h"
#include "utils/mediaFile.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

enum class RecordState
{
    Idle, Starting, Recording, Stopping, Saved, Interrupted, BufferFull, Error,
    StorageFull, StorageReadOnly, StorageChanged
};

// The input thread retains complete MJPEG packets. Only the worker opens,
// writes or closes files. Both queued and in-flight packets count toward the limits.
class VideoRecorder
{
public:
    static constexpr size_t MaxFrames = 16;
    static constexpr size_t MaxBytes = 1024 * 1024;

    void start();
    void watchStorage(const char *directory);
    bool requestStart(const CaptureTarget &target);
    void submit(const VideoCodec &codec, uint64_t receivedMs = 0);
    void requestStop(bool disconnected = false);
    // Read both values under the same lock. A draining writer is still busy
    // even when the reason for stopping is already known.
    RecordState poll(RecordState *stoppingError = nullptr, StorageInfo *storage = nullptr);
    bool shutdown();

private:
    struct Packet
    {
        EncodedFrame frame;
        uint64_t receivedMs; // Monotonic decode time, distinct from delayed disk write time.
    };
    std::thread writer, monitor;
    std::mutex mutex;
    std::condition_variable wake, refresh;
    std::deque<Packet> queue;
    CaptureTarget target;
    std::string watchedDirectory;
    StorageInfo space;
    uint64_t rateStart = 0, lastPacketMs = 0, windowBytes = 0, bytesPerSecond = 0;
    size_t outstanding = 0, bytes = 0;
    bool first = true, quitting = false, unreportedError = false;
    RecordState state = RecordState::Idle;
    RecordState finishAs = RecordState::Saved;

    bool accepting() const;
    void drain(RecordState result);
    void monitorStorage();
    void updateRate(unsigned size, uint64_t receivedMs);
    void run();
};
