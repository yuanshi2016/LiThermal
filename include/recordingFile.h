#pragma once
#include "videoCodec.h"
#include "utils/mediaFile.h"

// Confined to the recording worker. An input may disconnect before finish().
class RecordingFile
{
public:
    RecordingFile() = default;
    ~RecordingFile() { finish(); }
    RecordingFile(const RecordingFile &) = delete;
    RecordingFile &operator=(const RecordingFile &) = delete;

    bool open(const CaptureTarget &base, EncodedFrame first);
    bool write(const EncodedFrame &frame);
    bool finish();
    StorageError error() const { return failure; }
    StorageInfo storage() const { return space; }

private:
    struct Sink
    {
        int fd = -1;
        int error = 0;
        int64_t accepted = 0;
    } sink;
    AVFormatContext *output = nullptr;
    AVRational sourceTimeBase{};
    CaptureTarget target;
    StorageInfo space{};
    StorageError failure = StorageError::None;
    std::string videoName, coverName;
    MediaIdentity video, cover;
    int coverBytes = 0;
    static int writePacket(void *opaque, uint8_t *data, int size);
    bool attachOutput();
    bool canAppend(int size);
    bool coverMatches() const;
    bool closeFile(const AVPacket *rollback);
    bool headerWritten = false;
    bool packetFailed = false;
    int64_t completeBytes = 0;
};
