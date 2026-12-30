#include "utils/recordingTimeline.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
extern "C" {
#include <libavutil/crc.h>
}

namespace timeline
{
uint32_t checksum(const uint8_t *data, unsigned size, uint32_t previous)
{
    return av_crc(av_crc_get_table(AV_CRC_32_IEEE_LE), previous ^ UINT32_MAX, data, size) ^ UINT32_MAX;
}

bool verifyChecksum(int fd, int64_t bytes, uint32_t expected, int64_t offset)
{
    if (offset < 0 || offset >= bytes)
        return false;
    uint8_t block[16384];
    uint32_t crc = 0;
    while (offset < bytes)
    {
        const auto n = pread(fd, block, std::min<int64_t>(sizeof(block), bytes - offset), offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        crc = checksum(block, static_cast<unsigned>(n), crc);
        offset += n;
    }
    return bytes > 0 && crc == expected;
}

namespace
{
constexpr char header[] = "frame,elapsed_ms,frame_bytes,video_end,frame_crc32,sample_seq,age_ms,status,"
                          "max_c,min_c,mean_c,max_x,max_y,min_x,min_y\r\n";
constexpr size_t maxLine = 256;
constexpr uint32_t maxDelay = 10000; // Reject corrupt timestamps that would stall playback.

bool valid(const temperature_point_t &value)
{
    if (!(value.minTemperature >= -273.15f && value.maxTemperature <= 3000.f &&
          value.minTemperature <= value.averageTemperature && value.averageTemperature <= value.maxTemperature))
        return false;
    for (float v : {value.MaxTemperaturePoint.positionX, value.MaxTemperaturePoint.positionY,
                    value.MinTemperaturePoint.positionX, value.MinTemperaturePoint.positionY})
        if (!(v >= 0 && v <= 1))
            return false;
    return true;
}

// Decimal points and six decimal places are independent of the UI locale.
size_t format(char (&line)[maxLine], const Moment &moment, uint64_t frame, uint64_t elapsed,
              uint64_t end, unsigned bytes, uint32_t crc)
{
    const auto &sample = moment.sample;
    const auto &v = sample.value;
    const auto state = sample.status(moment.receivedMs, moment.session);
    const bool available = sample.sequence && sample.session == moment.session && sample.receivedMs &&
                           sample.receivedMs <= moment.receivedMs && state != TemperatureState::Idle &&
                           (state != TemperatureState::Valid || valid(v));
    char reading[48] = ",,missing";
    if (available)
    {
        const char *status = state == TemperatureState::Valid ? "valid" :
                             state == TemperatureState::Frozen ? "frozen" : "stale";
        snprintf(reading, sizeof(reading), "%u,%llu,%s", unsigned(sample.sequence),
                 static_cast<unsigned long long>(moment.receivedMs - sample.receivedMs), status);
    }
    int n = snprintf(line, maxLine, "%llu,%llu,%u,%llu,%u,%s",
                     static_cast<unsigned long long>(frame), static_cast<unsigned long long>(elapsed),
                     bytes, static_cast<unsigned long long>(end), unsigned(crc), reading);
    if (n <= 0 || size_t(n) >= maxLine)
        return 0;
    if (available && state == TemperatureState::Valid)
    {
        for (float number : {v.maxTemperature, v.minTemperature, v.averageTemperature,
                             v.MaxTemperaturePoint.positionX, v.MaxTemperaturePoint.positionY,
                             v.MinTemperaturePoint.positionX, v.MinTemperaturePoint.positionY})
        {
            const unsigned scaled = unsigned(std::llround(std::fabs(double(number)) * 1000000));
            const int size = snprintf(line + n, maxLine - n, ",%s%u.%06u",
                                      number < 0 && scaled ? "-" : "", scaled / 1000000, scaled % 1000000);
            if (size <= 0 || size_t(size) >= maxLine - n)
                return 0;
            n += size;
        }
    }
    else
    {
        if (size_t(n) + 7 >= maxLine)
            return 0;
        memset(line + n, ',', 7);
        n += 7;
    }
    if (size_t(n) + 2 >= maxLine)
        return 0;
    memcpy(line + n, "\r\n", 2);
    return n + 2;
}

template<class T>
bool integer(const char *text, T &out)
{
    if (!*text)
        return false;
    T n = 0;
    for (; *text; ++text)
    {
        const unsigned digit = unsigned(*text - '0');
        if (digit > 9 || n > (T(-1) - digit) / 10)
            return false;
        n = n * 10 + digit;
    }
    out = n;
    return true;
}

bool decimal(char *text, float &out)
{
    const bool negative = *text == '-';
    if (negative)
        ++text;
    char *dot = strchr(text, '.');
    if (!dot || strlen(dot + 1) != 6)
        return false;
    *dot = 0;
    unsigned whole, fraction;
    if (!integer(text, whole) || whole > 3000 || !integer(dot + 1, fraction))
        return false;
    out = float((negative ? -1 : 1) * (double(whole) + fraction / 1000000.0));
    return true;
}
} // namespace

bool Writer::open(const CaptureTarget &base)
{
    if (active() || !base.current())
        return false;
    try
    {
        target = base;
        name = base.leaf(RecordingTimelineSuffix);
    }
    catch (const std::bad_alloc &)
    {
        target = {};
        return false;
    }
    fd = openat(target.directoryFd(), name.c_str(),
                O_RDWR | O_APPEND | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    file = {};
    used = 0;
    previous = frames = videoEnd = 0;
    streamCrc = 0;
    if (fd < 0 || !file.remember(fd, 0) || !file.matches(target.directoryFd(), name))
        return fail();
    return true;
}

bool Writer::append(const Moment &moment, const uint8_t *data, unsigned bytes, uint64_t &available)
{
    if (!active() || !moment.session || !moment.receivedMs || !data || !bytes ||
        (frames && moment.receivedMs - previous > maxDelay) || videoEnd > UINT64_MAX - bytes)
        return fail();
    if (!frames)
        start = moment.receivedMs;
    char line[maxLine];
    const auto size = format(line, moment, frames, moment.receivedMs - start, videoEnd + bytes,
                             bytes, checksum(data, bytes));
    const auto total = size + (frames ? 0 : sizeof(header) - 1);
    if (!size || available < StorageReserveBytes + total)
        return fail();
    if (used + total > sizeof(buffer) && !flush())
        return false;
    if (!frames)
    {
        used = sizeof(header) - 1;
        memcpy(buffer, header, used);
    }
    memcpy(buffer + used, line, size);
    used += size;
    available -= total;
    previous = moment.receivedMs;
    videoEnd += bytes;
    ++frames;
    return true;
}

bool Writer::flush()
{
    const int dir = target.directoryFd();
    if (!target.current() || !file.matches(dir, name))
        return fail();
    size_t written = 0;
    while (written < used)
    {
        const auto n = write(fd, buffer + written, used - written);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        written += n;
    }
    MediaIdentity current;
    const auto offset = file.file.st_size;
    if (!current.remember(fd, offset + written) || !mediaBytesMatch(fd, offset, buffer, written) ||
        !current.matches(dir, name))
        return fail();
    file = current;
    if (written != used)
    {
        // A first batch is still wholly in memory, so it can be rolled back.
        // Never unlink a longer file based on a verified suffix alone.
        if (!offset)
            file.rollback(dir, name, buffer, written);
        return fail();
    }
    streamCrc = checksum(reinterpret_cast<const uint8_t *>(buffer), used, streamCrc);
    used = 0;
    return true;
}

bool Writer::fail()
{
    if (fd >= 0)
    {
        ::close(fd);
        if (!file.file.st_size)
            file.rollback(target.directoryFd(), name, buffer, 0);
    }
    fd = -1;
    used = 0;
    target = {};
    return false;
}

bool Writer::finish()
{
    if (!active())
        return true;
    if (!frames)
        return fail();
    if (!flush())
        return false;
    StorageError error;
    const int dir = target.directoryFd();
    // A concurrent edit to an earlier batch can share the timestamp of our
    // own last write. Check the complete sidecar before reporting success.
    const bool synced = syncStorage(fd, error) && file.matchesDescriptor(fd) &&
                        verifyChecksum(fd, file.file.st_size, streamCrc) && file.matchesDescriptor(fd);
    const bool ok = ::close(fd) == 0 && synced && syncStorage(dir, error, true) &&
                    file.matches(dir, name) && target.current();
    fd = -1;
    target = {};
    return ok;
}

bool Reader::parse(char *line, Row &out)
{
    const auto n = strlen(line);
    if (n < 2 || strcmp(line + n - 2, "\r\n") != 0)
        return false;
    line[n - 2] = 0;
    char *field[15] = {line};
    for (int i = 1; i < 15; ++i)
    {
        char *comma = strchr(field[i - 1], ',');
        if (!comma)
            return false;
        *comma = 0;
        field[i] = comma + 1;
    }
    out = {};
    if (!integer(field[0], out.frame) || !integer(field[1], out.time) ||
        !integer(field[2], out.bytes) || !out.bytes || !integer(field[3], out.end) ||
        out.end < out.bytes || !integer(field[4], out.crc))
        return false;
    if (!strcmp(field[7], "missing"))
    {
        if (*field[5] || *field[6])
            return false;
    }
    else
    {
        uint32_t sequence;
        uint64_t age;
        if (!integer(field[5], sequence) || !sequence || !integer(field[6], age))
            return false;
        if (!strcmp(field[7], "valid"))
        {
            auto &v = out.value;
            out.valid = true;
            return age < TemperatureFreshMs && decimal(field[8], v.maxTemperature) &&
                   decimal(field[9], v.minTemperature) && decimal(field[10], v.averageTemperature) &&
                   decimal(field[11], v.MaxTemperaturePoint.positionX) &&
                   decimal(field[12], v.MaxTemperaturePoint.positionY) &&
                   decimal(field[13], v.MinTemperaturePoint.positionX) &&
                   decimal(field[14], v.MinTemperaturePoint.positionY) && valid(v);
        }
        if (strcmp(field[7], "stale") && (strcmp(field[7], "frozen") || age >= TemperatureFreshMs))
            return false;
    }
    for (int i = 8; i < 15; ++i)
        if (*field[i])
            return false;
    return true;
}

bool Reader::readRow(Row &out)
{
    char line[maxLine];
    return fgets(line, sizeof(line), input) && parse(line, out);
}

bool Reader::open(int descriptor, int64_t videoBytes)
{
    close();
    if (descriptor < 0)
        return false;
    input = fdopen(descriptor, "r");
    if (!input)
    {
        ::close(descriptor);
        return false;
    }
    struct stat info;
    char line[maxLine];
    if (videoBytes <= 0 || fstat(descriptor, &info) != 0 || !file.remember(descriptor, info.st_size) ||
        info.st_size <= int64_t(sizeof(header)) || !fgets(line, sizeof(line), input) ||
        strcmp(line, header) || !readRow(current) || current.frame || current.time ||
        current.end != current.bytes)
        return discard();

    // Check the final row against the video length before showing even the
    // first reading. An interrupted write cannot masquerade as a complete log.
    const size_t bytes = std::min<int64_t>(info.st_size, maxLine);
    char tail[maxLine + 1];
    if (pread(descriptor, tail, bytes, info.st_size - bytes) != ssize_t(bytes) ||
        tail[bytes - 1] != '\n' || memchr(tail, 0, bytes))
        return discard();
    tail[bytes] = 0;
    size_t pos = bytes - 1;
    while (pos && tail[pos - 1] != '\n')
        --pos;
    Row final;
    videoSize = videoBytes;
    if (!pos || !parse(tail + pos, final) || final.end != videoSize ||
        final.frame >= videoSize || !file.matchesDescriptor(descriptor))
        return discard();
    lastFrame = final.frame;
    delay = 40;
    return true;
}

bool Reader::next(const uint8_t *data, unsigned bytes, Playback &out)
{
    out = {};
    if (!input || !data || current.bytes != bytes || current.end > videoSize ||
        current.crc != checksum(data, bytes) || !file.matchesDescriptor(fileno(input)))
        return discard();
    const Row shown = current;
    if (shown.frame == lastFrame)
    {
        if (shown.end != videoSize || fgetc(input) != EOF || ferror(input))
            return discard();
        close();
    }
    else
    {
        if (!readRow(current) || current.frame != shown.frame + 1 ||
            current.end != shown.end + current.bytes || current.end > videoSize ||
            current.time - shown.time > maxDelay)
            return discard();
        delay = uint32_t(current.time - shown.time);
    }
    out.delayMs = delay;
    out.valid = shown.valid;
    out.value = shown.value;
    return true;
}

void Reader::close()
{
    if (input)
        fclose(input);
    input = nullptr;
}

bool Reader::discard()
{
    close();
    return false;
}
} // namespace timeline
