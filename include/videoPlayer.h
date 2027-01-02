#pragma once
#include "videoRecorder.h"

// Six missed frames at the normal 25 Hz cadence. This is separate from the
// longer transport timeout, which tears down the entire RTSP connection.
constexpr uint64_t PreviewTimeoutMs = 250;

// Cumulative while enabled. Divide each time by its corresponding count.
// Delivery spans decode completion through poll(), including conversion and
// queueing. It cannot measure sensor exposure, network or physical LCD latency.
struct VideoStats
{
    bool enabled = false;
    uint64_t decoded = 0, converted = 0, skipped = 0;
    // Subsets of decoded (accepted frames). Reuse retains a new packet and
    // timestamp. Fallback counts software frames while Cedar was requested.
    uint64_t cedarDecoded = 0, cedarFallback = 0, reused = 0;
    uint64_t delivered = 0, replaced = 0, reconnects = 0;
    uint64_t srMerged = 0, srRejected = 0, srSkipped = 0;
    uint64_t decodeUs = 0, convertUs = 0, deliveryUs = 0;
    uint64_t maxDecodeUs = 0, maxConvertUs = 0, maxDeliveryUs = 0;
};

// Current connection attempt. Unlike startup statistics this follows retries.
enum class VideoLink { WaitingForUsb, OpeningStream, StreamOpen };

struct VideoStatus
{
    uint32_t session; // Zero until the first successfully decoded frame.
    RecordState recording;
    const uint8_t *newFrame; // Valid until a subsequent poll delivers another frame.
    uint64_t frameMs;
    uint64_t continuousSinceMs;
    RecordState stoppingError = RecordState::Idle;
    StorageInfo storage{};
    bool timelineError = false;
    VideoLink link = VideoLink::WaitingForUsb;

    RecordState recordingDisplay() const
    {
        return recording == RecordState::Stopping && stoppingError != RecordState::Idle
                   ? stoppingError : recording;
    }

    bool fresh(uint64_t now) const
    {
        return session && frameMs && now - frameMs < PreviewTimeoutMs;
    }
};

class VideoPlayer
{
public:
    void start(const std::string &url);
    bool stop();
    VideoStatus poll();
    // Hiding stops display handoff. Only an active enhanced USB stream can
    // still request BGRA conversion. Sessions and recordings remain live.
    void setPreviewVisible(bool visible);
    // Display only. Each control ranges from 0 to 100, neutral at 50.
    void setPreviewTone(unsigned brightness, unsigned contrast);
    void setPreviewQuality(const PreviewQuality &quality);
    void setStatsEnabled(bool enabled);
    VideoStats stats();
    void watchStorage(const char *directory) { recorder.watchStorage(directory); }
    bool startRecording(const CaptureTarget &base, bool logTemperature = false);
    void setTemperature(const TemperatureSample &sample) { recorder.setTemperature(sample); }
    void stopRecording();

private:
    std::thread worker;
    std::atomic<bool> stopping{false};
    std::atomic<VideoLink> link{VideoLink::WaitingForUsb};
    std::mutex mutex;
    VideoRecorder recorder;
    uint32_t session = 0;
    uint32_t generation = 0;
    uint64_t lastDecodedMs = 0, frameMs = 0, continuousSinceMs = 0;
    // Odd preview epochs are hidden. Reject work crossing even a hide/show
    // cycle that happens entirely during a single conversion.
    std::atomic<unsigned> previewEpoch{0}, statsEpoch{0};
    // Publish the pair atomically, so one entire frame uses one setting.
    std::atomic<unsigned> previewTone{50u | (50u << 8)};
    std::atomic<unsigned> previewQuality{0};
    VideoStats counters;
    uint64_t pendingSinceUs = 0;
    // The decoder writes into its own slot without holding the UI lock.
    // If a frame is still pending, it is replaced, never the displayed slot.
    alignas(32) uint8_t buffers[3][PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE] = {};
    int front = 0, ready = 1, writing = 2;
    bool pending = false;

    void run(const std::string &url);
};

extern VideoPlayer videoPlayer;
