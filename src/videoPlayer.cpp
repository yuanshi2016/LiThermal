#include "videoPlayer.h"
#include "runtimeStats.h"
#include <unistd.h>
#include <algorithm>

VideoPlayer videoPlayer;

void VideoPlayer::start(const std::string &url)
{
    if (worker.joinable() || stopping)
        return;
    avformat_network_init();
    recorder.start();
    worker = std::thread(&VideoPlayer::run, this, url);
}

bool VideoPlayer::stop()
{
    stopping = true;
    if (worker.joinable())
        worker.join();
    return recorder.shutdown();
}

VideoStatus VideoPlayer::poll()
{
    std::lock_guard<std::mutex> lock(mutex);
    const uint8_t *pixels = nullptr;
    if (pending)
    {
        std::swap(front, ready);
        pixels = buffers[front];
        pending = false;
    }
    RecordState stoppingError;
    const auto recording = recorder.poll(&stoppingError);
    return {session, recording, pixels, frameMs, continuousSinceMs, stoppingError};
}

bool VideoPlayer::startRecording(const char *base)
{
    std::lock_guard<std::mutex> lock(mutex);
    return !stopping && session && monotonicMs() - frameMs < PreviewTimeoutMs &&
           recorder.requestStart(base);
}

void VideoPlayer::stopRecording()
{
    // No dependency on a future network packet to close an active recording.
    recorder.requestStop();
}

void VideoPlayer::run(const std::string &url)
{
    VideoCodec codec(stopping);
    const uint64_t start = monotonicMs();
    const bool stats = runtimeStatsEnabled();
    bool linkReady = false;
    int retryMs = 500;
    unsigned attempts = 0;
    while (!stopping)
    {
        const uint64_t attempt = monotonicMs();
        const bool cameraReady = cameraUtils.checkCameraConnection() && cameraUtils.setCameraIP();
        if (cameraReady != linkReady)
            traceEvent(cameraReady ? "usb0 configured" : "usb0 unavailable");
        linkReady = cameraReady;
        if (cameraReady && codec.open(url.c_str()))
        {
            uint64_t lastLog = monotonicMs();
            bool first = true;
            unsigned decoded = 0, replaced = 0;
            while (!stopping)
            {
                const uint64_t beforeRead = monotonicMs();
                if (!codec.readFrame())
                    break;
                const uint64_t received = monotonicMs();
                if (!codec.convert(buffers[writing], sizeof(buffers[writing])))
                    break;
                ++decoded;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (!session)
                    {
                        if (++generation == 0)
                            ++generation;
                        session = generation;
                        continuousSinceMs = received;
                    }
                    else if (received - frameMs >= PreviewTimeoutMs)
                        continuousSinceMs = received;
                    frameMs = received;
                    if (pending)
                        ++replaced;
                    std::swap(writing, ready);
                    pending = true;
                }
                recorder.submit(codec);
                retryMs = 500;
                attempts = 0;
                if (first)
                {
                    fprintf(stderr, "Video %u: first frame after %llu ms (attempt %llu ms)\n",
                            generation, static_cast<unsigned long long>(received - start),
                            static_cast<unsigned long long>(received - attempt));
                    first = false;
                }
                if (stats && received - lastLog >= 5000)
                {
                    fprintf(stderr, "Video %u: %u decoded, %u unshown in %llu ms\n",
                            generation, decoded, replaced, static_cast<unsigned long long>(received - lastLog));
                    decoded = replaced = 0;
                    lastLog = received;
                }
                // RTSP normally paces itself. Yield only for a burst of already
                // buffered frames, giving the UI time to run without a fixed 20 ms tax.
                const uint64_t elapsed = monotonicMs() - beforeRead;
                if (elapsed < 10)
                    usleep((10 - elapsed) * 1000);
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            session = 0;
            frameMs = continuousSinceMs = 0;
            pending = false;
            if (!stopping)
                recorder.requestStop(true);
        }
        codec.closeInput();
        if (stopping)
            break;
        if (++attempts <= 3 || attempts % 30 == 0)
            fprintf(stderr, "Video unavailable, retrying in %d ms\n", retryMs);
        for (int ms = 0; !stopping && ms < retryMs; ms += 25)
            usleep(25000);
        retryMs = std::min(2000, retryMs * 2);
    }
}
