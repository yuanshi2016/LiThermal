// Run the production USB thread, UVC ioctls, frame converters and tty code
// with a synthetic UDC and a private pseudo-terminal. No configfs access.
#include "usbCamera.h"
#include "usbFeed.h"
#include "usbGadget.h"
#include "usbGuard.h"
#include "usbVideoDriver.h"
#include "cameraWorker.h"
#include "thermalMap.h"
#include "utils/checksum.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <unistd.h>

using device::UsbMode;
using device::UsbState;
static std::atomic<bool> bound{false}, failSetup{false}, failRestore{false}, haveGuard{false}, loseGuard{false};
static std::atomic<unsigned> reads{0}, cancelled{0};
static std::atomic<bool> stalled{false};
static int master;
static std::string terminal;
static std::string raw(thermal::RawBytes, 0);

CameraWorker cameraWorker;

uint64_t monotonicMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool CameraWorker::requestPlane() { ++reads; return true; }
void CameraWorker::cancelPlane() { ++cancelled; }
bool CameraWorker::takePlane(std::string &bytes, uint64_t &when)
{
    if (stalled)
        return false;
    bytes = raw;
    when = monotonicMs();
    return true;
}

namespace usb
{
bool Guard::start() { assert(!haveGuard); haveGuard = true; return true; }
bool Guard::alive() const { return haveGuard && !loseGuard; }
bool Guard::finish(bool ok)
{
    if (haveGuard)
        assert(ok && !bound);
    haveGuard = false;
    return ok;
}
Gadget::~Gadget() { assert(!bound); }
bool Gadget::prepare(bool temperatures)
{
    assert(haveGuard && !bound);
    video_ = "mock";
    serial_ = temperatures ? terminal : "";
    return !failSetup;
}
bool Gadget::connect() { assert(haveGuard); return connected_ = bound = true; }
bool Gadget::restore()
{
    if (failRestore)
        return false;
    connected_ = bound = false;
    return true;
}
}

template<typename Predicate>
static void until(Predicate predicate)
{
    const uint64_t start = monotonicMs();
    while (!predicate())
    {
        assert(monotonicMs() - start < 7000);
        usleep(1000);
    }
}

enum Host { None, Attach, Play, Restart, Remove, Fatal };
struct HostDriver final : Fake
{
    std::atomic<Host> command{None};
    std::atomic<unsigned> black{0}, images{0}, jpegs{0}, order{0};
    std::atomic<bool> hold{false};
    Bytes original;
    std::atomic<unsigned> matched{0};

    int wait(int fd, short events, int timeout) override
    {
        switch (command.exchange(None))
        {
        case Attach: event(Connect); break;
        case Play: set(UVC_VS_COMMIT_CONTROL, 2, 400000); event(On); break;
        case Restart: event(Off); event(On); break;
        case Remove: event(Disconnect); break;
        case Fatal: return failure(EIO);
        default: break;
        }
        if (this->events.empty() && (done.empty() || hold))
            usleep(timeout * 1000);
        int result = Fake::wait(fd, events, timeout);
        return hold ? result & ~POLLOUT : result;
    }

    int control(int fd, unsigned long cmd, void *arg) override
    {
        const int rc = Fake::control(fd, cmd, arg);
        if (!rc && cmd == VIDIOC_QBUF)
        {
            auto &m = memory[lastIndex];
            if (bytes == Jpeg)
            {
                assert(lastSize >= 4 && m[0] == 255 && m[1] == 216 && m[lastSize-2] == 255 && m[lastSize-1] == 217);
                if (lastSize == original.size() && !std::memcmp(m.data(), original.data(), lastSize))
                    ++matched;
                ++jpegs;
            }
            else
            {
                assert(lastSize == Raw);
                if (m[0] == 16)
                {
                    assert(m[1] == 128 && m[2] == 16 && m[3] == 128);
                    ++black;
                }
                else
                    ++images;
            }
            ++order;
            done.push_back(lastIndex);
        }
        return rc;
    }
};

static void request(unsigned id)
{
    const char header[] = {'?', 'L', 'L', 'T'};
    const char tail[] = {'Q', '1', char(id), 0, 10, 13};
    assert(write(master, header, sizeof(header)) == sizeof(header));
    usleep(30000);
    assert(write(master, tail, sizeof(tail)) == sizeof(tail));
}

static void response(unsigned id, unsigned status)
{
    Bytes wire(32 + (status ? 0 : thermal::RawBytes));
    size_t received = 0;
    until([&] {
        auto n = read(master, wire.data()+received, wire.size()-received);
        if (n > 0)
            received += size_t(n);
        else
            assert(n < 0 && (errno == EAGAIN || errno == EINTR));
        return received == wire.size();
    });
    auto *p = wire.data();
    assert(!std::memcmp(p, "LTR1", 4) && number(p+4) == id + 0x0d0a0000);
    assert(number(p+8) == status && number(p+24) == wire.size()-32);
    assert(word(p+20) == (status ? 0 : 160) && word(p+22) == (status ? 0 : 120));
    assert(number(p+wire.size()-4) == checksum::crc32(p, wire.size()-4));
    if (!status)
        assert(!std::memcmp(p+28, raw.data(), raw.size()));
}

int main()
{
    char path[] = "/tmp/lithermal-usb-XXXXXX";
    assert(mkdtemp(path) && chdir(path) == 0);
    for (size_t i = 0; i < raw.size(); i += 4)
    {
        const float value = 30 + float(i % 53)/4;
        std::memcpy(&raw[i], &value, 4);
    }
    master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    assert(master >= 0 && !grantpt(master) && !unlockpt(master));
    terminal = ptsname(master);
    HostDriver host;
    std::ifstream input(TEST_FIXTURES "/yuv420.jpg", std::ios::binary);
    host.original.assign(std::istreambuf_iterator<char>(input), {});
    assert(!host.original.empty());
    usb::Camera sender(&host);
    auto state = [&] { return sender.status().state; };
    auto waitFor = [&](UsbState wanted) { until([&] { return state() == wanted; }); };

    assert(!sender.request({UsbMode::Module, false}));
    assert(!sender.request({UsbMode::Mtp, true}));
    std::ofstream("version") << "generic\n";
    assert(!sender.request({UsbMode::Screen, false}));
    std::ofstream("version") << "lithermal-5\n";
    assert(state() == UsbState::Unsupported && !bound && !haveGuard);
    failSetup = true;
    assert(sender.request({UsbMode::Enhanced, true}));
    waitFor(UsbState::Failed);
    assert(!bound && !haveGuard);
    failSetup = false;

    assert(sender.request({UsbMode::Enhanced, true}));
    waitFor(UsbState::Waiting);
    assert(!usb::feed.current() && bound && haveGuard);
    host.command = Attach;
    waitFor(UsbState::Connected);
    host.command = Play;
    waitFor(UsbState::Streaming);
    until([&] { return host.black.load(); });
    const unsigned id = usb::feed.current();
    assert(usb::Feed::source(id) == UsbMode::Enhanced && !reads);
    Bytes pixels(usb::Feed::Bytes, 150);
    auto submit = [&] { return usb::feed.publish(id, pixels.data(), pixels.size(), monotonicMs()); };
    until(submit);
    until([&] { return host.images.load(); });
    unsigned count = host.black;
    until([&] { return host.black > count; }); // last video sample must expire
    request(5);
    response(5, 0);
    request(6);
    response(6, 1);
    assert(reads == 1 && !cancelled);
    until([&] { return sender.status().fps10 > 0; });
    host.hold = true;
    const unsigned start = host.order;
    for (unsigned i = 0; i < 150; ++i)
    {
        pixels[0] = uint8_t(i);
        submit();
        usleep(1500);
    }
    assert(host.order <= start+4);
    host.hold = false;
    until([&] { return host.order > start+4; });
    stalled = true;
    usleep(400000);
    request(7);
    response(7, 2);
    const uint64_t retry = monotonicMs()+550;
    assert(cancelled == 1);

    host.command = Restart;
    until([&] { return usb::feed.current() && usb::feed.current() != id; });
    assert(!submit());
    host.command = Remove;
    waitFor(UsbState::Waiting);
    assert(!usb::feed.current());
    host.command = Attach;
    waitFor(UsbState::Connected);
    host.command = Play;
    waitFor(UsbState::Streaming);
    while (monotonicMs() < retry) usleep(5000); // 1 Hz even across host reopens
    request(8);
    until([&] { return reads == 3; });
    host.command = Remove;
    waitFor(UsbState::Waiting);
    assert(cancelled == 2 && bound);
    puts("PASS video flow, backpressure, RAW over PTY, rate limit, timeout, stream replacement and unplug");

    assert(sender.request({UsbMode::Screen, false}));
    waitFor(UsbState::Waiting);
    host.command = Attach;
    waitFor(UsbState::Connected);
    host.command = Play;
    waitFor(UsbState::Streaming);
    usb::Screen screen;
    const auto token = usb::feed.current();
    assert(screen.update(token, false, monotonicMs()));
    count = host.images;
    screen.flush(0, 0, 320, 240, pixels.data(), true, monotonicMs());
    until([&] { screen.update(token, false, monotonicMs()); return host.images > count; });
    count = host.black;
    screen.update(token, true, monotonicMs());
    until([&] { screen.update(token, true, monotonicMs()); return host.black > count; });
    // Repaint must be complete after waking. A partial rect cannot expose old pixels.
    assert(screen.update(token, false, monotonicMs()));
    count = host.images;
    screen.flush(0, 0, 2, 2, pixels.data(), true, monotonicMs());
    usleep(140000);
    assert(host.images == count);
    host.command = Fatal;
    waitFor(UsbState::Failed);
    assert(!bound && !haveGuard && !usb::feed.current());

    assert(sender.request({UsbMode::Module, false}));
    waitFor(UsbState::Waiting);
    host.command = Attach;
    waitFor(UsbState::Connected);
    host.command = Restart;
    waitFor(UsbState::Streaming);
    until([&] { return host.jpegs.load(); });
    assert(sender.status().blank);
    const unsigned module = usb::feed.current();
    until([&] { return usb::feed.publish(module, host.original.data(), host.original.size(), monotonicMs(), true); });
    until([&] { return host.matched && !sender.status().blank; });
    const uint8_t damaged[] = {0xff, 0xd8, 0xff, 0xd9};
    until([&] { return usb::feed.publish(module, damaged, sizeof(damaged), monotonicMs(), true); });
    until([&] { return usb::feed.needsPixels(module) && sender.status().blank; });
    assert(!usb::feed.publish(module, damaged, sizeof(damaged), monotonicMs(), true));
    until([&] { return usb::feed.publish(module, pixels.data(), pixels.size(), monotonicMs()); });
    until([&] { return !sender.status().blank; });
    puts("PASS genuine MJPEG reaches host, incompatible packets request unfiltered pixels");
    failRestore = true;
    assert(sender.request({}));
    waitFor(UsbState::RestoreFailed);
    assert(!sender.request({UsbMode::Enhanced, true}) && haveGuard && bound);
    failRestore = false;
    assert(sender.request({}));
    waitFor(UsbState::Mtp);
    assert(!bound && !haveGuard);
    assert(sender.request({UsbMode::Enhanced, false}));
    waitFor(UsbState::Waiting);
    loseGuard = true;
    waitFor(UsbState::Failed);
    assert(!bound && !haveGuard);
    loseGuard = false;
    assert(sender.request({UsbMode::Enhanced, false}));
    waitFor(UsbState::Waiting);
    assert(sender.stop() && !bound && !haveGuard && !usb::feed.current());
    assert(!sender.request({UsbMode::Module, false}));
    assert(close(master) == 0 && !unlink("version") && !chdir("/") && !rmdir(path));
    puts("PASS blanking, device failure, restore retries, loss of watchdog and controlled shutdown");
}
