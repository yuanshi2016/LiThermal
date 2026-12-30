#pragma once
#include "previewQuality.h"
#include <atomic>
#include <stdint.h>
#include <memory>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

constexpr int PreviewWidth = 320;
constexpr int PreviewHeight = 240;
constexpr int PreviewBytes = PreviewWidth * PreviewHeight * 4;

// A queued frame outlives its input connection. Only the first packet of
// each recording carries a separate copy of the stream parameters.
struct EncodedFrame
{
    struct FreePacket { void operator()(AVPacket *p) const { av_packet_free(&p); } };
    struct FreeParams { void operator()(AVCodecParameters *p) const { avcodec_parameters_free(&p); } };
    std::unique_ptr<AVPacket, FreePacket> packet;
    std::unique_ptr<AVCodecParameters, FreeParams> params;
    AVRational timeBase{};
};

// The decoder and its input are confined to one thread.
class VideoCodec
{
public:
    explicit VideoCodec(const std::atomic<bool> &stop) : stopping(stop) {}
    ~VideoCodec() { closeInput(); }
    VideoCodec(const VideoCodec &) = delete;
    VideoCodec &operator=(const VideoCodec &) = delete;

    bool open(const char *url);
    void closeInput();
    // Optional decoder timing in microseconds, excluding demux/network waits.
    bool readFrame(uint64_t *decodeUs = nullptr);
    bool convert(uint8_t *pixels, size_t capacity, unsigned quality = 0,
                 uint64_t frameMs = 0, unsigned epoch = 0, bool allowFusion = true);
    PreviewFusion fusion() const { return preview.fusion(); }
    EncodedFrame referenceFrame(bool first) const;
    unsigned packetBytes() const
    {
        return packet && packet->size > 0 ? static_cast<unsigned>(packet->size) : 0;
    }

private:
    const std::atomic<bool> &stopping;
    AVFormatContext *input = nullptr;
    AVCodecContext *decoder = nullptr;
    AVFrame *frame = nullptr;
    AVPacket *packet = nullptr;
    PreviewFilter preview;
    int streamIndex = -1;
    int64_t deadline = 0;
    static int interrupt(void *opaque);
    bool initInput(const char *url);
};
