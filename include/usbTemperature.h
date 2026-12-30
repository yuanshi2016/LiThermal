#pragma once
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

class CameraWorker;

namespace usb
{
// One explicit, read-only RAW query at a time on the optional ACM line.
// The host never supplies a size, path, HTTP parameter or camera setting.
class TemperaturePort
{
public:
    explicit TemperaturePort(CameraWorker &owner) : camera(owner) {}
    ~TemperaturePort() { close(); }
    TemperaturePort(const TemperaturePort &) = delete;
    TemperaturePort &operator=(const TemperaturePort &) = delete;
    bool open(const char *node);
    bool poll(uint64_t now);
    // Closing an attached ttyGS with pending output can block for 15 s.
    // The caller must disconnect the UVC gadget first if this returns false.
    bool drained() const;
    void close();

private:
    CameraWorker &camera;
    int fd = -1;
    uint8_t request[8]{};
    unsigned used = 0;
    std::vector<uint8_t> packet;
    std::string samples;
    size_t sent = 0;
    bool waiting = false;
    uint64_t next = 0, started = 0, lastWrite = 0;
    void receive(uint8_t byte, uint64_t now);
    void reply(unsigned status, uint64_t received, uint64_t now);
};
}
