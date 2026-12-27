#include "videoCodec.h"
#include "utils/mediaFile.h"
#include <fcntl.h>
#include <unistd.h>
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
    if (!finishRecording())
        fprintf(stderr, "Recording finalization failed\n");
    deadline = av_gettime_relative() + 500000;
    avformat_close_input(&input);
    avcodec_free_context(&decoder);
    av_frame_free(&frame);
    av_packet_free(&packet);
    sws_freeContext(scale);
    scale = nullptr;
    streamIndex = -1;
}

bool VideoCodec::readFrame()
{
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
        if (avcodec_send_packet(decoder, packet) < 0)
            continue;
        int ret = avcodec_receive_frame(decoder, frame);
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
    scale = sws_getCachedContext(scale, frame->width, frame->height,
                                 static_cast<AVPixelFormat>(frame->format),
                                 PreviewWidth, PreviewHeight, AV_PIX_FMT_BGRA,
                                 SWS_POINT, nullptr, nullptr, nullptr);
    if (!scale)
        return false;
    uint8_t *dst[4] = {pixels};
    int stride[4] = {PreviewWidth * 4};
    return sws_scale(scale, frame->data, frame->linesize, 0, frame->height,
                     dst, stride) == PreviewHeight;
}

bool VideoCodec::startRecording(const std::string &base)
{
    if (base.empty() || output || !packet || !packet->data || packet->size <= 0 ||
        decoder->codec_id != AV_CODEC_ID_MJPEG)
        return false;
    videoPath = base + ".mjpeg";
    // Keep a descriptor for fsync, opened before the first write to catch delayed errors.
    syncFd = ::open(videoPath.c_str(), O_WRONLY | O_EXCL | O_CREAT, 0644);
    if (syncFd < 0)
        return false;

    AVStream *stream = nullptr;
    if (avformat_alloc_output_context2(&output, nullptr, "mjpeg", videoPath.c_str()) >= 0 && output)
        stream = avformat_new_stream(output, nullptr);
    if (stream)
        stream->time_base = input->streams[streamIndex]->time_base;
    if (stream && avcodec_parameters_copy(stream->codecpar, input->streams[streamIndex]->codecpar) >= 0 &&
        avio_open(&output->pb, videoPath.c_str(), AVIO_FLAG_WRITE) >= 0 &&
        avformat_write_header(output, nullptr) >= 0)
    {
        headerWritten = true;
        if (writePacket() && writeNewFile(base + ".jpeg", packet->data, packet->size))
            return true;
    }

    // No usable capture was announced. Roll back only our newly created file.
    finishRecording();
    unlink(videoPath.c_str());
    return false;
}

bool VideoCodec::writePacket()
{
    if (!headerWritten || packetFailed || !packet || packet->stream_index != streamIndex)
        return false;
    AVStream *out = output->streams[0];
    av_packet_rescale_ts(packet, input->streams[streamIndex]->time_base, out->time_base);
    packet->stream_index = out->index;
    packet->pos = -1;
    const int result = av_write_frame(output, packet);
    // A successful muxer call can still leave a buffered filesystem error.
    avio_flush(output->pb);
    const int64_t position = avio_tell(output->pb);
    if (result < 0 || output->pb->error < 0 || position <= completeBytes)
    {
        packetFailed = true;
        return false;
    }
    completeBytes = position;
    return true;
}

bool VideoCodec::finishRecording()
{
    bool ok = true;
    if (output)
    {
        if (headerWritten && av_write_trailer(output) < 0)
            ok = false;
        if (output->pb && avio_closep(&output->pb) < 0)
            ok = false;
        avformat_free_context(output);
        output = nullptr;
    }
    if (syncFd >= 0)
    {
        // Raw MJPEG needs no index. A short write can leave a torn final JPEG.
        // Trim only that failed packet, after the muxer has closed its descriptor.
        if (packetFailed && completeBytes > 0 && ftruncate(syncFd, completeBytes) != 0)
            perror("Could not trim incomplete MJPEG frame");
        if (fsync(syncFd) != 0 || packetFailed || !completeBytes)
            ok = false;
        if (::close(syncFd) != 0)
            ok = false;
        syncFd = -1;
    }
    headerWritten = packetFailed = false;
    completeBytes = 0;
    return ok;
}
