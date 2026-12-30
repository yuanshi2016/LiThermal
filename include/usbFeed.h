#pragma once
#include "deviceTools.h"
#include <atomic>
#include <mutex>
#include <vector>

namespace usb
{
// The USB thread owns selection and consumption. A token identifies a
// single host streaming interval, even if the next mode is identical.
class Feed
{
public:
    static constexpr size_t Bytes = 320u * 240 * 4;
    struct Frame
    {
        std::vector<uint8_t> data;
        uint64_t received = 0;
        bool jpeg = false;
    };

    unsigned current() const { return selected.load(); }
    static device::UsbMode source(unsigned id) { return device::UsbMode(id & 3u); }
    unsigned start(device::UsbMode mode, Frame &consumer);
    void stop();
    bool take(Frame &consumer);

    // Fall back to unfiltered pixels for the rest of this stream.
    void requirePixels() { decoded = current(); }
    bool needsPixels(unsigned id) const { return id && decoded == id; }

    // Decoder and LVGL writers never wait on each other or on USB I/O.
    bool publish(unsigned id, const uint8_t *pixels, size_t length, uint64_t received, bool jpeg = false);

private:
    std::atomic<unsigned> selected{0}, decoded{0};
    unsigned epoch = 0;
    std::mutex mutex;
    Frame pending;
    bool unread = false;
};

extern Feed feed;

// LVGL thread only. A new host must get a complete repaint before it can
// see any partial updates. A blanked LCD publishes a black frame.
class Screen
{
public:
    // True requests invalidation of the whole LVGL scene.
    bool update(unsigned token, bool blank, uint64_t now);
    void flush(int x, int y, int w, int h, const uint8_t *pixels, bool last, uint64_t now);

private:
    unsigned stream = 0;
    bool off = false, dirty = false, complete = false;
    std::vector<uint8_t> plane;
    void send(uint64_t now);
};
}
