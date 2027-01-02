#include "videoPlayer.h"
#include "runtimeStats.h"
#include "usbFeed.h"
#include <unistd.h>
#include <algorithm>
#include <cinttypes>
extern "C" {
#include <libavutil/time.h>
}

VideoPlayer videoPlayer;

namespace
{
// Owned by the decoder thread. Only the display's BGRA copy is modified,
// never FFmpeg's source frame or the packet used for recording and its cover.
struct PreviewTone
{
    unsigned cached = 0xffff;
    uint8_t levels[256];

    void apply(uint8_t *pixels, unsigned tone)
    {
        if (tone == (50u | (50u << 8)))
            return;
        if (tone != cached)
        {
            const int brightness = tone & 255, contrast = tone >> 8;
            // Contrast scales around mid-gray. Brightness sets the output
            // midpoint. Round after both operations, then clip once.
            for (int i = 0; i < 256; ++i)
            {
                const int scaled = (2 * i - 255) * contrast + 255 * brightness;
                levels[i] = std::max(0, std::min(255, (scaled + 50) / 100));
            }
            cached = tone;
        }
        for (int i = 0; i < PreviewBytes; i += 4)
        {
            pixels[i] = levels[pixels[i]];
            pixels[i + 1] = levels[pixels[i + 1]];
            pixels[i + 2] = levels[pixels[i + 2]];
        }
    }
};
}

void VideoPlayer::start(const std::string &url)
{
    if (worker.joinable() || stopping)
        return;
    if (statsEpoch == 0)
        setStatsEnabled(runtimeStatsEnabled());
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

void VideoPlayer::setPreviewVisible(bool visible)
{
    const unsigned hidden = !visible;
    if ((previewEpoch.load() & 1u) == hidden)
        return;
    std::lock_guard<std::mutex> lock(mutex);
    if ((previewEpoch.load() & 1u) != hidden)
    {
        ++previewEpoch;
        pending = false;
        frameMs = continuousSinceMs = pendingSinceUs = 0;
    }
}

void VideoPlayer::setPreviewTone(unsigned brightness, unsigned contrast)
{
    const unsigned tone = std::min(100u, brightness) | (std::min(100u, contrast) << 8);
    previewTone.store(tone, std::memory_order_relaxed);
}

void VideoPlayer::setPreviewQuality(const PreviewQuality &quality)
{
    const unsigned code = quality.pack();
    if (previewQuality.load() == code)
        return;
    std::lock_guard<std::mutex> lock(mutex);
    if (previewQuality.exchange(code) != code)
    {
        // A complete off/on switch can happen between decoder reads.
        // Invalidate the old filter history without toggling visibility.
        previewEpoch += 2;
        pending = false;
        pendingSinceUs = 0;
    }
}

void VideoPlayer::setStatsEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (statsEpoch && counters.enabled == enabled)
        return;
    if (enabled)
        counters = {};
    counters.enabled = enabled;
    pendingSinceUs = 0;
    // A read already in progress belongs to the previous measurement window.
    statsEpoch = (statsEpoch.load() & ~1u) + 2u + unsigned(enabled);
}

VideoStats VideoPlayer::stats()
{
    std::lock_guard<std::mutex> lock(mutex);
    return counters;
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
        if (pendingSinceUs)
        {
            const uint64_t age = av_gettime_relative() - pendingSinceUs;
            ++counters.delivered;
            counters.deliveryUs += age;
            counters.maxDeliveryUs = std::max(counters.maxDeliveryUs, age);
            pendingSinceUs = 0;
        }
    }
    RecordState stoppingError;
    StorageInfo storage{};
    bool timelineError = false;
    const auto recording = recorder.poll(&stoppingError, &storage, &timelineError);
    return {session, recording, pixels, frameMs, continuousSinceMs, stoppingError, storage, timelineError,
            link.load(std::memory_order_relaxed)};
}

bool VideoPlayer::startRecording(const CaptureTarget &base, bool logTemperature)
{
    std::lock_guard<std::mutex> lock(mutex);
    return !stopping && session && monotonicMs() - lastDecodedMs < PreviewTimeoutMs &&
           recorder.requestStart(base, logTemperature ? session : 0);
}

void VideoPlayer::stopRecording()
{
    // No dependency on a future network packet to close an active recording.
    recorder.requestStop();
}

static uint64_t average(uint64_t total, uint64_t count)
{
    return count ? total / count : 0;
}

void VideoPlayer::run(const std::string &url)
{
    VideoCodec codec(stopping);
    const char *cedar = std::getenv("LITHERMAL_CEDAR_MJPEG");
    const auto mode = cedar && cedar[0] == '1' && !cedar[1] ?
                      VideoCodec::Input::Cedar : VideoCodec::Input::Live;
    PreviewTone tone;
    const uint64_t start = monotonicMs();
    const bool logStats = runtimeStatsEnabled();
    bool linkReady = false, seenLink = false;
    int retryMs = 500;
    unsigned attempts = 0;
    while (!stopping)
    {
        const uint64_t attempt = monotonicMs();
        const bool cameraReady = cameraUtils.checkCameraConnection() && cameraUtils.setCameraIP();
        if (cameraReady && !linkReady)
            startupMark(StartupStage::UsbReady, monotonicMs());
        if (cameraReady != linkReady)
            traceEvent(cameraReady ? "usb0 configured" : "usb0 unavailable");
        linkReady = cameraReady;
        seenLink |= cameraReady;
        const auto connecting = cameraReady ? VideoLink::OpeningStream : VideoLink::WaitingForUsb;
        link.store(connecting, std::memory_order_relaxed);
        if (cameraReady && codec.open(url.c_str(), mode))
        {
            link.store(VideoLink::StreamOpen, std::memory_order_relaxed);
            startupMark(StartupStage::StreamReady, monotonicMs());
            PreviewBudget budget;
            uint64_t lastLog = monotonicMs();
            bool first = true;
            unsigned previousEpoch = statsEpoch;
            VideoStats previous = stats();
            while (!stopping)
            {
                const uint64_t beforeRead = monotonicMs();
                const unsigned window = statsEpoch;
                const bool timed = window & 1u;
                uint64_t decodeUs = 0;
                if (!codec.readFrame(timed ? &decodeUs : nullptr))
                    break;
                const unsigned view = previewEpoch;
                const bool visible = !(view & 1u);
                const uint64_t received = monotonicMs();
                const unsigned stream = usb::feed.current();
                const auto source = usb::Feed::source(stream);
                const bool convert = visible || source == device::UsbMode::Enhanced;
                if (source == device::UsbMode::Module)
                {
                    // Reuse the decoder's private write slot before applying
                    // any local filters if compressed passthrough is unsuitable.
                    const auto *packet = codec.moduleJpeg();
                    if (packet && codec.packetBytes() <= 256*1024 && !usb::feed.needsPixels(stream))
                        usb::feed.publish(stream, packet, codec.packetBytes(), received, true);
                    else if (codec.modulePixels(buffers[writing], sizeof(buffers[writing])))
                        usb::feed.publish(stream, buffers[writing], PreviewBytes, received);
                }
                if (first)
                    startupMark(StartupStage::Decoded, received);
                const unsigned quality = previewQuality.load();
                const bool timeConversion = timed || (convert && PreviewQuality::unpack(quality).superResolution);
                const uint64_t decodedAt = timeConversion ? av_gettime_relative() : 0;
                if (convert)
                {
                    if (!codec.convert(buffers[writing], sizeof(buffers[writing]), quality, received, view,
                                       budget.allow(received, view)))
                        break;
                    tone.apply(buffers[writing], previewTone.load(std::memory_order_relaxed));
                    if (source == device::UsbMode::Enhanced)
                        usb::feed.publish(stream, buffers[writing], PreviewBytes, received);
                }
                const uint64_t convertUs = timeConversion && convert ? av_gettime_relative() - decodedAt : 0;
                if (convert)
                    budget.account(received, convertUs, codec.fusion());
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    const bool measure = timed && window == statsEpoch;
                    if (!session)
                    {
                        if (measure && generation)
                            ++counters.reconnects;
                        if (++generation == 0)
                            ++generation;
                        session = generation;
                    }
                    lastDecodedMs = received;
                    if (measure)
                    {
                        ++counters.decoded;
                        counters.cedarDecoded += codec.path() == VideoCodec::Path::Cedar;
                        counters.cedarFallback += codec.path() == VideoCodec::Path::Fallback;
                        counters.reused += codec.path() == VideoCodec::Path::Reused;
                        counters.decodeUs += decodeUs;
                        counters.maxDecodeUs = std::max(counters.maxDecodeUs, decodeUs);
                        if (convert)
                        {
                            ++counters.converted;
                            counters.convertUs += convertUs;
                            counters.maxConvertUs = std::max(counters.maxConvertUs, convertUs);
                            counters.srMerged += codec.fusion() == PreviewFusion::Merged;
                            counters.srRejected += codec.fusion() == PreviewFusion::Rejected;
                            counters.srSkipped += codec.fusion() == PreviewFusion::Skipped;
                        }
                        else
                            ++counters.skipped;
                    }
                    if (visible && view == previewEpoch)
                    {
                        if (!frameMs || received - frameMs >= PreviewTimeoutMs)
                            continuousSinceMs = received;
                        frameMs = received;
                        if (pendingSinceUs)
                            ++counters.replaced;
                        pendingSinceUs = measure ? decodedAt : 0;
                        std::swap(writing, ready);
                        pending = true;
                    }
                }
                recorder.submit(codec, received);
                retryMs = 500;
                attempts = 0;
                if (first)
                {
                    fprintf(stderr, "Video %u: first frame after %llu ms (attempt %llu ms)\n",
                            generation, static_cast<unsigned long long>(received - start),
                            static_cast<unsigned long long>(received - attempt));
                    first = false;
                }
                if (logStats && timed && received - lastLog >= 5000)
                {
                    const auto now = stats();
                    if (now.enabled && window == previousEpoch && window == statsEpoch)
                    {
                        const auto decoded = now.decoded - previous.decoded;
                        const auto converted = now.converted - previous.converted;
                        const auto delivered = now.delivered - previous.delivered;
                        fprintf(stderr, "Video %u: %" PRIu64 " decoded, %" PRIu64 " converted, "
                                "%" PRIu64 " hidden, %" PRIu64 " delivered, %" PRIu64 " unshown "
                                "in %" PRIu64 " ms, mean decode/convert/decode-to-UI %" PRIu64
                                "/%" PRIu64 "/%" PRIu64 " us\n", generation, decoded, converted,
                                now.skipped - previous.skipped, delivered, now.replaced - previous.replaced,
                                received - lastLog, average(now.decodeUs - previous.decodeUs, decoded),
                                average(now.convertUs - previous.convertUs, converted),
                                average(now.deliveryUs - previous.deliveryUs, delivered));
                    }
                    previous = now;
                    previousEpoch = window;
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
            link.store(connecting, std::memory_order_relaxed);
            session = 0;
            lastDecodedMs = frameMs = continuousSinceMs = pendingSinceUs = 0;
            pending = false;
            if (!stopping)
                recorder.requestStop(true);
        }
        codec.closeInput();
        if (stopping)
            break;
        // Starting the worker before the display can outrun USB enumeration.
        // Only poll the local link more frequently during that first second.
        const bool booting = !seenLink && monotonicMs() - start < 1000;
        const int delay = booting ? 100 : retryMs;
        if (++attempts <= 3 || attempts % 30 == 0)
            fprintf(stderr, "Video unavailable, retrying in %d ms\n", delay);
        for (int ms = 0; !stopping && ms < delay; ms += 25)
            usleep(25000);
        if (!booting)
            retryMs = std::min(2000, retryMs * 2);
    }
}
