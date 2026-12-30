#include "recordingFile.h"
#include "cameraUtils.h"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <new>
#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>

namespace
{
// The writer never reopens the video. Watch the original inode, not a path
// that might have been replaced. Any outside open (even read-only), loss of
// the watch, or unavailable kernel support calls for a full check on close.
int watchVideo(int fd)
{
    const int events = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (events >= 0)
    {
        char path[48];
        snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
        if (inotify_add_watch(events, path, IN_OPEN | IN_CLOSE_WRITE | IN_MOVE_SELF | IN_DELETE_SELF) >= 0)
            return events;
        close(events);
    }
    return -1;
}

bool noOtherAccess(int watch)
{
    pollfd event{watch, POLLIN, 0};
    return watch >= 0 && poll(&event, 1, 0) == 0;
}
}

// Bind the muxer to the original O_EXCL descriptor. Opening the pathname a
// second time could truncate a different file if the host just replaced it.
int RecordingFile::writePacket(void *opaque, uint8_t *data, int size)
{
    auto &sink = *static_cast<Sink *>(opaque);
    int offset = 0;
    while (offset < size)
    {
        const ssize_t n = ::write(sink.fd, data + offset, size - offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
        {
            sink.error = n < 0 ? errno : EIO;
            return AVERROR(sink.error);
        }
        offset += n;
        sink.accepted += n;
    }
    return size;
}

bool RecordingFile::attachOutput()
{
    constexpr int capacity = 16384;
    auto *buffer = static_cast<uint8_t *>(av_malloc(capacity));
    if (!buffer)
        return false;
    output->pb = avio_alloc_context(buffer, capacity, 1, &sink, nullptr, writePacket, nullptr);
    if (!output->pb)
    {
        av_free(buffer);
        return false;
    }
    output->flags |= AVFMT_FLAG_CUSTOM_IO;
    return true;
}

bool RecordingFile::open(const CaptureTarget &base, EncodedFrame first, const timeline::Moment &moment)
{
    auto *packet = first.packet.get();
    if (output || sink.fd >= 0)
        return false;
    failure = StorageError::IO;
    space = {};
    timelineEnabled = moment.session != 0;
    if (base.empty() || !packet || !packet->data || packet->size <= 0 || !first.params ||
        first.params->codec_id != AV_CODEC_ID_MJPEG)
        return false;
    // Prepare every name before creating files. In particular, finishing or
    // rolling back a clip must not allocate path strings under memory pressure.
    try
    {
        target = base;
        failure = target.prepare(static_cast<uint64_t>(packet->size) * 2, &space);
        if (failure == StorageError::None)
        {
            videoName = target.leaf(".mjpeg");
            coverName = target.leaf(".jpeg");
            rawName = target.leaf(".raw");
            srName = target.leaf(SuperPhotoSuffix);
            if (!timelineEnabled)
                timelineName = target.leaf(RecordingTimelineSuffix);
        }
    }
    catch (const std::bad_alloc &)
    {
        failure = StorageError::IO;
    }
    if (failure != StorageError::None)
    {
        target = {};
        return false;
    }
    sourceTimeBase = first.timeBase;
    const int dir = target.directoryFd();
    sink.fd = openat(dir, videoName.c_str(), O_RDWR | O_APPEND | O_EXCL | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (sink.fd < 0)
    {
        failure = storageError(errno);
        target = {};
        return false;
    }
    if (!video.remember(sink.fd, 0))
    {
        failure = StorageError::Changed;
        closeFile(packet);
        return false;
    }

    accessWatch = watchVideo(sink.fd);
    streamCrc = 0;
    AVStream *stream = nullptr;
    if (avformat_alloc_output_context2(&output, nullptr, "mjpeg", videoName.c_str()) >= 0 && output)
        stream = avformat_new_stream(output, nullptr);
    if (stream)
        stream->time_base = sourceTimeBase;
    if (stream && avcodec_parameters_copy(stream->codecpar, first.params.get()) >= 0 &&
        attachOutput() &&
        avformat_write_header(output, nullptr) >= 0)
    {
        headerWritten = true;
        if (write(first) && target.current() &&
            writeMediaPart(dir, coverName, packet->data, packet->size, cover, failure))
        {
            coverBytes = packet->size;
            space.availableBytes -= coverBytes;
            if (syncStorage(dir, failure, true) && target.current() && companionsAbsent() &&
                video.matches(dir, videoName) && mediaBytesMatch(sink.fd, 0, packet->data, packet->size) &&
                cover.verify(dir, coverName, packet->data, packet->size))
            {
                // The optional log starts only after a usable video and cover
                // exist. Failure of this companion never rolls back the clip.
                if (timelineEnabled && (!log.open(target) ||
                    !log.append(moment, packet->data, packet->size, space.availableBytes)))
                    timelineFailed = true;
                return true;
            }
        }
        if (failure == StorageError::None)
            failure = StorageError::Changed;
    }

    // No usable capture was announced. Roll back only our newly created file.
    if (failure == StorageError::None)
        failure = StorageError::IO;
    closeFile(packet);
    return false;
}

bool RecordingFile::companionsAbsent() const
{
    const auto absent = [this](const std::string &name) {
        struct stat info;
        return fstatat(target.directoryFd(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW) < 0 &&
               errno == ENOENT;
    };
    return absent(rawName) && absent(srName) && (timelineEnabled || absent(timelineName));
}

bool RecordingFile::canAppend(int size)
{
    // Debit admitted payloads between actual filesystem samples. Always probe
    // again at the limit so a newly freed card can continue recording.
    const int dir = target.directoryFd();
    const auto need = StorageReserveBytes + static_cast<uint64_t>(size) * (coverBytes ? 1 : 2);
    if (monotonicMs() - space.checkedMs >= 1000 || space.availableBytes < need)
    {
        if (!target.current() || !companionsAbsent())
            failure = StorageError::Changed;
        else
        {
            space = storageInfo(dir);
            space.availableBytes -= std::min<uint64_t>(space.availableBytes, log.pendingBytes());
            failure = space.error;
            if (failure == StorageError::None && space.availableBytes < need)
                failure = StorageError::Full;
        }
    }
    if (!video.matches(dir, videoName) || (coverBytes && !cover.matches(dir, coverName)))
        failure = StorageError::Changed;
    return failure == StorageError::None;
}

bool RecordingFile::write(const EncodedFrame &frame, const timeline::Moment &moment)
{
    auto *packet = frame.packet.get();
    if (!headerWritten || packetFailed || !packet || !packet->data || packet->size <= 0)
        return false;
    if (!canAppend(packet->size))
        return false;
    AVStream *out = output->streams[0];
    av_packet_rescale_ts(packet, sourceTimeBase, out->time_base);
    packet->stream_index = out->index;
    packet->pos = -1;
    const int result = av_write_frame(output, packet);
    // A successful muxer call can still leave a buffered filesystem error.
    avio_flush(output->pb);
    const int64_t position = avio_tell(output->pb);
    // The raw MJPEG muxer stores packet bytes unchanged. Verify this append
    // immediately, and retain a rolling CRC for a possible check at close.
    const auto accepted = sink.accepted - completeBytes;
    MediaIdentity current;
    if (accepted < 0 || accepted > packet->size || !current.remember(sink.fd, sink.accepted) ||
        !mediaBytesMatch(sink.fd, completeBytes, packet->data, accepted) ||
        !current.matches(target.directoryFd(), videoName))
    {
        failure = StorageError::Changed;
        packetFailed = true;
        return false;
    }
    video = current;
    if (result < 0 || output->pb->error < 0 || position != sink.accepted || accepted != packet->size)
    {
        failure = storageError(sink.error);
        packetFailed = true;
        // Trim only bytes known to be the prefix of this failed packet.
        if (completeBytes && accepted && ftruncate(sink.fd, completeBytes) == 0)
            video.remember(sink.fd, completeBytes);
        return false;
    }
    streamCrc = timeline::checksum(packet->data, packet->size, streamCrc);
    completeBytes = position;
    space.availableBytes -= accepted;
    if (log.active() && !log.append(moment, packet->data, packet->size, space.availableBytes))
        timelineFailed = true;
    return true;
}

bool RecordingFile::finish()
{
    return closeFile(nullptr);
}

bool RecordingFile::coverMatches() const
{
    const int dir = target.directoryFd();
    if (!coverBytes || !cover.matches(dir, coverName))
        return false;
    const int fd = openat(dir, coverName.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return false;
    if (!cover.matchesDescriptor(fd))
    {
        close(fd);
        return false;
    }
    unsigned char bytes[4096];
    int offset = 0;
    while (offset < coverBytes)
    {
        const auto n = read(fd, bytes, std::min<int>(sizeof(bytes), coverBytes - offset));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0 || !mediaBytesMatch(sink.fd, offset, bytes, n))
            break;
        offset += n;
    }
    return close(fd) == 0 && offset == coverBytes && cover.matches(dir, coverName);
}

bool RecordingFile::closeFile(const AVPacket *rollback)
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
    if (sink.fd >= 0)
    {
        const int dir = target.directoryFd();
        if (rollback)
        {
            if (sink.accepted <= rollback->size)
                video.rollback(dir, videoName, rollback->data, sink.accepted);
            cover.rollback(dir, coverName, rollback->data, rollback->size);
        }
        else if (!syncStorage(sink.fd, failure) || packetFailed || !completeBytes)
            ok = false;
        else if (video.file.st_size != completeBytes || !video.matchesDescriptor(sink.fd) || !coverMatches() ||
                 (!noOtherAccess(accessWatch) && !timeline::verifyChecksum(sink.fd, completeBytes, streamCrc)))
        {
            failure = StorageError::Changed;
            ok = false;
        }
        if (accessWatch >= 0)
        {
            ::close(accessWatch);
            accessWatch = -1;
        }
        if (::close(sink.fd) != 0)
        {
            failure = storageError(errno);
            ok = false;
        }
        if (log.active())
        {
            if (!ok || rollback || !target.current() || !video.matches(dir, videoName) ||
                !cover.matches(dir, coverName))
            {
                log.abandon();
                timelineFailed = true;
            }
            else if (!log.finish())
                timelineFailed = true;
        }
        if (!rollback && ok && (!companionsAbsent() || !video.matches(dir, videoName) ||
                               !cover.matches(dir, coverName) || !target.current()))
        {
            failure = StorageError::Changed;
            ok = false;
        }
        if (!ok && failure == StorageError::None)
            failure = StorageError::IO;
        sink = {};
        target = {};
        cover = video = {};
    }
    headerWritten = packetFailed = false;
    completeBytes = 0;
    coverBytes = 0;
    return ok;
}
