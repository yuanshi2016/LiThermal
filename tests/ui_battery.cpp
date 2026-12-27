// Exercise the production UART code on a private pseudo-terminal. This test
// never opens /dev/ttyS3 or calls the OS shutdown routine.
#include "../src/PowerManager.cpp"
#include <cassert>

static int master;

static void expectIdle()
{
    pollfd p{master, POLLIN, 0};
    assert(poll(&p, 1, 150) == 0);
}

static void expectCommand(uint8_t command)
{
    pollfd p{master, POLLIN, 0};
    assert(poll(&p, 1, 2000) == 1);
    uint8_t byte = 0;
    assert(read(master, &byte, 1) == 1 && byte == command);
}

static void sendByte(uint8_t value)
{
    assert(write(master, &value, 1) == 1);
}

static void sendVoltage(int mv)
{
    sendByte(mv >> 8);
    usleep(3000);
    sendByte(mv & 255);
}

template<typename Reply>
static BatterySample transaction(Reply reply)
{
    std::thread device([&] {
        expectCommand(0x58);
        reply();
    });
    const auto sample = readBattery();
    device.join();
    return sample;
}

static void expectBattery(int16_t mv, bool charging)
{
    const auto deadline = Clock::now() + milliseconds(1000);
    while (true)
    {
        int16_t value = -1;
        bool plugged = true;
        if (PowerManager_getBattery(value, plugged) == (mv != 0) &&
            value == mv && plugged == charging)
            return;
        assert(Clock::now() < deadline);
        usleep(1000);
    }
}

int main()
{
    master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    assert(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    const char *slave = ptsname(master);
    assert(slave);
    serial_fd = serialSetup(slave);
    assert(serial_fd >= 0 && (fcntl(serial_fd, F_GETFL) & O_NONBLOCK));
    expectBattery(0, false);

    for (int invalid : {0, 999, 5501, 65535})
        assert(!transaction([=] { sendVoltage(invalid); }).millivolts);
    assert(!transaction([] { sendByte(0x0f); }).millivolts); // Truncated ADC response.
    assert(!transaction([] {
        sendVoltage(3810);
        expectCommand(0x59);
        sendByte(2);
    }).millivolts);

    // Both replies would pass separate 100 ms waits, but the pair is late.
    assert(!transaction([] {
        usleep(50000);
        sendVoltage(3850);
        expectCommand(0x59);
        usleep(75000);
        sendByte(1);
    }).millivolts);

    // A late byte must not corrupt the next sample.
    batteryWorker = std::thread(runBatteryWorker);
    assert(!PowerManager_monitorBattery(false).sequence);
    expectIdle();
    PowerManager_watchBattery(true);
    expectCommand(0x58);
    sendVoltage(3810);
    expectCommand(0x59);
    sendByte(1);
    expectBattery(3810, true);
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        latest.received -= sampleLifetime;
    }
    expectBattery(0, false);

    // A reply from a previous visit must not repopulate the reopened menu.
    expectCommand(0x58);
    PowerManager_watchBattery(false);
    PowerManager_watchBattery(true);
    sendVoltage(3940);
    expectCommand(0x59);
    sendByte(1);
    expectCommand(0x58);
    expectBattery(0, false);
    sendVoltage(3675);
    expectCommand(0x59);
    sendByte(0);
    expectBattery(3675, false);
    expectCommand(0x58);
    sendVoltage(0);
    expectBattery(0, false);

    // A hidden voltage warning and the menu share a single worker and
    // sequence. Switching the menu must not interrupt a policy transaction.
    assert(!PowerManager_monitorBattery(true).sequence);
    PowerManager_watchBattery(false);
    expectCommand(0x58);
    sendVoltage(3250);
    expectCommand(0x59);
    PowerManager_watchBattery(true);
    sendByte(0);
    expectBattery(3250, false);
    const auto low = PowerManager_monitorBattery(true);
    assert(low.sequence && low.millivolts == 3250 && !low.charging && low.receivedMs);
    PowerManager_watchBattery(false);
    assert(PowerManager_monitorBattery(true).sequence == low.sequence);
    expectIdle();
    expectCommand(0x58);
    sendVoltage(0);
    expectBattery(0, false);
    assert(!PowerManager_monitorBattery(true).sequence);
    expectCommand(0x58);
    sendVoltage(3700);
    expectCommand(0x59);
    sendByte(1);
    expectBattery(3700, true);
    const auto plugged = PowerManager_monitorBattery(true);
    assert(plugged.sequence == low.sequence + 2 && plugged.charging && plugged.receivedMs > low.receivedMs);
    PowerManager_watchBattery(true);
    assert(!PowerManager_monitorBattery(false).sequence);
    expectBattery(3700, true);
    PowerManager_watchBattery(false);
    expectBattery(0, false);
    expectIdle();

    // Stop during a missing reply. The joined UART can still send the
    // shutdown byte to this pseudo-terminal, with a new deadline.
    assert(!PowerManager_monitorBattery(true).sequence);
    expectCommand(0x58);
    const auto stopStart = Clock::now();
    PowerManager_stop();
    assert(Clock::now() - stopStart < milliseconds(500));
    assert(!PowerManager_monitorBattery(true).sequence);
    assert(requestPowerOff());
    expectCommand(0x6a);

    // Nonblocking writes must expire even with no reader draining the queue.
    static uint8_t fullQueue[1024 * 1024];
    assert(!transfer(POLLOUT, fullQueue, sizeof(fullQueue), Clock::now() + milliseconds(30)));
    assert(errno == ETIMEDOUT);
    close(master);
    assert(!readBattery().millivolts);
    close(serial_fd);
}
