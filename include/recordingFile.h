#pragma once
#include "videoCodec.h"
#include "utils/mediaFile.h"
#include "utils/recordingTimeline.h"

// Confined to the recording worker. An input may disconnect before finish().
class RecordingFile
{
public:
    RecordingFile() = default;
    ~RecordingFile() { finish(); }
    RecordingFile(const RecordingFile &) = delete;
    RecordingFile &operator=(const RecordingFile &) = delete;

    bool open(const CaptureTarget &base, EncodedFrame first, const timeline::Moment &moment = {});
    bool write(const EncodedFrame &frame, const timeline::Moment &moment = {});
    bool finish();
    StorageError error() const { return failure; }
    StorageInfo storage() const { return space; }
    bool takeTimelineError()
    {
        const bool failed = timelineFailed;
        timelineFailed = false;
        return failed;
    }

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
    std::string videoName, coverName, rawName, srName, timelineName;
    MediaIdentity video, cover;
    timeline::Writer log;
    bool timelineEnabled = false, timelineFailed = false;
    int coverBytes = 0;
    int accessWatch = -1;
    uint32_t streamCrc = 0;
    static int writePacket(void *opaque, uint8_t *data, int size);
    bool attachOutput();
    bool companionsAbsent() const;
    bool canAppend(int size);
    bool coverMatches() const;
    bool closeFile(const AVPacket *rollback);
    bool headerWritten = false;
    bool packetFailed = false;
    int64_t completeBytes = 0;
};
