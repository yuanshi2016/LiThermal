#include "usbGuard.h"
#include "usbGadget.h"
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <new>
#include <spawn.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef LITHERMAL_USB_LOCK
#define LITHERMAL_USB_LOCK "/tmp/lithermal-usb.lock"
#endif

namespace usb
{
namespace
{
bool sendByte(int fd, char value)
{
    ssize_t count;
    do count = send(fd, &value, 1, MSG_NOSIGNAL); while (count < 0 && errno == EINTR);
    return count == 1;
}

char receive(int fd)
{
    char value = 0;
    ssize_t count;
    do count = recv(fd, &value, 1, 0); while (count < 0 && errno == EINTR);
    return count == 1 ? value : 0;
}

bool discardInherited(int keep)
{
    DIR *dir = opendir("/proc/self/fd");
    if (!dir)
        return false;
    while (auto *entry = readdir(dir))
    {
        const int fd = std::atoi(entry->d_name);
        if (fd > 2 && fd != dirfd(dir) && fd != keep)
            ::close(fd);
    }
    return closedir(dir) == 0;
}

bool exited(pid_t pid)
{
    // A socket may reach EOF during exit_files, before the kernel has
    // released the video descriptor. Wait for exit or zombie state.
    char path[64], buffer[512];
    std::snprintf(path, sizeof(path), "/proc/%ld/stat", long(pid));
    for (int i = 0; i < 100; ++i)
    {
        const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0 && errno == ENOENT)
            return true;
        if (fd >= 0)
        {
            const auto count = ::read(fd, buffer, sizeof(buffer)-1);
            ::close(fd);
            if (count > 0)
            {
                buffer[count] = 0;
                const char *p = std::strrchr(buffer, ')');
                if (p && p[1] == ' ' && (p[2] == 'Z' || p[2] == 'X'))
                    return true;
            }
        }
        usleep(25000);
    }
    return false;
}
}

bool Guard::start()
{
    int pair[2];
    if (fd >= 0 || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair))
        return false;
    posix_spawn_file_actions_t actions;
    const int channel = pair[1] == 3 ? 4 : 3;
    char path[] = "/proc/self/exe", option[] = "--usb-watch", number[] = {char('0' + channel), 0};
    char *args[] = {path, option, number, nullptr};
    bool started = false;
    if (!posix_spawn_file_actions_init(&actions))
    {
        // Do not allocate or use C++ objects in a fork of the multithreaded UI.
        started = !posix_spawn_file_actions_adddup2(&actions, pair[1], channel) &&
                  !posix_spawn(&child, path, &actions, nullptr, args, environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    ::close(pair[1]);
    if (!started)
    {
        ::close(pair[0]);
        return false;
    }
    fd = pair[0];
    pollfd p{fd, POLLIN, 0};
    if (::poll(&p, 1, 2500) == 1 && (p.revents & POLLIN) && receive(fd) == 'Y' && alive())
        return true;
    finish(true);
    return false;
}

bool Guard::alive() const
{
    pollfd p{fd, POLLIN, 0};
    return fd >= 0 && ::poll(&p, 1, 0) == 0;
}

bool Guard::finish(bool restored)
{
    if (fd < 0)
        return restored;
    const bool sent = sendByte(fd, restored ? 'D' : 'R');
    ::close(fd);
    fd = -1;
    int status = 0;
    pid_t result;
    do result = waitpid(child, &status, 0); while (result < 0 && errno == EINTR);
    child = -1;
    return restored || (sent && result > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int Guard::watch(int channel)
{
    struct ucred peer{};
    socklen_t size = sizeof(peer);
    if ((channel != 3 && channel != 4) ||
        getsockopt(channel, SOL_SOCKET, SO_PEERCRED, &peer, &size) ||
        size != sizeof(peer) || peer.pid <= 1 || peer.pid != getppid() ||
        peer.uid != getuid() || !discardInherited(channel))
        return 1;
    signal(SIGTERM, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    signal(SIGHUP, SIG_IGN);

    const int lock = ::open(LITHERMAL_USB_LOCK, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    struct stat st{};
    if (lock < 0 || fstat(lock, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_nlink != 1 || (st.st_mode & 077) || flock(lock, LOCK_EX | LOCK_NB) ||
        !sendByte(channel, 'Y'))
        return 1;
    const char result = receive(channel);
    if (result == 'D')
        return 0;
    if (result != 'R' && !exited(peer.pid))
        return 1;
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        Gadget gadget;
        try
        {
            if (gadget.recover())
                return 0;
            std::fprintf(stderr, "USB recovery: %s\n", gadget.error());
        }
        catch (const std::bad_alloc &) { std::fprintf(stderr, "USB recovery: low memory\n"); }
        usleep(100000);
    }
    return 1;
}
}
