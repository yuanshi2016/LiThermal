#pragma once
#include "deviceTools.h"
#include "uvcOutput.h"
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace usb
{
class Guard;
class Gadget;

// Request/status/stop are called only on the LVGL thread. Production never
// opens the UDC, a video node or a serial line on the default MTP path.
class Camera
{
public:
    explicit Camera(UvcOutput::Driver *io = nullptr) : driver(io) {}
    ~Camera() { stop(); }
    device::UsbStatus status();
    bool request(device::UsbRequest target);
    bool stop();
private:
    UvcOutput::Driver *driver;
    std::mutex mutex;
    std::condition_variable wake;
    std::thread worker;
    std::atomic<bool> changing{false};
    bool quit = false;
    device::UsbRequest target{};
    device::UsbStatus actual{};
    void report(device::UsbStatus value);
    void run();
    bool serve(Guard &guard, Gadget &gadget, device::UsbRequest selected);
};

extern Camera camera;
}
