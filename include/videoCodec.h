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
    // Only the live worker opts into reuse or a board decoder. Gallery
    // playback and file checks always use the original software decoder.
    enum class Input { File, Live, Cedar };
    enum class Path { Software, Reused, Cedar, Fallback };
    explicit VideoCodec(const std::atomic<bool> &stop);
    ~VideoCodec();
    VideoCodec(const VideoCodec &) = delete;
    VideoCodec &operator=(const VideoCodec &) = delete;

    bool open(const char *url, Input mode = Input::File);
    void closeInput();
    // Optional decoder timing in microseconds, excluding demux/network waits.
    bool readFrame(uint64_t *decodeUs = nullptr);
    Path path() const { return decodedBy; }
    bool convert(uint8_t *pixels, size_t capacity, unsigned quality = 0,
                 uint64_t frameMs = 0, unsigned epoch = 0, bool allowFusion = true);
    PreviewFusion fusion() const { return preview.fusion(); }
    EncodedFrame referenceFrame(bool first) const;
    // Valid only on the decoder thread until the next readFrame().
    const uint8_t *moduleJpeg() const
    {
        return packet && decoder && decoder->codec_id == AV_CODEC_ID_MJPEG ? packet->data : nullptr;
    }
    bool modulePixels(uint8_t *pixels, size_t capacity)
    {
        return output && plain.convert(*output, pixels, capacity, 0, 0, 0, false);
    }
    unsigned packetBytes() const
    {
        return packet && packet->size > 0 ? static_cast<unsigned>(packet->size) : 0;
    }

private:
    const std::atomic<bool> &stopping;
    AVFormatContext *input = nullptr;
    AVCodecContext *decoder = nullptr;
    AVFrame *frame = nullptr;
    const AVFrame *output = nullptr;
    AVPacket *packet = nullptr;
    AVPacket *previous = nullptr;
    struct CedarDecoder;
    std::unique_ptr<CedarDecoder> cedar;
    Input mode = Input::File;
    Path decodedBy = Path::Software;
    bool triedCedar = false;
    PreviewFilter preview, plain;
    int streamIndex = -1;
    int64_t deadline = 0;
    static int interrupt(void *opaque);
    bool initInput(const char *url);
    int decodePacket();
};
