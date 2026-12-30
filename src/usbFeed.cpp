#include "usbFeed.h"
#include <algorithm>
#include <cstring>
#include <new>

namespace usb
{
Feed feed;
using device::UsbMode;

unsigned Feed::start(UsbMode mode, Frame &consumer)
{
    stop();
    if (mode == UsbMode::Mtp || unsigned(mode) > unsigned(UsbMode::Screen))
        return 0;
    consumer.data.clear();
    consumer.data.reserve(Bytes);
    consumer.received = 0;
    consumer.jpeg = false;
    std::lock_guard<std::mutex> lock(mutex);
    pending.data.reserve(Bytes);
    epoch += 4;
    selected = epoch | unsigned(mode);
    return selected.load();
}

void Feed::stop()
{
    selected = 0;
    decoded = 0;
    std::lock_guard<std::mutex> lock(mutex);
    unread = false;
    pending = {};
}

bool Feed::take(Frame &consumer)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!unread || consumer.data.capacity() < Bytes)
        return false;
    unread = false;
    std::swap(consumer, pending);
    return true;
}

bool Feed::publish(unsigned id, const uint8_t *pixels, size_t length, uint64_t received, bool jpeg)
{
    if (!id || id != current() || length > Bytes || (length && !pixels))
        return false;
    if (jpeg ? (source(id) != UsbMode::Module || !length || needsPixels(id)) :
        (length != Bytes && !(source(id) == UsbMode::Screen && !length)))
        return false;
    std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
    if (!lock || id != current())
        return false;
    // Both slots are reserved by start(). No allocation on the live path.
    if (length)
        pending.data.assign(pixels, pixels + length);
    else
        pending.data.clear();
    pending.received = received;
    pending.jpeg = jpeg;
    unread = true;
    return true;
}

void Screen::send(uint64_t now)
{
    if (dirty && feed.publish(stream, off ? nullptr : plane.data(), off ? 0 : plane.size(), now))
        dirty = false;
}

bool Screen::update(unsigned token, bool blank, uint64_t now)
{
    if (Feed::source(token) != UsbMode::Screen)
    {
        if (stream)
            *this = {};
        return false;
    }
    if (stream == token && off == blank)
    {
        send(now);
        return false;
    }
    stream = token;
    off = blank;
    complete = dirty = false;
    if (off)
    {
        dirty = true;
        send(now);
        return false;
    }
    try { plane.assign(Feed::Bytes, 0); }
    catch (const std::bad_alloc &) { stream = 0; return false; }
    return true;
}

void Screen::flush(int x, int y, int w, int h, const uint8_t *pixels, bool last, uint64_t now)
{
    if (!stream || off || stream != feed.current() || !pixels ||
        w <= 0 || h <= 0 || w > 320 || h > 240 || x < 0 || y < 0 || x > 320-w || y > 240-h)
        return;
    if (w == 320 && h == 240)
        complete = true;
    if (!complete)
        return;
    for (int i = 0; i < h; ++i)
        std::memcpy(plane.data() + ((y+i)*320 + x)*4, pixels + i*w*4, w*4);
    if (last)
    {
        dirty = true;
        send(now);
    }
}
}
