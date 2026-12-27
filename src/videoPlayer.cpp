#include "videoPlayer.h"
#include "cameraUtils.h"
#include <unistd.h>
#include <algorithm>

VideoPlayer videoPlayer;

void VideoPlayer::start(const std::string &url)
{
    if (worker.joinable() || stopping)
        return;
    avformat_network_init();
    worker = std::thread(&VideoPlayer::run, this, url);
}

bool VideoPlayer::stop()
{
    stopping = true;
    if (worker.joinable())
        worker.join();
    return record != RecordState::Error;
}

VideoStatus VideoPlayer::poll()
{
    std::lock_guard<std::mutex> lock(mutex);
    const uint8_t *pixels = nullptr;
    if (pending)
    {
        pixels = buffers[back];
        back ^= 1;
        pending = false;
    }
    return {session, record, pixels};
}

bool VideoPlayer::startRecording(const char *base)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (stopping || !session || !base || record == RecordState::Starting ||
        record == RecordState::Recording || record == RecordState::Stopping)
        return false;
    requestedPath = base;
    record = RecordState::Starting;
    return true;
}

void VideoPlayer::stopRecording()
{
    std::lock_guard<std::mutex> lock(mutex);
    if (record == RecordState::Starting || record == RecordState::Recording)
        record = RecordState::Stopping;
}

// Called only by the decoder, once per decoded packet. No disk I/O under the UI handoff mutex.
void VideoPlayer::handleRecording(VideoCodec &codec)
{
    RecordState command;
    std::string path;
    {
        std::lock_guard<std::mutex> lock(mutex);
        command = record;
        if (command == RecordState::Starting)
            path = requestedPath;
    }
    RecordState result;
    if (command == RecordState::Starting)
        result = codec.startRecording(path) ? RecordState::Recording : RecordState::Error;
    else if (command == RecordState::Stopping)
        result = !codec.recording() ? RecordState::Idle :
                 (codec.finishRecording() ? RecordState::Saved : RecordState::Error);
    else if (command == RecordState::Recording && !codec.writePacket())
    {
        codec.finishRecording();
        result = RecordState::Error;
    }
    else
        return;
    std::lock_guard<std::mutex> lock(mutex);
    // A stop queued during open must survive the first write.
    if (record == command || result == RecordState::Error)
        record = result;
}

void VideoPlayer::endSession(VideoCodec &codec)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        session = 0;
        pending = false;
    }
    const bool active = codec.recording();
    const bool saved = codec.finishRecording();
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (active)
            record = !saved ? RecordState::Error :
                     (stopping || record == RecordState::Stopping ? RecordState::Saved : RecordState::Interrupted);
        else if (record == RecordState::Starting)
            record = RecordState::Error;
        else if (record == RecordState::Stopping)
            record = RecordState::Idle;
    }
    codec.closeInput();
}

void VideoPlayer::run(const std::string &url)
{
    VideoCodec codec(stopping);
    int retryMs = 500;
    while (!stopping)
    {
        if (cameraUtils.checkCameraConnection() && cameraUtils.setCameraIP() &&
            codec.open(url.c_str()))
        {
            while (!stopping && codec.readFrame())
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (!codec.convert(buffers[back], sizeof(buffers[back])))
                        break;
                    if (!session)
                    {
                        if (++generation == 0)
                            ++generation;
                        session = generation;
                    }
                    pending = true;
                }
                retryMs = 500;
                handleRecording(codec);
                usleep(20000);
            }
        }
        endSession(codec);
        if (stopping)
            break;
        fprintf(stderr, "Video unavailable, retrying in %d ms\n", retryMs);
        for (int ms = 0; !stopping && ms < retryMs; ms += 25)
            usleep(25000);
        retryMs = std::min(2000, retryMs * 2);
    }
}
