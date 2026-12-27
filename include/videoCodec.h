#pragma once
#include <atomic>
#include <stdint.h>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

constexpr int PreviewWidth = 320;
constexpr int PreviewHeight = 240;
constexpr int PreviewBytes = PreviewWidth * PreviewHeight * 4;

// Only the stream thread touches the FFmpeg objects, including the muxer.
class VideoCodec
{
public:
    explicit VideoCodec(const std::atomic<bool> &stop) : stopping(stop) {}
    ~VideoCodec() { closeInput(); }
    VideoCodec(const VideoCodec &) = delete;
    VideoCodec &operator=(const VideoCodec &) = delete;

    bool open(const char *url);
    void closeInput();
    bool readFrame();
    bool convert(uint8_t *pixels, size_t capacity);
    bool startRecording(const std::string &base);
    bool writePacket();
    bool finishRecording();
    bool recording() const { return output != nullptr; }

private:
    const std::atomic<bool> &stopping;
    AVFormatContext *input = nullptr;
    AVCodecContext *decoder = nullptr;
    AVFrame *frame = nullptr;
    AVPacket *packet = nullptr;
    SwsContext *scale = nullptr;
    int streamIndex = -1;
    int64_t deadline = 0;
    static int interrupt(void *opaque);
    bool initInput(const char *url);

    AVFormatContext *output = nullptr;
    int syncFd = -1;
    bool headerWritten = false;
    bool packetFailed = false;
    int64_t completeBytes = 0;
    std::string videoPath;
};
