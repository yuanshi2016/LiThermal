#pragma once
#include "videoRecorder.h"

// Six missed frames at the normal 25 Hz cadence. This is separate from the
// longer transport timeout, which tears down the entire RTSP connection.
constexpr uint64_t PreviewTimeoutMs = 250;

struct VideoStatus
{
    uint32_t session; // Zero until the first successfully decoded frame.
    RecordState recording;
    const uint8_t *newFrame; // Valid until a subsequent poll delivers another frame.
    uint64_t frameMs;
    uint64_t continuousSinceMs;
    RecordState stoppingError = RecordState::Idle;

    RecordState recordingDisplay() const
    {
        return recording == RecordState::Stopping && stoppingError != RecordState::Idle
                   ? stoppingError : recording;
    }

    bool fresh(uint64_t now) const
    {
        return session && now - frameMs < PreviewTimeoutMs;
    }
};

class VideoPlayer
{
public:
    void start(const std::string &url);
    bool stop();
    VideoStatus poll();
    bool startRecording(const char *base);
    void stopRecording();

private:
    std::thread worker;
    std::atomic<bool> stopping{false};
    std::mutex mutex;
    VideoRecorder recorder;
    uint32_t session = 0;
    uint32_t generation = 0;
    uint64_t frameMs = 0, continuousSinceMs = 0;
    // The decoder writes into its own slot without holding the UI lock.
    // If a frame is still pending, it is replaced, never the displayed slot.
    alignas(32) uint8_t buffers[3][PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE] = {};
    int front = 0, ready = 1, writing = 2;
    bool pending = false;

    void run(const std::string &url);
};

extern VideoPlayer videoPlayer;
