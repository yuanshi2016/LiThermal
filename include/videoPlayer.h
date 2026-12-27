#pragma once
#include "videoCodec.h"
#include <mutex>
#include <thread>

enum class RecordState { Idle, Starting, Recording, Stopping, Saved, Interrupted, Error };

struct VideoStatus
{
    uint32_t session; // Zero until the first successfully decoded frame of this connection.
    RecordState recording;
    const uint8_t *newFrame; // Valid until the next UI poll. Null if unchanged.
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
    RecordState record = RecordState::Idle;
    std::string requestedPath;
    uint32_t session = 0;
    uint32_t generation = 0;
    alignas(32) uint8_t buffers[2][PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE] = {};
    int back = 0;
    bool pending = false;

    void run(const std::string &url);
    void handleRecording(VideoCodec &codec);
    void endSession(VideoCodec &codec);
};

extern VideoPlayer videoPlayer;
