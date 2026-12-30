// Real MJPEG decoder/recorder with a synthetic source. The independent
// decoder produces the reference pixels on both host and ARM FFmpeg builds.
#include "cameraUtils.h"
#include "videoPlayer.h"
#include "usbFeed.h"
#include <algorithm>
#include <cassert>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <unistd.h>
#include <vector>
#define TJE_IMPLEMENTATION
#include "utils/tiny_jpeg.h"

CameraUtils cameraUtils;
bool CameraUtils::checkCameraConnection() { return true; }
bool CameraUtils::setCameraIP() { return true; }

using Pixels = std::vector<uint8_t>;

static std::string bytes(const char *path)
{
    std::ifstream stream(path, std::ios::binary);
    assert(stream.good());
    return std::string(std::istreambuf_iterator<char>(stream), {});
}

static std::string makeInput()
{
    Pixels rgb(PreviewBytes);
    for (int y = 0; y < PreviewHeight; ++y)
        for (int x = 0; x < PreviewWidth; ++x)
        {
            auto *pixel = &rgb[(y * PreviewWidth + x) * 4];
            pixel[0] = x;
            pixel[1] = y;
            pixel[2] = 255 - x;
            pixel[3] = 255;
        }
    assert(tje_encode_to_file("seed.jpeg", PreviewWidth, PreviewHeight, 4, rgb.data()));
    const auto jpeg = bytes("seed.jpeg");
    assert(!jpeg.empty());
    std::ofstream stream("tone.mjpeg", std::ios::binary);
    for (int i = 0; i < 240; ++i)
        stream.write(jpeg.data(), jpeg.size());
    stream.close();
    assert(stream.good());
    return jpeg;
}

static Pixels original(PreviewQuality quality = {})
{
    std::atomic<bool> stop{false};
    VideoCodec decoder(stop);
    Pixels frame(PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE);
    assert(decoder.open("tone.mjpeg") && decoder.readFrame());
    assert(decoder.convert(frame.data(), frame.size(), quality.pack()));
    frame.resize(PreviewBytes);
    return frame;
}

static Pixels expected(Pixels frame, int brightness, int contrast)
{
    for (int i = 0; i < PreviewBytes; ++i)
    {
        if (i % 4 == 3)
            continue;
        const double level = ((frame[i] - 127.5) * 2 * contrast + brightness * 255) / 100.0;
        frame[i] = std::max(0L, std::min(255L, std::lround(level)));
    }
    return frame;
}

template <typename F>
static void waitFor(F predicate)
{
    const auto deadline = monotonicMs() + 5000;
    while (!predicate())
    {
        assert(monotonicMs() < deadline);
        usleep(2000);
    }
}

static bool matches(const uint8_t *frame, const Pixels &wanted)
{
    return frame && !std::memcmp(frame, wanted.data(), PreviewBytes);
}

static const uint8_t *waitFrame(const Pixels &wanted)
{
    const uint8_t *frame = nullptr;
    waitFor([&] {
        frame = videoPlayer.poll().newFrame;
        return matches(frame, wanted);
    });
    return frame;
}

int main()
{
    av_log_set_level(AV_LOG_ERROR);
    char temp[] = "/tmp/preview-tone-XXXXXX";
    assert(mkdtemp(temp) && chdir(temp) == 0);
    const auto jpeg = makeInput();
    const auto raw = original();
    const PreviewQuality quality{2,3,2,2,3,1};
    const auto enhanced = original(quality);
    assert(enhanced != raw);
    videoPlayer.setStatsEnabled(true);
    videoPlayer.start("tone.mjpeg");
    const auto *front = waitFrame(raw);
    videoPlayer.setPreviewTone(50, 0);
    usleep(30000);
    assert(matches(front, raw)); // A setter cannot mutate the displayed slot.
    waitFrame(expected(raw, 50, 0));
    videoPlayer.setPreviewTone(70, 50);
    waitFrame(expected(raw, 70, 50));
    videoPlayer.setPreviewTone(UINT_MAX, UINT_MAX);
    waitFrame(expected(raw, 100, 100));
    videoPlayer.setPreviewTone(0, 0);
    waitFrame(expected(raw, 0, 0));
    videoPlayer.setPreviewTone(50, 50);
    waitFrame(raw);
    puts("PASS neutral, clamp, color levels, alpha and immutable front buffer");

    const auto dark = expected(raw, 25, 0);
    const auto bright = expected(raw, 75, 100);
    videoPlayer.setPreviewVisible(false);
    videoPlayer.setPreviewTone(25, 0);
    assert(!videoPlayer.poll().newFrame);
    videoPlayer.setPreviewVisible(true);
    waitFrame(dark);
    assert(videoPlayer.startRecording("clip"));
    waitFor([] { return videoPlayer.poll().recording == RecordState::Recording; });
    const auto *displayed = waitFrame(dark);
    videoPlayer.setPreviewTone(50, 50);
    videoPlayer.setPreviewQuality(quality);
    assert(matches(displayed, dark));
    waitFrame(enhanced);
    const auto stats = videoPlayer.stats();
    assert(stats.srSkipped && !stats.srRejected && !stats.srMerged);
    videoPlayer.setPreviewVisible(false);
    usb::Feed::Frame frame;
    const auto old = usb::feed.start(device::UsbMode::Module, frame);
    waitFor([&] { return usb::feed.take(frame); });
    assert(frame.received && frame.jpeg && frame.data.size() == jpeg.size() && !memcmp(frame.data.data(), jpeg.data(), jpeg.size()));
    assert(!videoPlayer.poll().newFrame);
    usb::feed.requirePixels(); // module without self-contained MJPEG tables
    waitFor([&] { return usb::feed.take(frame) && !frame.jpeg && frame.data == raw; });
    assert(!videoPlayer.poll().newFrame);
    usb::feed.start(device::UsbMode::Enhanced, frame);
    assert(!usb::feed.publish(old, (const uint8_t *)jpeg.data(), jpeg.size(), monotonicMs(), true));
    waitFor([&] { return usb::feed.take(frame) && frame.data == enhanced; });
    assert(!videoPlayer.poll().newFrame);
    usb::feed.stop();
    puts("PASS both USB sources with a hidden local preview and a concurrent recording");
    videoPlayer.setPreviewQuality({});
    assert(!videoPlayer.poll().newFrame);
    videoPlayer.setPreviewVisible(true);
    waitFrame(raw);
    videoPlayer.setPreviewTone(75, 100);
    waitFrame(bright);
    waitFrame(bright);
    videoPlayer.stopRecording();
    waitFor([] { return videoPlayer.poll().recording == RecordState::Saved; });
    assert(bytes("clip.jpeg") == jpeg);
    const auto clip = bytes("clip.mjpeg");
    assert(clip.size() >= 2 * jpeg.size() && clip.size() % jpeg.size() == 0);
    for (size_t i = 0; i < clip.size(); i += jpeg.size())
        assert(clip.compare(i, jpeg.size(), jpeg) == 0);
    puts("PASS quality changes, SR counters, unchanged cover and every recorded MJPEG packet");

    std::atomic<bool> done{false};
    std::thread adjust([&] {
        while (!done)
        {
            videoPlayer.setPreviewTone(25, 0);
            usleep(350);
            videoPlayer.setPreviewTone(75, 100);
            usleep(350);
        }
    });
    for (int i = 0; i < 20; ++i)
    {
        const uint8_t *frame = nullptr;
        waitFor([&] { return (frame = videoPlayer.poll().newFrame) != nullptr; });
        assert(matches(frame, dark) || matches(frame, bright));
    }
    done = true;
    adjust.join();
    videoPlayer.setPreviewTone(50, 50);
    waitFrame(raw);
    assert(videoPlayer.stop());
    for (const char *path : {"seed.jpeg", "tone.mjpeg", "clip.jpeg", "clip.mjpeg"})
        assert(unlink(path) == 0);
    assert(chdir("/") == 0 && rmdir(temp) == 0);
    puts("PASS concurrent settings use one brightness/contrast pair per frame");
}
