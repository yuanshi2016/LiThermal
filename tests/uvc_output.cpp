#include "usbVideoDriver.h"

namespace
{
void controls()
{
    Fake io;
    UvcOutput out(io);
    assert(!out.poll(0) && !out.ready() && !out.open(nullptr) && !out.open(""));
    assert(out.open("mock") && out.poll(1000) && !out.connected() && !out.streaming() && !io.allocated);
    io.event(Connect);
    assert(out.poll(5) && out.connected() && out.interval100ns() == 400000);
    const auto probe = UVC_VS_PROBE_CONTROL, commit = UVC_VS_COMMIT_CONTROL;
    const auto get = [&](unsigned request, unsigned selector, unsigned length, unsigned index = 1) {
        const auto before = io.responses;
        io.setup(request, selector, length, index);
        assert(out.poll(10) && io.responses == before+1);
        return io.reply.length;
    };
    const auto *p = io.reply.data;
    assert(get(UVC_GET_LEN, probe, 2) == 2 && word(p) == 26);
    assert(get(UVC_GET_INFO, commit, 1) == 1 && p[0] == 3);
    assert(get(UVC_GET_MIN, probe, 26) == 26 && p[2] == 1 && p[3] == 1);
    assert(number(p+4) == 400000 && number(p+18) == Jpeg && number(p+22) == 1024);
    assert(get(UVC_GET_MAX, probe, 34) == 34 && p[2] == 2 && p[3] == 1);
    assert(number(p+4) == 2000000 && number(p+18) == Raw && number(p+26) == 48000000);
    assert(get(UVC_GET_CUR, probe, 64) == 34 && number(p+18) == Jpeg);
    assert(get(UVC_GET_RES, probe, 26) == 26 && !number(p+4));
    assert(get(UVC_GET_DEF, commit, 8) == 8 && p[2] == 1 && number(p+4) == 400000);
    const auto before = io.responses;
    io.set(probe, 2, 666667, 34);
    assert(out.poll(0) && io.responses == before+1 && io.reply.length == 34);
    assert(out.format() == Wire::Mjpeg && !io.allocated);
    assert(get(UVC_GET_CUR, probe, 26) == 26 && p[2] == 2 && p[3] == 1 && number(p+4) == 666666);
    assert(get(UVC_GET_CUR, commit, 26) == 26 && p[2] == 1);
    io.set(commit, 0, 0);
    assert(out.poll(20) && out.format() == Wire::Yuyv && out.interval100ns() == 666666);
    io.set(commit, 99, UINT32_MAX);
    assert(out.poll(20) && out.format() == Wire::Yuyv && out.interval100ns() == 2000000);
    for (unsigned rate : {400000u,666666u,1000000u,2000000u})
    {
        io.set(commit, 1, rate);
        assert(out.poll(20) && out.format() == Wire::Mjpeg && out.interval100ns() == rate);
    }
    // Broken or out-of-order data cannot change an accepted commit.
    io.setup(UVC_SET_CUR, commit, 26);
    io.data(-1, 2, 400000);
    io.data(26, 2, 400000);
    assert(out.poll(10) && out.format() == Wire::Mjpeg && out.interval100ns() == 2000000);
    assert(get(UVC_SET_CUR, commit, 25) < 0);
    assert(get(UVC_SET_CUR, commit, 64) < 0);
    assert(get(UVC_GET_CUR, 42, 26) < 0);
    assert(get(UVC_GET_CUR, UVC_VC_REQUEST_ERROR_CODE_CONTROL, 1, 0) == 1 && p[0] == 6);
    assert(get(UVC_GET_CUR, UVC_VC_REQUEST_ERROR_CODE_CONTROL, 1, 0) == 1 && !p[0]);
    io.setup(UVC_GET_CUR, probe, 26);
    io.events.back().u.data[0] &= ~USB_DIR_IN;
    assert(out.poll(0) && io.reply.length < 0);
    assert(get(UVC_GET_CUR, UVC_CT_AE_MODE_CONTROL, 1, 0x100) == 1 && p[0] == 2);
    const auto brightness = UVC_PU_BRIGHTNESS_CONTROL;
    assert(get(UVC_GET_MIN, brightness, 2, 0x200) == 2 && word(p) == 65536-64);
    assert(get(UVC_GET_MAX, brightness, 2, 0x200) == 2 && word(p) == 64);
    assert(get(UVC_GET_RES, brightness, 2, 0x200) == 2 && word(p) == 1);
    io.setup(UVC_SET_CUR, brightness, 2, 0x200);
    io.data(2, 0, 0, 65536-37);
    assert(out.poll(10) && out.brightness() == -37);
    assert(get(UVC_GET_CUR, brightness, 2, 0x200) == 2 && word(p) == 65536-37);
    io.setup(UVC_SET_CUR, brightness, 2, 0x200);
    io.data(2, 0, 0, 65);
    assert(out.poll(10) && out.brightness() == -37);
    io.event(Disconnect);
    io.event(Connect, USB_SPEED_FULL);
    io.set(commit, 2, 400000);
    assert(out.poll(20) && out.format() == Wire::Mjpeg && !out.brightness());
    assert(get(UVC_GET_CUR, commit, 26) == 26 && number(p+22) == 1023);
    assert(out.interval100ns() == 2000000 && number(p+4) == 2000000);
    assert(get(UVC_GET_MAX, probe, 26) == 26 && p[2] == 1 && number(p+18) == Jpeg);
    for (int i = 0; i < 18; ++i)
        io.setup(UVC_GET_INFO, commit, 1);
    assert(out.poll(10) && !io.events.empty() && out.poll(10) && io.events.empty());
    puts("PASS high/full speed control negotiation, malformed OUT stages, AE and brightness");
}

void queue()
{
    Fake io;
    io.legacyCap = true;
    UvcOutput out(io);
    assert(out.open("mock"));
    io.event(Connect);
    io.event(On);
    assert(out.poll(0) && out.streaming() && out.ready() && io.starts == 1);
    assert(io.bytes == Jpeg && io.maps == 3);
    io.setup(UVC_SET_CUR, UVC_VS_COMMIT_CONTROL, 26);
    assert(out.poll(0) && io.reply.length < 0);
    Bytes jpeg(Jpeg, 0x77), raw(Raw, 0x67);
    jpeg[0] = jpeg[Jpeg-2] = 0xff;
    jpeg[1] = 0xd8;
    jpeg[Jpeg-1] = 0xd9;
    assert(!out.submit(nullptr, Jpeg) && !out.submit(jpeg.data(), Jpeg+1));
    assert(!out.submit(jpeg.data(), Jpeg-1) && !out.submit(jpeg.data(), 2));
    for (unsigned i = 0; i < 3; ++i)
    {
        jpeg[2] = i;
        assert(out.submit(jpeg.data(), Jpeg) && io.lastIndex == i && io.lastSize == Jpeg);
    }
    jpeg[2] = 7;
    assert(!out.ready() && !out.submit(jpeg.data(), Jpeg) && out.poll(20));
    assert(io.memory[0][2] == 0 && io.memory[1][2] == 1 && io.memory[2][2] == 2);
    io.done.push_back(1);
    assert(out.poll(5) && out.ready());
    const uint8_t small[] = {255,216,4,1,255,217};
    assert(out.submit(small, sizeof(small)) && io.lastIndex == 1 && io.lastSize == sizeof(small));
    io.done = {0,1,2};
    assert(out.poll(10) && io.done.empty() && out.ready());
    io.event(Off);
    io.event(Off);
    assert(out.poll(0) && out.connected() && !out.ready() && !io.maps && io.stops == 1);
    io.set(UVC_VS_COMMIT_CONTROL, 2, 1000000);
    io.event(On);
    assert(out.poll(0) && io.bytes == Raw && out.format() == Wire::Yuyv);
    assert(!out.submit(raw.data(), Raw-1) && !out.submit(raw.data(), Raw+1));
    assert(out.submit(raw.data(), Raw) && io.lastSize == Raw);
    io.event(Disconnect);
    io.extra = POLLERR | POLLOUT;
    assert(out.poll(20) && !out.connected() && !out.streaming() && !io.closes && !io.maps);
    io.extra = 0;
    io.event(Connect, USB_SPEED_SUPER);
    io.event(On);
    assert(out.poll(20) && out.streaming() && io.starts == 3 && io.opens == 1);
    assert(out.format() == Wire::Mjpeg && out.interval100ns() == 400000);
    io.failRequest = VIDIOC_QBUF;
    io.errorCode = EAGAIN;
    assert(!out.submit(small, sizeof(small)) && out.ready());
    io.failRequest = VIDIOC_QBUF;
    io.errorCode = ENODEV;
    assert(!out.submit(small, sizeof(small)) && out.connected() && !out.streaming() && out.poll(5));
    io.event(Off);
    io.set(UVC_VS_COMMIT_CONTROL, 2, 666666);
    io.event(On);
    assert(out.poll(5) && out.format() == Wire::Yuyv && out.interval100ns() == 666666);
    io.event(Disconnect);
    assert(out.poll(5) && !out.connected());
    io.amount = 1;
    io.event(Connect, USB_SPEED_FULL);
    io.event(On);
    assert(out.poll(5) && out.submit(small, sizeof(small)) && !out.ready());
    io.done.push_back(0);
    io.failRequest = VIDIOC_DQBUF;
    io.errorCode = ESHUTDOWN;
    assert(out.poll(5) && out.connected() && !out.streaming());
    io.event(Disconnect);
    assert(out.poll(5) && !out.connected());
    io.failRequest = VIDIOC_STREAMON;
    io.event(Connect);
    io.event(On);
    assert(out.poll(5) && !out.connected() && !out.streaming() && !io.maps);
    io.event(Connect);
    io.event(On);
    assert(out.poll(5) && out.connected() && out.ready() && io.opens == 1);
    out.close();
    out.close();
    assert(io.closes == 1 && !out.poll(0));
    puts("PASS bounded MMAP queue, exact bytesused, backpressure, format switch, disconnect and reuse");
}

void failures()
{
    Fake io;
    UvcOutput out(io);
    io.wrongDriver = true;
    assert(!out.open("mock"));
    io.wrongDriver = false;
    io.capabilities = V4L2_CAP_STREAMING | V4L2_CAP_VIDEO_CAPTURE;
    assert(!out.open("mock"));
    io.capabilities = V4L2_CAP_STREAMING | V4L2_CAP_VIDEO_OUTPUT;
    io.failRequest = VIDIOC_SUBSCRIBE_EVENT;
    assert(!out.open("mock"));
    io.failRequest = VIDIOC_QUERYCAP;
    io.errorCode = EINTR;
    assert(out.open("mock"));
    io.failWait = EINTR;
    assert(out.poll(10));
    io.failWait = 0;
    io.extra = POLLHUP;
    assert(!out.poll(10));
    io.extra = 0;
    io.errorCode = EIO;
    const auto failStart = [&] {
        assert(out.open("mock"));
        io.event(On);
        assert(!out.poll(5) && !out.streaming() && !io.maps && io.opens == io.closes);
    };
    for (auto cmd : {VIDIOC_S_FMT, VIDIOC_REQBUFS, VIDIOC_QUERYBUF, VIDIOC_STREAMON})
    {
        io.failRequest = cmd;
        failStart();
    }
    io.badFormat = true;
    failStart();
    io.badFormat = false;
    io.tooSmall = true;
    failStart();
    io.tooSmall = false;
    io.failMap = 1;
    failStart();
    io.failMap = -1;
    io.amount = 4;
    failStart();
    io.amount = 3;
    assert(out.open("mock"));
    io.setup(UVC_GET_CUR, UVC_VS_COMMIT_CONTROL, 26);
    io.failRequest = Send;
    assert(!out.poll(10));
    assert(out.open("mock"));
    io.event(On);
    const uint8_t jpeg[] = {255,216,2,1,255,217};
    assert(out.poll(10) && out.submit(jpeg, sizeof(jpeg)));
    io.done.push_back(99);
    assert(!out.poll(10) && !io.maps);
    assert(out.open("mock"));
    io.event(On);
    assert(out.poll(10));
    io.failRequest = VIDIOC_QBUF;
    assert(!out.submit(jpeg, sizeof(jpeg)) && !out.poll(10));
    puts("PASS invalid nodes, interrupted calls, setup rollback and fatal queue errors");
}
}

int main()
{
    controls();
    queue();
    failures();
}
