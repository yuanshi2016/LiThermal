#pragma once
#include <cstddef>
#include <cstdint>

namespace usb
{
enum class Wire { Mjpeg, Yuyv };

// Owned by one output worker. A USB cable reconnect keeps the event fd
// open. Closing it disconnects the gadget on Linux 5.4.
class UvcOutput
{
public:
    // The real implementation uses only the V4L2 device, never configfs.
    // Tests can supply an in-memory driver with the same ioctl contracts.
    struct Driver
    {
        virtual ~Driver() = default;
        virtual int openNode(const char *path, int flags) = 0;
        virtual void closeNode(int fd) = 0;
        virtual int control(int fd, unsigned long request, void *arg) = 0;
        virtual int wait(int fd, short events, int timeoutMs) = 0;
        virtual void *map(int fd, size_t size, uint32_t offset) = 0;
        virtual int unmap(void *data, size_t size) = 0;
    };

    explicit UvcOutput(Driver *driver = nullptr);
    explicit UvcOutput(Driver &driver) : io(driver) {}
    ~UvcOutput() { close(); }
    UvcOutput(const UvcOutput &) = delete;
    UvcOutput &operator=(const UvcOutput &) = delete;

    bool open(const char *node);
    // False means fatal device failure. Idle, timeout and unplug are normal.
    bool poll(int timeoutMs);
    bool connected() const { return attached; }
    // Also changes if a STREAMOFF/STREAMON pair arrives in the same poll.
    unsigned generation() const { return epoch; }
    bool streaming() const { return active; }
    Wire format() const { return commit.format; }
    unsigned interval100ns() const { return commit.interval; }
    int brightness() const { return level; } // host adjustment, -64 to +64
    bool ready() const { return active && queued < count; }
    // Copies one complete frame immediately. False drops this frame. Fatal
    // errors also close the node and cause the next poll() to return false.
    bool submit(const uint8_t *frame, size_t length);
    void close();

private:
    struct Mode
    {
        Wire format = Wire::Mjpeg;
        unsigned interval = 2000000;
    };
    enum class Control { Unknown, Error, AutoExposure, Brightness, Probe, Commit };
    struct Buffer
    {
        void *data = nullptr;
        size_t size = 0;
        bool busy = false;
    };
    static constexpr unsigned Capacity = 3;
    Driver &io;
    int fd = -1;
    bool attached = false, active = false, allocated = false, fast = false;
    unsigned count = 0, queued = 0, epoch = 0;
    Buffer buffers[Capacity];
    Mode probe, commit;
    Control pending = Control::Unknown;
    int expected = 0, level = 0;
    uint8_t error = 0;

    int call(unsigned long request, void *argument);
    bool events();
    bool setup(const uint8_t *request);
    void data(const uint8_t *payload);
    void reset(bool highSpeed);
    bool start();
    bool stop();
    bool recycle();
};
}
