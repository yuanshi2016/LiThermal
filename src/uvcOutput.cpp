#include "uvcOutput.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/videodev2.h>
#include <linux/usb/ch9.h>
#include <linux/usb/video.h>
#if defined(__has_include)
#if __has_include(<linux/usb/g_uvc.h>)
#include <linux/usb/g_uvc.h>
#endif
#endif

namespace usb
{
namespace
{
constexpr unsigned Width = 320, Height = 240;
constexpr unsigned JpegBytes = 131072, YuyvBytes = Width*Height*2;
constexpr unsigned Intervals[] = {400000, 666666, 1000000, 2000000};
constexpr int StreamingLength = 26; // bcdUVC 1.00
constexpr int ExtendedLength = 34;  // tolerate 1.10 requests as well

// The Tina userspace SDK omits linux/usb/g_uvc.h. Keep the Linux 5.4
// event numbers and fixed-width ioctl layout checked against the host UAPI.
enum Event : unsigned
{
    Connect = V4L2_EVENT_PRIVATE_START, Disconnect, StreamOn, StreamOff, Setup, Data
};
struct Response { int32_t length; uint8_t data[60]; };
constexpr unsigned long SendResponse = _IOW('U', 1, Response);
static_assert(sizeof(Response) == sizeof(v4l2_event::u.data), "UVC event ABI mismatch");
#ifdef UVCIOC_SEND_RESPONSE
static_assert(Connect == UVC_EVENT_CONNECT && Disconnect == UVC_EVENT_DISCONNECT &&
              StreamOn == UVC_EVENT_STREAMON && StreamOff == UVC_EVENT_STREAMOFF &&
              Setup == UVC_EVENT_SETUP && Data == UVC_EVENT_DATA &&
              SendResponse == UVCIOC_SEND_RESPONSE, "Unexpected UVC gadget ABI");
#endif

class LinuxDriver final : public UvcOutput::Driver
{
public:
    int openNode(const char *node, int flags) override { return ::open(node, flags); }
    void closeNode(int fd) override { ::close(fd); }
    int control(int fd, unsigned long request, void *arg) override { return ::ioctl(fd, request, arg); }
    int wait(int fd, short events, int timeoutMs) override
    {
        pollfd p{fd, events, 0};
        return ::poll(&p, 1, timeoutMs) < 0 ? -1 : p.revents;
    }
    void *map(int fd, size_t size, uint32_t offset) override
    {
        return ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset);
    }
    int unmap(void *data, size_t size) override { return ::munmap(data, size); }
};

LinuxDriver &linuxDriver()
{
    static LinuxDriver driver;
    return driver;
}

bool unplugged()
{
    return errno == ENODEV || errno == ESHUTDOWN || errno == EPIPE || errno == ECONNRESET;
}

bool invalidDriverReply()
{
    errno = EPROTO;
    return false;
}

// USB control data is little-endian and can start at an unaligned address.
unsigned get16(const uint8_t *p) { return p[0] | unsigned(p[1]) << 8; }
unsigned get32(const uint8_t *p) { return get16(p) | get16(p+2) << 16; }
void put16(uint8_t *p, unsigned value)
{
    p[0] = uint8_t(value);
    p[1] = uint8_t(value >> 8);
}
void put32(uint8_t *p, unsigned value)
{
    put16(p, value);
    put16(p+2, value >> 16);
}

unsigned nearestInterval(unsigned request)
{
    // Some hosts round 15 fps to 666667. Ties favor the slower rate.
    const auto distance = [request](unsigned v) { return v > request ? v-request : request-v; };
    unsigned best = Intervals[0];
    for (unsigned value : Intervals)
        if (distance(value) <= distance(best))
            best = value;
    return best;
}
}

UvcOutput::UvcOutput(Driver *driver) : UvcOutput(driver ? *driver : linuxDriver()) {}

int UvcOutput::call(unsigned long request, void *argument)
{
    int rc;
    unsigned tries = 0;
    do
        rc = io.control(fd, request, argument);
    while (rc < 0 && errno == EINTR && ++tries < 3);
    return rc; // g_uvc REQBUFS can return a positive buffer count.
}

void UvcOutput::reset(bool highSpeed)
{
    attached = false;
    fast = highSpeed;
    probe = commit = {Wire::Mjpeg, fast ? Intervals[0] : Intervals[3]};
    pending = Control::Unknown;
    expected = level = error = 0;
}

bool UvcOutput::open(const char *node)
{
    close();
    if (!node || !*node)
        return false;
    fd = io.openNode(node, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    v4l2_capability cap{};
    if (call(VIDIOC_QUERYCAP, &cap) < 0)
    {
        close();
        return false;
    }
    const auto caps = cap.capabilities & V4L2_CAP_DEVICE_CAPS ? cap.device_caps : cap.capabilities;
    if (std::memcmp(cap.driver, "g_uvc", sizeof("g_uvc")) ||
        !(caps & V4L2_CAP_STREAMING) || !(caps & V4L2_CAP_VIDEO_OUTPUT))
    {
        errno = ENODEV;
        close();
        return false;
    }
    for (unsigned type = Connect; type <= Data; ++type)
    {
        v4l2_event_subscription sub{};
        sub.type = type;
        if (call(VIDIOC_SUBSCRIBE_EVENT, &sub) < 0)
        {
            close();
            return false;
        }
    }
    return true;
}

bool UvcOutput::setup(const uint8_t *r)
{
    // This configuration links UVC first (VC 0, VS 1). The 5.4 gadget
    // also advertises camera terminal 1 and processing unit 2.
    const bool input = r[0] & USB_DIR_IN;
    const unsigned request = r[1], selector = r[3], interface = r[4], unit = r[5];
    const int length = int(get16(r+6));
    Control control = Control::Unknown;
    if (interface == 1 && unit == 0)
    {
        if (selector == UVC_VS_PROBE_CONTROL)
            control = Control::Probe;
        if (selector == UVC_VS_COMMIT_CONTROL)
            control = Control::Commit;
    }
    if (interface == 0)
    {
        if (unit == 0 && selector == UVC_VC_REQUEST_ERROR_CODE_CONTROL)
            control = Control::Error;
        if (unit == 1 && selector == UVC_CT_AE_MODE_CONTROL)
            control = Control::AutoExposure;
        if (unit == 2 && selector == UVC_PU_BRIGHTNESS_CONTROL)
            control = Control::Brightness;
    }

    const bool video = control == Control::Probe || control == Control::Commit;
    const int size = video ? StreamingLength : (control == Control::Brightness ? 2 : 1);
    Response response{};
    auto *out = response.data;
    pending = Control::Unknown;
    const uint8_t lastError = error;
    error = 0;
    if ((r[0] & ~USB_DIR_IN) != (USB_TYPE_CLASS | USB_RECIP_INTERFACE) || r[2] ||
        !length || length > 64 || input != bool(request & 0x80))
        error = 7; // invalid request
    else if (control == Control::Unknown)
        error = unit > 2 ? 5 : 6; // invalid unit or control
    else if (request == UVC_SET_CUR)
    {
        if (control == Control::Error || (length != size && !(video && length == ExtendedLength)))
            error = 7;
        else if (active && control == Control::Commit)
            error = 2; // cannot change the format of an active queue
        else
        {
            // Queue the OUT data stage on ep0. The DATA event completes
            // this transfer and must not get a second SEND_RESPONSE.
            pending = control;
            expected = response.length = length;
        }
    }
    else if (request == UVC_GET_INFO)
    {
        response.length = 1;
        out[0] = control == Control::Error ? 1 : 3;
    }
    else if (request == UVC_GET_LEN)
    {
        response.length = 2;
        put16(out, size);
    }
    else if (request < UVC_GET_CUR || request > UVC_GET_DEF ||
             (control == Control::Error && request != UVC_GET_CUR))
        error = 7;
    else if (video)
    {
        response.length = length >= ExtendedLength ? ExtendedLength : StreamingLength;
        if (request != UVC_GET_RES) // discrete formats/intervals
        {
            Mode value = control == Control::Probe ? probe : commit;
            if (request == UVC_GET_MIN || request == UVC_GET_DEF)
                value = {Wire::Mjpeg, fast ? Intervals[0] : Intervals[3]};
            if (request == UVC_GET_MAX)
                value = {fast ? Wire::Yuyv : Wire::Mjpeg, Intervals[3]};
            const bool jpeg = value.format == Wire::Mjpeg;
            put16(out, 1); // frame interval specified
            out[2] = jpeg ? 1 : 2;
            out[3] = 1;
            put32(out+4, value.interval);
            put32(out+18, jpeg ? JpegBytes : YuyvBytes);
            put32(out+22, fast ? 1024 : 1023);
            put32(out+26, 48000000);
            out[30] = 3; // FID and EOF
            out[31] = out[32] = out[33] = 1;
        }
    }
    else
    {
        response.length = size;
        if (control == Control::Error)
            out[0] = lastError;
        else if (control == Control::AutoExposure)
            out[0] = 2; // the thermal module owns automatic exposure
        else
        {
            const int value = request == UVC_GET_MIN ? -64 : request == UVC_GET_MAX ? 64 :
                              request == UVC_GET_RES ? 1 : request == UVC_GET_CUR ? level : 0;
            put16(out, unsigned(value));
        }
    }
    response.length = error ? -EL2HLT : std::min(int(response.length), length);
    if (call(SendResponse, &response) >= 0)
        return true;
    if (!unplugged())
        return false;
    reset(false);
    return stop();
}

void UvcOutput::data(const uint8_t *payload)
{
    const auto target = pending;
    pending = Control::Unknown;
    Response stage{};
    std::memcpy(&stage, payload, sizeof(stage));
    if (target == Control::Unknown || stage.length != expected)
    {
        error = 7;
        return;
    }
    const auto *p = stage.data;
    if (target == Control::Probe || target == Control::Commit)
    {
        const unsigned requested = get32(p+4);
        const auto format = !fast ? Wire::Mjpeg : !p[2] ? probe.format :
                            p[2] == 1 ? Wire::Mjpeg : Wire::Yuyv;
        const unsigned interval = fast ? (requested ? nearestInterval(requested) : probe.interval)
                                       : Intervals[3];
        (target == Control::Probe ? probe : commit) = {format, interval};
    }
    else if (target == Control::Brightness)
    {
        const int raw = int(get16(p));
        const int value = raw >= 32768 ? raw-65536 : raw;
        if (value < -64 || value > 64)
            error = 4;
        else
            level = value;
    }
    else if (p[0] != 2)
        error = 4;
}

bool UvcOutput::start()
{
    if (active)
        return true;
    const bool jpeg = format() == Wire::Mjpeg;
    const unsigned frameBytes = jpeg ? JpegBytes : YuyvBytes;
    const unsigned pixelFormat = jpeg ? V4L2_PIX_FMT_MJPEG : V4L2_PIX_FMT_YUYV;
    const unsigned stride = jpeg ? 0 : Width*2;
    v4l2_format fmt{};
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    auto &pix = fmt.fmt.pix;
    pix.width = Width;
    pix.height = Height;
    pix.pixelformat = pixelFormat;
    pix.field = V4L2_FIELD_NONE;
    pix.bytesperline = stride;
    pix.sizeimage = frameBytes;
    if (call(VIDIOC_S_FMT, &fmt) < 0)
        return false;
    if (pix.width != Width || pix.height != Height || pix.pixelformat != pixelFormat ||
        pix.sizeimage != frameBytes || pix.bytesperline != stride)
        return invalidDriverReply();

    v4l2_requestbuffers req{};
    req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    req.memory = V4L2_MEMORY_MMAP;
    req.count = Capacity;
    if (call(VIDIOC_REQBUFS, &req) < 0)
        return false;
    allocated = true;
    if (!req.count || req.count > Capacity)
        return invalidDriverReply();
    count = req.count;
    for (unsigned i = 0; i < count; ++i)
    {
        v4l2_buffer b{};
        b.type = req.type;
        b.memory = req.memory;
        b.index = i;
        if (call(VIDIOC_QUERYBUF, &b) < 0)
            return false;
        if (b.index != i || b.length < frameBytes || b.length > 256*1024)
            return invalidDriverReply();
        auto *ptr = io.map(fd, b.length, b.m.offset);
        if (ptr == MAP_FAILED)
            return false;
        buffers[i] = {ptr, b.length, false};
        if (!ptr)
            return invalidDriverReply();
    }

    // g_uvc 5.4 has no minimum queued count. Start immediately on alt 1,
    // even if the camera has no image yet.
    // Mark it for STREAMOFF even on partial driver initialization failure.
    active = true;
    ++epoch;
    auto type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    return call(VIDIOC_STREAMON, &type) >= 0;
}

bool UvcOutput::stop()
{
    pending = Control::Unknown;
    bool ok = true;
    if (active)
    {
        active = false;
        auto type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        if (call(VIDIOC_STREAMOFF, &type) < 0 && !unplugged())
            ok = false;
    }
    for (auto &slot : buffers)
    {
        if (slot.size && io.unmap(slot.data, slot.size) < 0)
            ok = false;
        slot = {};
    }
    queued = count = 0;
    if (allocated)
    {
        allocated = false;
        v4l2_requestbuffers req{};
        req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        req.memory = V4L2_MEMORY_MMAP;
        if (call(VIDIOC_REQBUFS, &req) < 0 && !unplugged())
            ok = false;
    }
    return ok;
}

void UvcOutput::close()
{
    const int saved = errno;
    if (fd >= 0)
    {
        stop();
        io.closeNode(fd);
        fd = -1;
    }
    reset(false);
    errno = saved;
}

bool UvcOutput::events()
{
    // The kernel queues two events of each type. Bound work per turn so
    // even a busy control endpoint cannot starve frames or worker shutdown.
    for (unsigned i = 0; i < 12; ++i)
    {
        v4l2_event event{};
        if (call(VIDIOC_DQEVENT, &event) < 0)
            return errno == EAGAIN;
        switch (event.type)
        {
        case Connect:
        {
            if (!stop())
                return false;
            uint32_t speed;
            std::memcpy(&speed, event.u.data, sizeof(speed));
            reset(speed == USB_SPEED_HIGH || speed == USB_SPEED_SUPER || speed == USB_SPEED_SUPER_PLUS);
            attached = true;
            break;
        }
        case Disconnect:
            if (!stop())
                return false;
            reset(false);
            break;
        case StreamOff:
            if (!stop())
                return false;
            break;
        case StreamOn:
            attached = true;
            pending = Control::Unknown;
            if (!start())
            {
                if (!unplugged())
                    return false;
                reset(false);
                if (!stop())
                    return false;
            }
            break;
        case Setup:
            // A fast host may enumerate during open/subscription. Control
            // traffic proves attachment, but keep FS limits until CONNECT.
            attached = true;
            if (!setup(event.u.data))
                return false;
            break;
        case Data:
            data(event.u.data);
            break;
        }
        if (!event.pending)
            break;
    }
    return true;
}

bool UvcOutput::recycle()
{
    while (queued)
    {
        v4l2_buffer b{};
        b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        b.memory = V4L2_MEMORY_MMAP;
        if (call(VIDIOC_DQBUF, &b) < 0)
        {
            if (errno == EAGAIN)
                return true;
            if (!unplugged())
                return false;
            // The controller also cancels buffers on SET_INTERFACE(0).
            // Only a DISCONNECT event invalidates the negotiated speed.
            return stop();
        }
        if (b.index >= count || !buffers[b.index].busy)
            return invalidDriverReply();
        // Even an errored buffer belongs to us again after DQBUF. Only
        // submit() may refill it and set the next packet's exact bytesused.
        buffers[b.index].busy = false;
        --queued;
    }
    return true;
}

bool UvcOutput::poll(int timeoutMs)
{
    if (fd < 0)
        return false;
    // vb2 reports POLLERR for output polling before streaming. With no
    // outstanding frame wait solely on the control event queue.
    const int result = io.wait(fd, POLLPRI | (queued ? POLLOUT : 0),
                               std::max(0, std::min(timeoutMs, 50)));
    if (result == 0 || (result < 0 && errno == EINTR))
        return true;
    if (result < 0 || (result & (POLLNVAL | POLLHUP)) ||
        ((result & POLLPRI) && !events()) ||
        ((result & POLLERR) && (active || !(result & POLLPRI))) ||
        ((result & POLLOUT) && !recycle()))
    {
        close();
        return false;
    }
    return true;
}

bool UvcOutput::submit(const uint8_t *frame, size_t length)
{
    if (!ready() || !frame)
        return false;
    if (format() == Wire::Mjpeg)
    {
        if (length < 4 || length > JpegBytes || frame[0] != 0xff || frame[1] != 0xd8 ||
            frame[length-2] != 0xff || frame[length-1] != 0xd9)
            return false;
    }
    else if (length != YuyvBytes)
        return false;

    for (unsigned i = 0; i < count; ++i)
    {
        auto &slot = buffers[i];
        if (slot.busy)
            continue;
        std::memcpy(slot.data, frame, length);
        v4l2_buffer b{};
        b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        b.memory = V4L2_MEMORY_MMAP;
        b.field = V4L2_FIELD_NONE;
        b.index = i;
        b.bytesused = length;
        if (call(VIDIOC_QBUF, &b) >= 0)
        {
            slot.busy = true;
            ++queued;
            return true;
        }
        if (errno == EAGAIN)
            return false;
        // Host STREAMOFF can cancel QBUF before its event is readable.
        // Preserve connection speed for another alt 1 on the same cable.
        if (unplugged() && stop())
            return false;
        close();
        return false;
    }
    return false;
}
}
