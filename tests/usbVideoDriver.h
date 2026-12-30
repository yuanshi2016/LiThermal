#pragma once
// Exercise the Linux gadget ABI in memory. No /dev node or USB host is used.
#include "uvcOutput.h"
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <vector>
#include <linux/videodev2.h>
#include <linux/usb/ch9.h>
#include <linux/usb/video.h>

namespace
{
using usb::Wire;
using usb::UvcOutput;
using Bytes = std::vector<uint8_t>;
constexpr unsigned Connect = V4L2_EVENT_PRIVATE_START, Disconnect = Connect+1;
constexpr unsigned On = Connect+2, Off = Connect+3, Setup = Connect+4, Data = Connect+5;
constexpr unsigned Jpeg = 131072, Raw = 320*240*2;
struct Reply { int32_t length; uint8_t data[60]; };
constexpr unsigned long Send = _IOW('U', 1, Reply);

unsigned word(const uint8_t *p) { return p[0] + 256u*p[1]; }
unsigned number(const uint8_t *p) { return word(p) + 65536u*word(p+2); }
int failure(int code)
{
    errno = code;
    return -1;
}

struct Fake : UvcOutput::Driver
{
    std::deque<v4l2_event> events;
    std::deque<unsigned> done;
    std::array<Bytes,3> memory;
    std::array<bool,3> owned{};
    unsigned subscriptions = 0, opens = 0, closes = 0, starts = 0, stops = 0;
    unsigned maps = 0, allocated = 0, responses = 0, bytes = 0;
    unsigned lastIndex = 0, lastSize = 0;
    bool active = false, wrongDriver = false, legacyCap = false, badFormat = false, tooSmall = false;
    unsigned capabilities = V4L2_CAP_VIDEO_OUTPUT | V4L2_CAP_STREAMING;
    int failMap = -1, failWait = 0, extra = 0, errorCode = EIO;
    unsigned amount = 3;
    unsigned long failRequest = 0;
    Reply reply{};

    ~Fake() { assert(opens == closes && !maps && !allocated && !active); }
    int openNode(const char *name, int flags) override
    {
        assert(!std::strcmp(name, "mock") && opens == closes);
        const int required = O_RDWR | O_CLOEXEC | O_NONBLOCK;
        assert((flags & required) == required);
        ++opens;
        subscriptions = 0;
        return 0; // fd zero is valid
    }
    void closeNode(int fd) override
    {
        assert(!fd && opens == closes+1 && !maps && !allocated && !active);
        ++closes;
    }
    int wait(int fd, short mask, int ms) override
    {
        assert(!fd && subscriptions == 6 && (mask & POLLPRI) && ms >= 0 && ms <= 50);
        assert(bool(mask & POLLOUT) == (owned[0] || owned[1] || owned[2]));
        if (failWait)
            return failure(failWait);
        return (events.empty() ? 0 : POLLPRI) | (done.empty() ? 0 : POLLOUT) | extra;
    }
    void *map(int fd, size_t size, uint32_t offset) override
    {
        const auto i = offset >> 20;
        assert(!fd && i < allocated && memory[i].empty() && size == bytes);
        if (int(i) == failMap)
            return MAP_FAILED;
        ++maps;
        memory[i].resize(size+8, 0x5a);
        return memory[i].data();
    }
    int unmap(void *p, size_t size) override
    {
        assert(!active && maps && size == bytes);
        for (auto &m : memory)
            if (m.data() == p)
            {
                for (size_t i = size; i < m.size(); ++i)
                    assert(m[i] == 0x5a);
                Bytes().swap(m);
                --maps;
                return 0;
            }
        assert(false);
        return -1;
    }
    int control(int fd, unsigned long cmd, void *arg) override
    {
        assert(!fd && opens == closes+1);
        if (cmd == failRequest)
        {
            failRequest = 0;
            return failure(errorCode);
        }
        if (cmd == VIDIOC_QUERYCAP)
        {
            auto &cap = *static_cast<v4l2_capability *>(arg);
            std::memcpy(cap.driver, wrongDriver ? "Other" : "g_uvc", 6);
            cap.capabilities = legacyCap ? capabilities : V4L2_CAP_DEVICE_CAPS;
            cap.device_caps = legacyCap ? 0 : capabilities;
        }
        else if (cmd == VIDIOC_SUBSCRIBE_EVENT)
        {
            const auto *s = static_cast<v4l2_event_subscription *>(arg);
            assert(s->type == Connect + subscriptions++);
        }
        else if (cmd == VIDIOC_DQEVENT)
        {
            if (events.empty())
                return failure(EAGAIN);
            auto &e = *static_cast<v4l2_event *>(arg);
            e = events.front();
            events.pop_front();
            e.pending = events.size();
        }
        else if (cmd == Send)
        {
            reply = *static_cast<const Reply *>(arg);
            assert(reply.length < 0 || reply.length <= int(sizeof(reply.data)));
            ++responses;
        }
        else if (cmd == VIDIOC_S_FMT)
        {
            auto &f = *static_cast<v4l2_format *>(arg);
            auto &p = f.fmt.pix;
            assert(!active && !allocated && f.type == V4L2_BUF_TYPE_VIDEO_OUTPUT);
            assert(p.width == 320 && p.height == 240 && p.field == V4L2_FIELD_NONE);
            const bool jpeg = p.pixelformat == V4L2_PIX_FMT_MJPEG;
            assert(jpeg || p.pixelformat == V4L2_PIX_FMT_YUYV);
            bytes = jpeg ? Jpeg : Raw;
            assert(p.sizeimage == bytes && p.bytesperline == (jpeg ? 0u : 640u));
            if (badFormat)
                p.width = 640;
        }
        else if (cmd == VIDIOC_REQBUFS)
        {
            auto &r = *static_cast<v4l2_requestbuffers *>(arg);
            assert(!active && !maps && r.memory == V4L2_MEMORY_MMAP &&
                   r.type == V4L2_BUF_TYPE_VIDEO_OUTPUT);
            if (r.count)
            {
                assert(!allocated && r.count == 3);
                r.count = amount;
            }
            allocated = r.count;
            return r.count; // Linux 5.4 g_uvc returns rb->count on success
        }
        else if (cmd == VIDIOC_STREAMON || cmd == VIDIOC_STREAMOFF)
        {
            assert(*static_cast<v4l2_buf_type *>(arg) == V4L2_BUF_TYPE_VIDEO_OUTPUT);
            assert(maps == allocated && maps);
            if (cmd == VIDIOC_STREAMON)
            {
                assert(!active);
                ++starts;
                active = true;
            }
            else
            {
                ++stops;
                active = false;
                owned.fill(false);
                done.clear();
            }
        }
        else
        {
            auto &b = *static_cast<v4l2_buffer *>(arg);
            assert(b.memory == V4L2_MEMORY_MMAP && b.type == V4L2_BUF_TYPE_VIDEO_OUTPUT);
            if (cmd == VIDIOC_QUERYBUF)
            {
                assert(!active && b.index < allocated);
                b.m.offset = b.index << 20;
                b.length = tooSmall ? bytes-1 : bytes;
            }
            else if (cmd == VIDIOC_QBUF)
            {
                assert(active && b.index < allocated && !owned[b.index]);
                assert(b.bytesused && b.bytesused <= bytes && b.field == V4L2_FIELD_NONE);
                owned[b.index] = true;
                lastIndex = b.index;
                lastSize = b.bytesused;
            }
            else
            {
                assert(cmd == VIDIOC_DQBUF && active);
                if (done.empty())
                    return failure(EAGAIN);
                b.index = done.front();
                done.pop_front();
                if (b.index < allocated)
                    owned[b.index] = false;
                b.flags = V4L2_BUF_FLAG_ERROR; // even failed transfers return ownership
            }
        }
        return 0;
    }

    void event(unsigned type, uint32_t speed = USB_SPEED_HIGH)
    {
        v4l2_event e{};
        e.type = type;
        std::memcpy(e.u.data, &speed, sizeof(speed));
        events.push_back(e);
    }
    void setup(unsigned request, unsigned selector, unsigned length, unsigned index = 1)
    {
        event(Setup);
        auto *p = events.back().u.data;
        p[0] = (request & 0x80) | USB_TYPE_CLASS | USB_RECIP_INTERFACE;
        p[1] = request;
        p[2] = 0;
        p[3] = selector;
        p[4] = index;
        p[5] = index >> 8;
        p[6] = length;
        p[7] = length >> 8;
    }
    void data(int length, unsigned format, unsigned interval, unsigned value = 0)
    {
        event(Data);
        Reply stage{};
        stage.length = length;
        stage.data[0] = value;
        stage.data[1] = value >> 8;
        stage.data[2] = format;
        stage.data[3] = 99;
        for (unsigned i = 0; i < 4; ++i)
            stage.data[4+i] = interval >> (8*i);
        std::memcpy(events.back().u.data, &stage, sizeof(stage));
    }
    void set(unsigned selector, unsigned format, unsigned interval, int length = 26)
    {
        setup(UVC_SET_CUR, selector, length);
        data(length, format, interval);
    }
};
}
