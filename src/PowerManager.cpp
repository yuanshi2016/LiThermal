#include <atomic>
#include <thread>
#include <cstdlib>
// C library headers
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
// Linux headers
#include <fcntl.h>   // Contains file controls like O_RDWR
#include <errno.h>   // Error integer and strerror() function
#include <termios.h> // Contains POSIX terminal control definitions
#include <unistd.h>  // write(), read(), close()
#include <sys/select.h>

static int serial_fd = -1;
int serialSetup()
{
    int serial_port;
    serial_port = open("/dev/ttyS3", O_RDWR | O_NOCTTY);
    if (serial_port < 0)
    {
        perror("open uart device error\n");
        return -1;
    }
    // Create new termios struct, we call it 'tty' for convention
    // No need for "= {0}" at the end as we'll immediately write the existing
    // config to this struct
    struct termios tty;

    // Read in existing settings, and handle any error
    // NOTE: This is important! POSIX states that the struct passed to tcsetattr()
    // must have been initialized with a call to tcgetattr() overwise behaviour
    // is undefined
    if (tcgetattr(serial_port, &tty) != 0)
    {
        printf("Error %i from tcgetattr: %s\n", errno, strerror(errno));
        close(serial_port);
        return -1;
    }
    tty.c_iflag &= ~(IGNBRK | BRKINT | ICRNL |
        INLCR | PARMRK | INPCK | ISTRIP | IXON);


    tty.c_oflag = 0;
    //
    // No line processing
    //
    // echo off, echo newline off, canonical mode off,
    // extended input processing off, signal chars off
    //
    tty.c_lflag &= ~(ECHO | ECHONL | ICANON | IEXTEN | ISIG);

    //
    // Turn off character processing
    //
    // clear current char size mask, no parity checking,
    // no output processing, force 8 bit input
    //
    tty.c_cflag &= ~(CSIZE | PARENB);
    tty.c_cflag |= CS8;

    //
    // One input byte is enough to return from read()
    // Inter-character timer off
    //
    tty.c_cc[VMIN] = 1;
    tty.c_cc[VTIME] = 0;
    cfsetispeed(&tty, B115200);
    cfsetospeed(&tty, B115200);
    if (tcsetattr(serial_port, TCSAFLUSH, &tty) != 0)
    {
        printf("Error %i from tcsetattr: %s\n", errno, strerror(errno));
        close(serial_port);
        return -1;
    }
    tcflush(serial_port, TCIOFLUSH); // Flush serial buffer
    return serial_port;
}

static int serialWrite(int fd, uint8_t command)
{
    int len;
    len = write(fd, &command, 1);
    if (len != 1)
        return 0;
    return 1;
}

#define SERIAL_CMD_READ_ADC 0x58
#define SERIAL_CMD_POWEROFF 0x6a
#define SERIAL_CMD_USBMODE_NORMAL 0x11
#define SERIAL_CMD_USBMODE_WIFI_CAM 0x12
#define SERIAL_CMD_USBMODE_DIRECT 0x13
#define SERIAL_CMD_IS_CHARGING 0x59

// Only the battery worker touches the UART until the shutdown join.
static std::thread batteryWorker;
static std::atomic<bool> watch{false}, stopping{false}, charging{false};
static std::atomic<int16_t> voltage{-1};

static bool query(uint8_t command, uint8_t *reply, size_t length)
{
    tcflush(serial_fd, TCIFLUSH);
    if (!serialWrite(serial_fd, command))
        return false;
    struct timeval timeout = {0, 100000};
    while (length)
    {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(serial_fd, &set);
        if (select(serial_fd + 1, &set, nullptr, nullptr, &timeout) <= 0)
            return false;
        ssize_t n = read(serial_fd, reply, length);
        if (n <= 0)
            return false;
        reply += n;
        length -= n;
    }
    return true;
}

void PowerManager_watchBattery(bool enabled) { watch = enabled; }
int16_t PowerManager_getBatteryVoltage() { return voltage.load(); }
bool PowerManager_isCharging() { return charging.load(); }

void PowerManager_init()
{
    serial_fd = serialSetup();
    if (serial_fd < 0)
        return;
    batteryWorker = std::thread([] {
        while (!stopping)
        {
            if (watch)
            {
                uint8_t data[2];
                if (query(SERIAL_CMD_READ_ADC, data, 2))
                    voltage = (data[0] << 8) | data[1];
                if (query(SERIAL_CMD_IS_CHARGING, data, 1) && data[0] <= 1)
                    charging = data[0] == 1;
            }
            for (int i = 0; i < 10 && !stopping; ++i)
                usleep(50000);
        }
    });
}

void PowerManager_stop()
{
    stopping = true;
    if (batteryWorker.joinable())
        batteryWorker.join();
}

void PowerManager_powerOff()
{
    if (serial_fd >= 0 && !serialWrite(serial_fd, SERIAL_CMD_POWEROFF))
        perror("poweroff UART");
    system("echo 1 > /tmp/poweroff");
    system("poweroff");
    // stop here
    exit(0);
}
