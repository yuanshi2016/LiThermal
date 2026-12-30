// Linux UVC capture and gadget endpoints share an isolated ARM guest.
// FunctionFS owners provide interface descriptors only. The host drivers,
// gadget, UVC worker, watchdog, MMAP queues and ACM transfers are real.
// Neither the T113 controller nor the thermal sensor is emulated.
#include "usbGadget.h"
#include "usbFeed.h"
#include "usbCamera.h"
#include "usbGuard.h"
#include "usbFrames.h"
#include "cameraWorker.h"
#include "thermalMap.h"
#include "utils/checksum.h"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <linux/usb/functionfs.h>
#include <linux/videodev2.h>

void require(bool ok, const char *hint)
{
    if (!ok)
    {
        fprintf(stderr, "CHECK FAILED: %s (%s)\n", hint, strerror(errno));
        _exit(1);
    }
}
// Leave both FFS descriptors open until the original owner exits.
static void initffs(const char *path)
{
    int f = open(path, O_RDWR | O_CLOEXEC);
    require(f >= 0, path);
    struct descs
    {
        usb_functionfs_descs_head_v2 hdr;
        uint32_t n1, n2;
        usb_interface_descriptor fs, hs;
    } __attribute__((packed)) data = {};
    data.hdr.magic = FUNCTIONFS_DESCRIPTORS_MAGIC_V2;
    data.hdr.flags = FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC;
    data.hdr.length = sizeof(data);
    data.n1 = data.n2 = 1;
    data.fs.bLength = USB_DT_INTERFACE_SIZE;
    data.fs.bDescriptorType = USB_DT_INTERFACE;
    data.fs.bInterfaceClass = USB_CLASS_VENDOR_SPEC;
    data.hs = data.fs;
    require(write(f, &data, sizeof(data)) == sizeof(data), "functionfs desc");
    uint32_t str[] = {FUNCTIONFS_STRINGS_MAGIC, 16, 0, 0};
    require(write(f, str, 16) == 16, "functionfs strings");
}

CameraWorker cameraWorker;
uint64_t monotonicMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
bool CameraWorker::requestPlane()
{
    return true;
}
void CameraWorker::cancelPlane() {}
static std::string raw(thermal::RawBytes, 0);
bool CameraWorker::takePlane(std::string &bytes, uint64_t &when)
{
    bytes = raw;
    when = monotonicMs();
    return true;
}
using device::UsbMode;
using device::UsbState;

void waitStatus(UsbState state)
{
    for (int i = 0; i < 400; ++i)
    {
        auto now = usb::camera.status();
        if (now.state == state)
            return;
        if (now.state == UsbState::Failed || now.state == UsbState::Unsupported ||
            now.state == UsbState::RestoreFailed)
            break;
        usleep(20000);
    }
    printf("USB state %d wanted %d\n", int(usb::camera.status().state), int(state));
    require(false, "USB state");
}
static int rawPort(bool partial)
{
    int fd = open("/dev/ttyACM0", O_RDWR | O_NOCTTY | O_NONBLOCK);
    require(fd >= 0, "ACM");
    int dtr = TIOCM_DTR;
    require(ioctl(fd, TIOCMBIC, &dtr) == 0 && ioctl(fd, TIOCMBIS, &dtr) == 0, "DTR");
    termios t{};
    require(tcgetattr(fd, &t) == 0, "tcgetattr");
    cfmakeraw(&t);
    t.c_cflag |= CLOCAL | CREAD;
    require(tcsetattr(fd, TCSANOW, &t) == 0, "tcsetattr");
    uint8_t query[8] = {'L', 'T', 'Q', '1', 9, 1, 10, 13};
    require(write(fd, query, sizeof(query)) == 8, "query");
    std::vector<uint8_t> response(32 + thermal::RawBytes);
    size_t used = 0;
    const size_t wanted = partial ? 28 : response.size();
    while (used < wanted)
    {
        pollfd p{fd, POLLIN, 0};
        require(poll(&p, 1, 3000) > 0, "read RAW");
        int n = read(fd, response.data() + used, wanted - used);
        require(n > 0, "ACM read");
        used += n;
    }
    if (partial)
    {
        require(!memcmp("LTR1", response.data(), 4) && !response[8] &&
                    !memcmp(query + 4, response.data() + 4, 4),
                "temperature request accepted");
        return fd; // leave the entire plane unread
    }
    uint32_t crc = checksum::crc32(response.data(), response.size() - 4);
    require(!memcmp("LTR1", response.data(), 4) && !memcmp(query + 4, response.data() + 4, 4) &&
                !memcmp(response.data() + 28, raw.data(), raw.size()) &&
                !memcmp(&crc, response.data() + 28 + raw.size(), 4),
            "verified plane");
    printf("VM PASS ACM full RAW and CRC %zu bytes\n", used);
    require(ioctl(fd, TIOCMBIC, &dtr) == 0, "drop DTR");
    close(fd);
    return -1;
}
static void capture(bool jpeg, bool serial, unsigned fps, int level, bool abrupt = false)
{
    int fd = -1;
    for (int i = 0; i < 250 && fd < 0; ++i)
    {
        fd = open("/dev/video1", O_RDWR | O_NONBLOCK);
        if (fd < 0)
            usleep(20000);
    }
    require(fd >= 0, "capture /dev/video1");
    v4l2_capability caps{};
    require(ioctl(fd, VIDIOC_QUERYCAP, &caps) == 0 && !strcmp((char *)caps.driver, "uvcvideo"), "uvcvideo");
    printf("host device %s: %s\n", caps.driver, caps.card);
    v4l2_format f{};
    f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    f.fmt.pix.width = 320;
    f.fmt.pix.height = 240;
    auto code = jpeg ? V4L2_PIX_FMT_MJPEG : V4L2_PIX_FMT_YUYV;
    f.fmt.pix.pixelformat = code;
    require(ioctl(fd, VIDIOC_S_FMT, &f) == 0, "format");
    require(f.fmt.pix.width == 320 && f.fmt.pix.height == 240 && f.fmt.pix.pixelformat == code,
            "format mismatch");
    printf("chosen %.4s bytes %u\n", (char *)&code, f.fmt.pix.sizeimage);

    v4l2_streamparm p{};
    p.type = f.type;
    p.parm.capture.timeperframe.numerator = 1;
    p.parm.capture.timeperframe.denominator = fps;
    require(ioctl(fd, VIDIOC_S_PARM, &p) == 0, "timeperframe");
    const auto dt = p.parm.capture.timeperframe;
    printf("host requested %u fps, negotiated %u/%u s\n", fps, dt.numerator, dt.denominator);
    require(dt.numerator && (dt.denominator + dt.numerator / 2) / dt.numerator == fps, "frame interval");
    v4l2_control c{};
    c.id = V4L2_CID_BRIGHTNESS;
    c.value = level;
    require(ioctl(fd, VIDIOC_S_CTRL, &c) == 0, "set brightness");
    c.value = 0;
    require(ioctl(fd, VIDIOC_G_CTRL, &c) == 0 && c.value == level, "read brightness");
    v4l2_requestbuffers r{};
    r.type = f.type;
    r.count = 4;
    r.memory = V4L2_MEMORY_MMAP;
    require(ioctl(fd, VIDIOC_REQBUFS, &r) == 0 && r.count <= 4 && r.count >= 2, "host REQBUFS");
    void *memory[4]{};
    unsigned size[4]{};
    for (unsigned i = 0; i < r.count; ++i)
    {
        v4l2_buffer b{};
        b.type = f.type;
        b.memory = r.memory;
        b.index = i;
        require(ioctl(fd, VIDIOC_QUERYBUF, &b) == 0, "query buffers");
        size[i] = b.length;
        memory[i] = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        require(memory[i] != MAP_FAILED && ioctl(fd, VIDIOC_QBUF, &b) == 0, "queue buffers");
    }
    require(ioctl(fd, VIDIOC_STREAMON, &f.type) == 0, "host STREAMON");
    waitStatus(UsbState::Streaming);
    if (abrupt)
    {
        // Skip destructors with mappings, serial port and video stream live.
        usleep(120000);
        _exit(77);
    }
    std::vector<uint8_t> pixels(usb::Feed::Bytes), ref;
    for (size_t i = 0; i < pixels.size(); ++i)
        pixels[i] = uint8_t((i / 1280) * 2 + (i % 1280) / 6 + 30 * (i % 4));
    usb::Frames generator;
    require(generator.render(pixels.data(), pixels.size(), false, jpeg, level, ref), "reference");
    const auto token = usb::feed.current();
    const auto source = usb::Feed::source(token);
    const bool module = source == UsbMode::Module;
    require(!module || (jpeg && !level), "passthrough fixture");
    std::atomic<bool> done{false};
    std::thread live(
        [&]
        {
            usb::Screen screen;
            while (!done)
            {
                auto now = monotonicMs();
                if (source == UsbMode::Screen)
                {
                    screen.update(token, false, now);
                    screen.flush(0, 0, 320, 240, pixels.data(), true, now);
                }
                else if (module)
                    usb::feed.publish(token, ref.data(), ref.size(), now, true);
                else
                    usb::feed.publish(token, pixels.data(), pixels.size(), now);
                usleep(33000);
            }
        });
    unsigned ok = 0;
    for (unsigned n = 0; n < 20 && ok < 3; ++n)
    {
        pollfd p{fd, POLLIN, 0};
        require(poll(&p, 1, 3500) > 0, "host timeout");
        v4l2_buffer b{};
        b.type = f.type;
        b.memory = r.memory;
        require(!ioctl(fd, VIDIOC_DQBUF, &b) && b.index < r.count && !(b.flags & V4L2_BUF_FLAG_ERROR),
                "dequeue");
        bool same = b.bytesused == ref.size() && b.bytesused <= size[b.index] &&
                    !memcmp(memory[b.index], ref.data(), ref.size());
        printf("frame %u length %u expected %zu flags 0x%x match %d\n", n, b.bytesused, ref.size(), b.flags,
               same);
        if (same)
            ++ok;
        require(!ioctl(fd, VIDIOC_QBUF, &b), "requeue");
    }
    require(ok == 3, "complete frames");
    printf("VM PASS %.4s byte exact\n", (char *)&code);
    const int stalled = serial ? rawPort(module) : -1;
    if (module)
        usleep(300000);
    done = true;
    live.join();
    if (module)
    {
        // The host keeps both endpoints open. Exercise an explicit switch
        // on the device with a full ttyGS output queue.
        require(stalled >= 0 && usb::camera.status().state == UsbState::Streaming, "slow reader");
        const auto start = monotonicMs();
        require(usb::camera.request({}), "disconnect while streaming");
        waitStatus(UsbState::Mtp);
        require(monotonicMs() - start < 4000, "ttyGS close blocked");
        close(stalled);
        puts("VM PASS stalled ACM while returning to MTP");
    }
    else
        require(ioctl(fd, VIDIOC_STREAMOFF, &f.type) == 0, "host STREAMOFF");
    for (unsigned i = 0; i < r.count; ++i)
        munmap(memory[i], size[i]);
    close(fd);
    if (!module)
        waitStatus(UsbState::Connected);
}

void checkTina()
{
    for (unsigned k = 0; k < 100; ++k)
    {
        int fd = open("/sys/bus/usb/devices/1-1/product", O_RDONLY);
        char name[32] = {};
        if (fd >= 0)
        {
            int n = read(fd, name, sizeof(name));
            close(fd);
            if (n == 5 && !memcmp(name, "Tina\n", 5))
            {
                puts("VM PASS original product");
                return;
            }
        }
        usleep(30000);
    }
    require(false, "restored product");
}
int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--usb-watch"))
        _exit(usb::Guard::watch(argv[2][0] - '0'));
    if (argc != 2 || access("/lithermal-vm", F_OK) || access("/sys/class/udc/dummy_udc.0", F_OK))
        return 1;
    bool full = !strcmp(argv[1], "full");
    setbuf(stdout, nullptr);
    initffs("/dev/adb/ep0");
    initffs("/dev/mtp/ep0");
    int u = open("/sys/kernel/config/usb_gadget/g1/UDC", O_WRONLY | O_CLOEXEC);
    const char name[] = "dummy_udc.0\n";
    require(u >= 0 && write(u, name, sizeof(name) - 1) == sizeof(name) - 1, "bind g1");
    close(u);
    checkTina();
    {
        usb::Gadget g;
        require(g.prepare(false) && g.connect(), "connect without open");
        require(g.restore(), "restore without open");
        checkTina();
    }

    pid_t app = fork();
    require(app >= 0, "fork");
    if (!app)
    {
        if (!usb::camera.request({UsbMode::Enhanced, true}))
            _exit(2);
        waitStatus(UsbState::Connected);
        capture(true, false, full ? 5 : 25, 0, true);
        _exit(3);
    }
    int rc = 0;
    require(waitpid(app, &rc, 0) == app && WIFEXITED(rc) && WEXITSTATUS(rc) == 77, "abrupt exit");
    checkTina();
    puts("VM PASS recovery after abrupt exit");
    for (unsigned i = 0; i < raw.size(); i += 4)
    {
        float x = float(i) / 1000;
        memcpy(&raw[i], &x, sizeof(x));
    }
    for (unsigned k = 0; k < 2; ++k)
    {
        require(usb::camera.request({k ? UsbMode::Screen : UsbMode::Enhanced, k != 0}), "select");
        waitStatus(UsbState::Connected);

        if (full)
            capture(true, k != 0, 5, 0);
        else
        {
            capture(k == 0, false, 25, 0);
            capture(k == 0, false, 15, 17);
            capture(k == 0, false, 10, -19);
            capture(k == 0, k != 0, 5, 0);
        }
        require(usb::camera.request({}), "return");
        waitStatus(UsbState::Mtp);
        checkTina();
    }
    require(usb::camera.request({UsbMode::Module, true}), "module view");
    waitStatus(UsbState::Connected);
    capture(true, true, full ? 5 : 25, 0);
    checkTina();
    require(usb::camera.stop(), "stop");
    puts("VM PASS host stream and restore");
    return 0;
}
