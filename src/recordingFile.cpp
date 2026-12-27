#include "recordingFile.h"
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

// Bind the muxer to the original O_EXCL descriptor. Opening the pathname a
// second time could truncate a different file if the host just replaced it.
static int writePacket(void *opaque, uint8_t *data, int size)
{
    const int fd = *static_cast<int *>(opaque);
    int offset = 0;
    while (offset < size)
    {
        const ssize_t n = ::write(fd, data + offset, size - offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return AVERROR(n < 0 ? errno : EIO);
        offset += n;
    }
    return size;
}

static bool attachOutput(AVFormatContext *output, int &fd)
{
    constexpr int capacity = 16384;
    auto *buffer = static_cast<uint8_t *>(av_malloc(capacity));
    if (!buffer)
        return false;
    output->pb = avio_alloc_context(buffer, capacity, 1, &fd, nullptr, writePacket, nullptr);
    if (!output->pb)
    {
        av_free(buffer);
        return false;
    }
    output->flags |= AVFMT_FLAG_CUSTOM_IO;
    return true;
}

bool RecordingFile::open(const std::string &base, EncodedFrame first)
{
    auto *packet = first.packet.get();
    if (base.empty() || output || !packet || !first.params ||
        first.params->codec_id != AV_CODEC_ID_MJPEG)
        return false;
    sourceTimeBase = first.timeBase;
    videoPath = base + ".mjpeg";
    coverPath = base + ".jpeg";
    fd = ::open(videoPath.c_str(), O_WRONLY | O_EXCL | O_CREAT, 0644);
    if (fd < 0)
        return false;

    AVStream *stream = nullptr;
    if (avformat_alloc_output_context2(&output, nullptr, "mjpeg", videoPath.c_str()) >= 0 && output)
        stream = avformat_new_stream(output, nullptr);
    if (stream)
        stream->time_base = sourceTimeBase;
    if (stream && avcodec_parameters_copy(stream->codecpar, first.params.get()) >= 0 &&
        attachOutput(output, fd) &&
        avformat_write_header(output, nullptr) >= 0)
    {
        headerWritten = true;
        if (write(first) && writeNewFile(coverPath, packet->data, packet->size, cover))
        {
            coverBytes = packet->size;
            MediaIdentity video;
            if (video.remember(fd) && video.matches(videoPath, completeBytes))
                return true;
        }
    }

    // No usable capture was announced. Roll back only our newly created file.
    closeFile(true);
    return false;
}

bool RecordingFile::write(const EncodedFrame &frame)
{
    auto *packet = frame.packet.get();
    if (!headerWritten || packetFailed || !packet || !packet->data || packet->size <= 0)
        return false;
    AVStream *out = output->streams[0];
    av_packet_rescale_ts(packet, sourceTimeBase, out->time_base);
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

bool RecordingFile::finish()
{
    return closeFile(false);
}

bool RecordingFile::closeFile(bool rollback)
{
    bool ok = true;
    if (output)
    {
        if (headerWritten && av_write_trailer(output) < 0)
            ok = false;
        if (output->pb)
        {
            avio_flush(output->pb);
            if (output->pb->error < 0)
                ok = false;
            av_freep(&output->pb->buffer);
            avio_context_free(&output->pb);
        }
        avformat_free_context(output);
        output = nullptr;
    }
    if (fd >= 0)
    {
        // Raw MJPEG needs no index. A short write can leave a torn final JPEG.
        // Trim only that failed packet, after flushing the muxer.
        if (packetFailed && completeBytes > 0 && ftruncate(fd, completeBytes) != 0)
            perror("Could not trim incomplete MJPEG frame");
        if (fsync(fd) != 0 || packetFailed || !completeBytes)
            ok = false;
        MediaIdentity identity;
        if (!identity.remember(fd) || !identity.matches(videoPath, rollback ? -1 : completeBytes))
            ok = false;
        else if (rollback && unlink(videoPath.c_str()) != 0)
            perror("Could not remove incomplete recording");
        if (coverBytes && cover.matches(coverPath, coverBytes))
        {
            if (rollback && unlink(coverPath.c_str()) != 0)
                perror("Could not remove incomplete cover");
        }
        else
            ok = false;
        if (::close(fd) != 0)
            ok = false;
        fd = -1;
    }
    headerWritten = packetFailed = false;
    completeBytes = 0;
    coverBytes = 0;
    return ok;
}
