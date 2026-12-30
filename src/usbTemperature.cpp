#include "usbTemperature.h"
#include "cameraWorker.h"
#include "thermalMap.h"
#include "utils/checksum.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace usb
{
namespace
{
void append(std::vector<uint8_t> &bytes, uint64_t value, unsigned count)
{
    while (count--)
    {
        bytes.push_back(uint8_t(value));
        value >>= 8;
    }
}
bool again() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
}

bool TemperaturePort::open(const char *node)
{
    close();
    if (!node || !*node)
        return false;
    fd = ::open(node, O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    termios config{};
    if (tcgetattr(fd, &config) == 0)
    {
        cfmakeraw(&config);
        config.c_cflag |= CLOCAL | CREAD;
        config.c_cflag &= ~CRTSCTS;
        config.c_cc[VMIN] = 0;
        config.c_cc[VTIME] = 0;
        if (tcsetattr(fd, TCSANOW, &config) == 0 && tcflush(fd, TCIFLUSH) == 0)
            return true;
    }
    close();
    return false;
}

bool TemperaturePort::drained() const
{
    if (fd < 0)
        return true;
    for (int retry = 0; retry < 5; ++retry)
    {
        int pending = 0;
        if (::ioctl(fd, TIOCOUTQ, &pending) < 0)
            return errno == EIO || errno == ENODEV; // tty hangup
        if (pending == 0)
            return true;
        usleep(4000);
    }
    return false;
}

void TemperaturePort::close()
{
    if (waiting)
        camera.cancelPlane();
    waiting = false;
    used = sent = 0;
    started = lastWrite = 0; // keep the 1 Hz limit across host reopens
    packet.clear();
    samples.clear();
    if (fd >= 0)
        ::close(fd);
    fd = -1;
}

void TemperaturePort::reply(unsigned status, uint64_t received, uint64_t now)
{
    // LTR1, echoed request id, status, completion ms, width, height,
    // payload length, little-endian binary32 plane, CRC-32 of all prior bytes.
    packet.clear();
    packet.reserve(32 + (status ? 0 : thermal::RawBytes));
    packet.resize(8);
    std::memcpy(packet.data(), "LTR1", 4);
    std::memcpy(packet.data()+4, request+4, 4);
    append(packet, status, 4);
    append(packet, status ? 0 : received, 8);
    append(packet, status ? 0 : thermal::Width, 2);
    append(packet, status ? 0 : thermal::Height, 2);
    append(packet, status ? 0 : thermal::RawBytes, 4);
    if (!status)
        packet.insert(packet.end(), samples.begin(), samples.end());
    append(packet, checksum::crc32(packet.data(), packet.size()), 4);
    samples.clear();
    sent = 0;
    lastWrite = now;
}

void TemperaturePort::receive(uint8_t byte, uint64_t now)
{
    if (waiting || !packet.empty())
        return;
    constexpr char magic[] = "LTQ1";
    if (used < 4 && byte != magic[used])
        used = 0;
    if (!used && byte != magic[0])
        return;
    request[used++] = byte;
    if (used < sizeof(request))
        return;
    used = 0;
    if (now < next || !camera.requestPlane())
        reply(1, 0, now);
    else
    {
        waiting = true;
        started = now;
        next = now + 1000;
    }
}

bool TemperaturePort::poll(uint64_t now)
{
    if (fd < 0)
        return false;
    pollfd p{fd, POLLIN, 0};
    if (::poll(&p, 1, 0) < 0)
        return again();
    if (p.revents & (POLLHUP | POLLNVAL | POLLERR))
        return false;
    if (p.revents & POLLIN)
    {
        uint8_t input[64];
        const auto n = ::read(fd, input, sizeof(input));
        if (n < 0 && !again())
            return false;
        for (ssize_t i = 0; i < n; ++i)
            receive(input[i], now);
    }
    if (waiting)
    {
        uint64_t received = 0;
        if (now - started >= TemperatureFreshMs)
        {
            camera.cancelPlane();
            waiting = false;
            reply(2, 0, now);
        }
        else if (camera.takePlane(samples, received))
        {
            waiting = false;
            const bool valid = received >= started && samples.size() == thermal::RawBytes;
            reply(valid ? 0 : 2, received, now);
        }
    }
    if (packet.empty())
        return true;
    // Discard a stalled reply. The echoed id and checksum let readers
    // resynchronize. A slow or absent serial reader cannot block the video.
    if (now - lastWrite >= 1000)
    {
        packet.clear();
        return true;
    }
    const auto n = ::write(fd, packet.data()+sent, std::min<size_t>(8192, packet.size()-sent));
    if (n < 0)
        return again();
    if (n)
    {
        lastWrite = now;
        sent += size_t(n);
        if (sent == packet.size())
            packet.clear();
    }
    return true;
}
}
