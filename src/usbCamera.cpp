#include "usbCamera.h"
#include "usbFeed.h"
#include "usbFrames.h"
#include "usbGadget.h"
#include "usbGuard.h"
#include "usbTemperature.h"
#include "uvcOutput.h"
#include "cameraWorker.h"
#include "videoPlayer.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <system_error>
#include <unistd.h>

#ifndef LITHERMAL_USB_VERSION
#define LITHERMAL_USB_VERSION "/sys/module/usb_f_uvc/version"
#endif

namespace usb
{
using device::UsbMode;
using device::UsbRequest;
using device::UsbState;
using device::UsbStatus;
Camera camera;

namespace
{
bool supported()
{
    // The stock UDC needs the adapted IN completion path. Do not start
    // a generic Linux 5.4 UVC function even if configfs exposes one.
    const int fd = ::open(LITHERMAL_USB_VERSION, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;
    char bytes[32];
    const auto n = ::read(fd, bytes, sizeof(bytes));
    ::close(fd);
    constexpr char version[] = "lithermal-5\n";
    return n == sizeof(version)-1 && !std::memcmp(bytes, version, sizeof(version)-1);
}

struct FeedCleanup
{
    ~FeedCleanup() { feed.stop(); }
};
}

UsbStatus Camera::status()
{
    static const bool available = supported();
    std::lock_guard<std::mutex> lock(mutex);
    if (!available && actual.state == UsbState::Mtp)
        actual.state = UsbState::Unsupported;
    return actual;
}

bool Camera::request(UsbRequest next)
{
    if (unsigned(next.mode) > unsigned(UsbMode::Screen) || (next.mode == UsbMode::Mtp && next.temperature))
        return false;
    std::lock_guard<std::mutex> lock(mutex);
    if (quit || changing || actual.state == UsbState::Switching ||
        (actual.state == UsbState::RestoreFailed && next.mode != UsbMode::Mtp))
        return false;
    if (next.mode != UsbMode::Mtp && actual.mode == UsbMode::Mtp && !supported())
    {
        actual.state = UsbState::Unsupported;
        return false;
    }
    if (!worker.joinable())
    {
        try { worker = std::thread(&Camera::run, this); }
        catch (const std::system_error &) { actual.state = UsbState::Failed; return false; }
        catch (const std::bad_alloc &) { actual.state = UsbState::Failed; return false; }
    }
    target = next;
    actual.state = UsbState::Switching;
    changing = true;
    wake.notify_one();
    return true;
}

bool Camera::stop()
{
    if (!worker.joinable())
        return true;
    {
        std::lock_guard<std::mutex> lock(mutex);
        quit = true;
        changing = true;
        wake.notify_one();
    }
    worker.join();
    return actual.state != UsbState::RestoreFailed;
}

void Camera::report(UsbStatus value)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!changing)
        actual = value;
}

bool Camera::serve(Guard &guard, Gadget &gadget, UsbRequest selected)
{
    // Destroy the UVC fd first. The host disconnect wakes a stalled ttyGS
    // writer on Tina, where closing an attached serial port can otherwise wait.
    TemperaturePort serial(cameraWorker);
    UvcOutput video(driver);
    Frames converter;
    FeedCleanup cleanup;
    Feed::Frame frame;
    std::vector<uint8_t> out;
    if (!video.open(gadget.videoNode()))
        return false;
    unsigned generation = 0, submitted = 0;
    uint64_t due = 0, window = 0;
    bool opened = false;
    int fps = -1, brightness = 0;
    const bool screen = selected.mode == UsbMode::Screen;
    while (!changing)
    {
        const uint64_t before = monotonicMs() * 10000;
        const int timeout = !video.streaming() ? 25 : !video.ready() ? 5 :
            int(due <= before ? 0 : std::min<uint64_t>(8, (due-before+9999)/10000));
        if (!guard.alive() || !video.poll(timeout))
            return false;
        if (changing)
            break;
        const uint64_t now = monotonicMs();
        if (!video.streaming() || video.generation() != generation)
        {
            if (opened)
            {
                // A host may abandon an in-flight temperature transfer.
                // On a stalled ttyGS disconnect USB first via RAII.
                if (!serial.drained())
                    return false;
                serial.close();
                opened = false;
            }
            if (feed.current())
                feed.stop();
            fps = -1;
            submitted = 0;
            window = now;
            if (!video.streaming())
            {
                report({selected.mode, video.connected() ? UsbState::Connected : UsbState::Waiting,
                        selected.temperature});
                continue;
            }
            generation = video.generation();
            if (selected.temperature)
            {
                if (!serial.open(gadget.serialNode()))
                    return false;
                opened = true;
            }
            if (!feed.start(selected.mode, frame))
                return false;
            due = now * 10000;
            out.clear();
        }
        if (opened && !serial.poll(now))
        {
            // A cable removal can hang up ttyGS just before DISCONNECT
            // reaches V4L2. Give the control queue one turn to catch up.
            if (!video.poll(25) || (video.streaming() && video.generation() == generation))
                return false;
            continue;
        }
        if (now - window >= 1000)
        {
            fps = int((submitted*10000u + (now-window)/2) / (now-window));
            submitted = 0;
            window = now;
        }
        report({selected.mode, UsbState::Streaming, selected.temperature, fps, frame.data.empty()});
        if (now * 10000 < due || !video.ready())
            continue;

        bool refresh = feed.take(frame);
        if (!screen && !frame.data.empty() && now >= frame.received && now-frame.received >= PreviewTimeoutMs)
        {
            frame.data.clear();
            refresh = true;
        }
        if (refresh || out.empty() || brightness != video.brightness())
        {
            brightness = video.brightness();
            const bool jpeg = video.format() == Wire::Mjpeg;
            if (!converter.render(frame.data.empty() ? nullptr : frame.data.data(), frame.data.size(),
                                  frame.jpeg, jpeg, brightness, out))
            {
                if (frame.jpeg)
                    feed.requirePixels();
                frame.data.clear();
                if (!converter.render(nullptr, 0, false, jpeg, 0, out))
                    return false;
            }
        }
        if (!changing && video.submit(out.data(), out.size()))
            ++submitted;
        // Keep 100 ns precision for 15 Hz. Never burst to repay a backlog.
        due += video.interval100ns();
        const auto after = monotonicMs() * 10000;
        if (due <= after)
            due = after + video.interval100ns();
    }
    return true;
}

void Camera::run()
{
    Guard guard;
    Gadget gadget;
    bool owned = false;
    UsbRequest selected{};
    auto restore = [&]() {
        if (!owned)
            return true;
        try
        {
            if (!gadget.restore())
            {
                std::fprintf(stderr, "USB restore: %s\n", gadget.error());
                return false;
            }
        }
        catch (const std::bad_alloc &) { return false; }
        guard.finish(true);
        owned = false;
        return true;
    };
    for (;;)
    {
        UsbRequest request;
        {
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait(lock, [&] { return changing.load(); });
            if (quit)
                break;
            request = target;
            changing = false;
        }
        if (!restore())
        {
            report({selected.mode, UsbState::RestoreFailed, selected.temperature});
            continue;
        }
        if (request.mode == UsbMode::Mtp)
        {
            report({});
            continue;
        }
        selected = request;
        if (!supported())
        {
            report({UsbMode::Mtp, UsbState::Unsupported});
            continue;
        }
        bool ok = false;
        try
        {
            owned = guard.start();
            if (owned && gadget.prepare(selected.temperature) && guard.alive() && gadget.connect())
                ok = serve(guard, gadget, selected);
            if (!ok)
                std::fprintf(stderr, "USB camera unavailable: %s\n", owned ? gadget.error() : "guard");
        }
        catch (const std::bad_alloc &) { std::fprintf(stderr, "USB camera: low memory\n"); }

        if (!ok)
            report({selected.mode, UsbState::Switching, selected.temperature});
        if (!restore())
            report({selected.mode, UsbState::RestoreFailed, selected.temperature});
        else if (!ok)
            report({UsbMode::Mtp, UsbState::Failed});
    }
    const bool restored = restore() || guard.finish(false);
    std::lock_guard<std::mutex> lock(mutex);
    actual = restored ? UsbStatus{} : UsbStatus{selected.mode, UsbState::RestoreFailed, selected.temperature};
}
}
