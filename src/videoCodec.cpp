#include "videoCodec.h"
extern "C" {
#include <libavutil/time.h>
}

int VideoCodec::interrupt(void *opaque)
{
    auto &self = *static_cast<VideoCodec *>(opaque);
    return self.stopping.load() || av_gettime_relative() >= self.deadline;
}

bool VideoCodec::open(const char *url)
{
    closeInput();
    if (!initInput(url))
    {
        closeInput();
        return false;
    }
    return true;
}

bool VideoCodec::initInput(const char *url)
{
    input = avformat_alloc_context();
    if (!input)
        return false;
    input->interrupt_callback = {interrupt, this};
    deadline = av_gettime_relative() + 4000000;
    if (avformat_open_input(&input, url, nullptr, nullptr) < 0 || interrupt(this))
        return false;
    deadline = av_gettime_relative() + 3000000;
    if (avformat_find_stream_info(input, nullptr) < 0 || interrupt(this))
        return false;
    streamIndex = av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (streamIndex < 0)
        return false;
    const auto *params = input->streams[streamIndex]->codecpar;
    const auto *codec = avcodec_find_decoder(params->codec_id);
    if (!codec)
        return false;
    decoder = avcodec_alloc_context3(codec);
    if (!decoder || avcodec_parameters_to_context(decoder, params) < 0)
        return false;
    // Bound decoded allocations on the 128 MB target, including resolution changes.
    decoder->max_pixels = 1920 * 1080;
    if (avcodec_open2(decoder, codec, nullptr) < 0)
        return false;
    frame = av_frame_alloc();
    packet = av_packet_alloc();
    return frame && packet;
}

void VideoCodec::closeInput()
{
    deadline = av_gettime_relative() + 500000;
    avformat_close_input(&input);
    avcodec_free_context(&decoder);
    av_frame_free(&frame);
    av_packet_free(&packet);
    sws_freeContext(scale);
    scale = nullptr;
    streamIndex = -1;
}

bool VideoCodec::readFrame(uint64_t *decodeUs)
{
    if (decodeUs)
        *decodeUs = 0;
    if (!input)
        return false;
    deadline = av_gettime_relative() + 2000000;
    while (!interrupt(this))
    {
        av_packet_unref(packet);
        // A demuxer can still return its buffered final packet on interruption.
        if (av_read_frame(input, packet) < 0 || interrupt(this))
            return false;
        if (packet->stream_index != streamIndex || (packet->flags & AV_PKT_FLAG_CORRUPT))
            continue;
        const int64_t started = decodeUs ? av_gettime_relative() : 0;
        const int sent = avcodec_send_packet(decoder, packet);
        const int ret = sent < 0 ? sent : avcodec_receive_frame(decoder, frame);
        if (decodeUs)
            *decodeUs += av_gettime_relative() - started;
        if (sent < 0)
            continue;
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_INVALIDDATA)
            continue;
        if (ret < 0)
            return false;
        // TB4117 MJPEG delivers one image per packet. Keep the packet until the next read.
        return frame->width > 0 && frame->height > 0 && frame->format >= 0 &&
               frame->data[0] && !(frame->flags & AV_FRAME_FLAG_CORRUPT);
    }
    return false;
}

bool VideoCodec::convert(uint8_t *pixels, size_t capacity)
{
    if (!frame || !pixels || capacity < PreviewBytes || !frame->data[0])
        return false;
    // The Tina ARM FFmpeg 4.4 fast path can return 0 rows for a complete,
    // same-size YUV420/422 conversion. Accurate rounding selects a path that
    // reports the true height, so incomplete output can still be rejected.
    const int flags = SWS_POINT | SWS_ACCURATE_RND;
    scale = sws_getCachedContext(scale, frame->width, frame->height,
                                 static_cast<AVPixelFormat>(frame->format),
                                 PreviewWidth, PreviewHeight, AV_PIX_FMT_BGRA,
                                 flags, nullptr, nullptr, nullptr);
    if (!scale)
        return false;
    uint8_t *dst[4] = {pixels};
    int stride[4] = {PreviewWidth * 4};
    return sws_scale(scale, frame->data, frame->linesize, 0, frame->height,
                     dst, stride) == PreviewHeight;
}

EncodedFrame VideoCodec::referenceFrame(bool first) const
{
    EncodedFrame frameRef;
    if (!packet || packet->stream_index != streamIndex || !packet->data ||
        packet->size <= 0 || !decoder || decoder->codec_id != AV_CODEC_ID_MJPEG)
        return {};
    if (first)
    {
        const auto *stream = input->streams[streamIndex];
        frameRef.params.reset(avcodec_parameters_alloc());
        if (!frameRef.params || avcodec_parameters_copy(frameRef.params.get(), stream->codecpar) < 0)
            return {};
        frameRef.timeBase = stream->time_base;
    }
    frameRef.packet.reset(av_packet_clone(packet));
    return frameRef;
}
