#pragma once
#include "cameraUtils.h"
#include <cstdio>

namespace timeline
{
// Apply the same byte-wise CRC to a stream of packets or CSV batches. This
// checks accidental edits while a recording is being appended.
uint32_t checksum(const uint8_t *data, unsigned size, uint32_t previous = 0);
// Verify [offset, bytes) without changing the caller's stream position.
bool verifyChecksum(int fd, int64_t bytes, uint32_t expected, int64_t offset = 0);

// Captured at packet admission. The disk worker must never substitute a later
// reading for this frame, even when it has been stalled for several seconds.
struct Moment
{
    uint64_t receivedMs = 0;
    uint32_t session = 0; // Zero disables temperature logging for this clip.
    TemperatureSample sample;
};

class Writer
{
public:
    Writer() = default;
    ~Writer() { finish(); }
    Writer(const Writer &) = delete;
    Writer &operator=(const Writer &) = delete;
    bool open(const CaptureTarget &base);
    bool append(const Moment &moment, const uint8_t *data, unsigned bytes, uint64_t &available);
    bool finish();
    void abandon() { fail(); }
    bool active() const { return fd >= 0; }
    size_t pendingBytes() const { return used; }

private:
    int fd = -1;
    CaptureTarget target;
    MediaIdentity file;
    std::string name;
    uint64_t start = 0, previous = 0, frames = 0, videoEnd = 0;
    uint32_t streamCrc = 0;
    char buffer[4096];
    size_t used = 0;
    bool flush();
    bool fail();
};

struct Playback
{
    uint32_t delayMs = 40;
    bool valid = false;
    temperature_point_t value{};
};

// Stream the sidecar with one row of look-ahead. An absent or invalid sidecar
// leaves the existing fixed-rate MJPEG player in charge.
class Reader
{
public:
    Reader() = default;
    ~Reader() { close(); }
    Reader(const Reader &) = delete;
    Reader &operator=(const Reader &) = delete;
    bool open(int descriptor, int64_t videoBytes); // Takes ownership, even on failure.
    bool active() const { return input != nullptr; }
    bool next(const uint8_t *data, unsigned bytes, Playback &out);
    void close();

private:
    struct Row
    {
        uint64_t frame = 0, time = 0, end = 0;
        uint32_t bytes = 0, crc = 0;
        bool valid = false;
        temperature_point_t value{};
    } current;
    FILE *input = nullptr;
    MediaIdentity file;
    uint64_t videoSize = 0, lastFrame = 0;
    uint32_t delay = 40;
    static bool parse(char *line, Row &out);
    bool readRow(Row &out);
    bool discard();
};
} // namespace timeline
