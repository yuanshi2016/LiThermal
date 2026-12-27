#include "powerPolicy.h"
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <termios.h>
#include <unistd.h>

namespace {
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
constexpr milliseconds transactionTimeout{100};
constexpr milliseconds sampleInterval{500};
constexpr milliseconds sampleLifetime{BatteryFreshMs};
constexpr uint8_t readAdc = 0x58, readCharging = 0x59, powerOff = 0x6a;
int serial_fd = -1;

int serialSetup(const char *device)
{
    const int fd = open(device, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
    {
        perror("Open power UART");
        return -1;
    }
    termios tty;
    if (tcgetattr(fd, &tty) != 0)
    {
        perror("Read power UART settings");
        close(fd);
        return -1;
    }
    tty.c_iflag &= ~(IGNBRK | BRKINT | IGNCR | ICRNL | INLCR | PARMRK | INPCK |
                     ISTRIP | IXON | IXOFF);
    tty.c_oflag = 0;
    tty.c_lflag &= ~(ECHO | ECHONL | ICANON | IEXTEN | ISIG);
    tty.c_cflag &= ~(CSIZE | PARENB | CSTOPB | CRTSCTS);
    tty.c_cflag |= CS8 | CREAD | CLOCAL;
    tty.c_cc[VMIN] = 1;
    tty.c_cc[VTIME] = 0;
    if (cfsetispeed(&tty, B115200) != 0 || cfsetospeed(&tty, B115200) != 0 ||
        tcsetattr(fd, TCSANOW, &tty) != 0)
    {
        perror("Configure power UART");
        close(fd);
        return -1;
    }
    return fd;
}

// Nonblocking I/O and a single monotonic deadline cover partial replies,
// interrupted waits and a full output queue. No UART calls hold the UI lock.
bool transfer(short event, uint8_t *bytes, size_t count, Clock::time_point deadline)
{
    while (count)
    {
        const auto remaining = deadline - Clock::now();
        if (remaining <= Clock::duration::zero())
        {
            errno = ETIMEDOUT;
            return false;
        }
        pollfd port{serial_fd, event, 0};
        const int timeout = std::chrono::duration_cast<milliseconds>(remaining).count() + 1;
        const int ready = poll(&port, 1, timeout);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            return false;
        if (!ready || Clock::now() >= deadline)
        {
            errno = ETIMEDOUT;
            return false;
        }
        if ((port.revents & (POLLERR | POLLHUP | POLLNVAL)) || !(port.revents & event))
        {
            errno = EIO;
            return false;
        }
        const ssize_t n = event == POLLIN ? read(serial_fd, bytes, count) :
                                           write(serial_fd, bytes, count);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n <= 0)
            return false;
        bytes += n;
        count -= n;
    }
    return true;
}

bool query(uint8_t command, uint8_t *reply, size_t length, Clock::time_point deadline)
{
    return tcflush(serial_fd, TCIFLUSH) == 0 &&
           transfer(POLLOUT, &command, 1, deadline) &&
           transfer(POLLIN, reply, length, deadline);
}

bool requestPowerOff()
{
    uint8_t command = powerOff;
    return transfer(POLLOUT, &command, 1, Clock::now() + transactionTimeout);
}

struct BatterySample
{
    int16_t millivolts;
    bool charging;
    Clock::time_point received;
};

BatterySample readBattery()
{
    const auto deadline = Clock::now() + transactionTimeout;
    uint8_t adc[2], status;
    if (!query(readAdc, adc, sizeof(adc), deadline))
        return {};
    const int mv = (adc[0] << 8) | adc[1];
    // Assume a single-cell reading in millivolts. The wide 1.0–5.5 V window
    // only rejects implausible data. It has no role in charge or cutoff policy.
    if (!validBatteryMv(mv) || !query(readCharging, &status, 1, deadline) || status > 1)
        return {};
    const auto now = Clock::now();
    if (now >= deadline)
        return {};
    return {static_cast<int16_t>(mv), status == 1, now};
}

std::thread batteryWorker;
std::mutex stateMutex;
std::condition_variable stateChanged;
bool menuWatch, monitorWatch, stopping;
unsigned watchGeneration;
uint32_t sampleSequence;
BatterySample latest{};

// Both consumers share one transaction stream. Only a transition to or
// from zero consumers invalidates the outstanding UART request.
void watch(bool &consumer, bool enabled)
{
    const bool wasWatching = menuWatch || monitorWatch;
    consumer = enabled && !stopping;
    if (wasWatching != (menuWatch || monitorWatch))
    {
        ++watchGeneration;
        latest = {};
        stateChanged.notify_one();
    }
}

bool freshBattery()
{
    return latest.millivolts && Clock::now() - latest.received < sampleLifetime;
}

void runBatteryWorker()
{
    std::unique_lock<std::mutex> lock(stateMutex);
    while (true)
    {
        stateChanged.wait(lock, [] { return stopping || menuWatch || monitorWatch; });
        if (stopping)
            return;
        const auto request = watchGeneration;
        lock.unlock();
        const BatterySample sample = readBattery();
        lock.lock();
        // Reject a reply from a previous monitoring period.
        if (watchGeneration != request || stopping)
            continue;
        // Include failures so even a busy UI can detect a gap in valid reads.
        if (!++sampleSequence)
            ++sampleSequence;
        latest = sample;
        stateChanged.wait_for(lock, sampleInterval, [request] {
            return stopping || watchGeneration != request;
        });
    }
}
}

void PowerManager_watchBattery(bool enabled)
{
    std::lock_guard<std::mutex> lock(stateMutex);
    watch(menuWatch, enabled);
}

PowerBattery PowerManager_monitorBattery(bool enabled)
{
    std::lock_guard<std::mutex> lock(stateMutex);
    watch(monitorWatch, enabled);
    if (!monitorWatch || !freshBattery())
        return {};
    const auto received = std::chrono::duration_cast<milliseconds>(latest.received.time_since_epoch());
    return {sampleSequence, latest.millivolts, latest.charging, static_cast<uint64_t>(received.count())};
}

bool PowerManager_getBattery(int16_t &millivolts, bool &charging)
{
    std::lock_guard<std::mutex> lock(stateMutex);
    const bool valid = freshBattery();
    millivolts = valid ? latest.millivolts : 0;
    charging = valid && latest.charging;
    return valid;
}

void PowerManager_init()
{
    serial_fd = serialSetup("/dev/ttyS3");
    if (serial_fd >= 0)
        batteryWorker = std::thread(runBatteryWorker);
}

void PowerManager_stop()
{
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        stopping = true;
        menuWatch = monitorWatch = false;
        latest = {};
        stateChanged.notify_one();
    }
    if (batteryWorker.joinable())
        batteryWorker.join();
}

void PowerManager_powerOff()
{
    // The worker has joined. Give the STC8 power command a fresh write deadline.
    if (serial_fd >= 0 && !requestPowerOff())
        perror("poweroff UART");
    if (system("echo 1 > /tmp/poweroff") != 0)
        fprintf(stderr, "Failed to set poweroff flag\n");
    if (system("poweroff") != 0)
    {
        fprintf(stderr, "Linux poweroff failed\n");
        exit(EXIT_FAILURE);
    }
    exit(EXIT_SUCCESS);
}
