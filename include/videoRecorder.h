#pragma once
#include "videoCodec.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

enum class RecordState { Idle, Starting, Recording, Stopping, Saved, Interrupted, BufferFull, Error };

// The input thread retains complete MJPEG packets. Only the worker opens,
// writes or closes files. Both queued and in-flight packets count toward the limits.
class VideoRecorder
{
public:
    static constexpr size_t MaxFrames = 16;
    static constexpr size_t MaxBytes = 1024 * 1024;

    void start();
    bool requestStart(const char *base);
    void submit(const VideoCodec &codec);
    void requestStop(bool disconnected = false);
    // Read both values under the same lock. A draining writer is still busy
    // even when the reason for stopping is already known.
    RecordState poll(RecordState *stoppingError = nullptr);
    bool shutdown();

private:
    std::thread writer;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<EncodedFrame> queue;
    std::string path;
    size_t outstanding = 0, bytes = 0;
    bool first = true, quitting = false, unreportedError = false;
    RecordState state = RecordState::Idle;
    RecordState finishAs = RecordState::Saved;

    bool accepting() const;
    void drain(RecordState result);
    void run();
};
