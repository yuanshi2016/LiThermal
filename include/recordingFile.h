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

    bool open(const std::string &base, EncodedFrame first);
    bool write(const EncodedFrame &frame);
    bool finish();

private:
    AVFormatContext *output = nullptr;
    AVRational sourceTimeBase{};
    std::string videoPath, coverPath;
    MediaIdentity cover;
    int coverBytes = 0;
    int fd = -1;
    bool closeFile(bool rollback);
    bool headerWritten = false;
    bool packetFailed = false;
    int64_t completeBytes = 0;
};
