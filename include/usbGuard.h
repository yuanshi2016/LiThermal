#pragma once
#include <sys/types.h>

namespace usb
{
// A private, re-executed child. The handshake and exclusive lock must
// succeed before the first configfs mutation. It owns no video/serial fd.
class Guard
{
public:
    Guard() = default;
    Guard(const Guard &) = delete;
    Guard &operator=(const Guard &) = delete;
    ~Guard() { finish(false); }
    bool start();
    bool alive() const;
    bool finish(bool restored);
    static int watch(int channel);
private:
    int fd = -1;
    pid_t child = -1;
};
}
