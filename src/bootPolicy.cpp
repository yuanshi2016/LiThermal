#include "bootPolicy.h"
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace boot
{
void options(const char *directory)
{
    const int dir = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0)
        return;
    const auto enable = [dir](const char *name, const char *variable) {
        struct stat s;
        if (fstatat(dir, name, &s, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(s.st_mode) && s.st_size == 0)
            setenv(variable, "1", 0);
    };
    enable("LiThermal.background", "LITHERMAL_BACKGROUND_NICE");
    enable("LiThermal.cedar", "LITHERMAL_CEDAR_MJPEG");
    enable("LiThermal.stats", "LITHERMAL_STATS");
    close(dir);
}

Ready drivers()
{
    const int rw = R_OK | W_OK;
    if (access("/dev/fb0", rw) || access("/dev/input/event0", R_OK) ||
        access("/dev/input/event2", R_OK) || access("/dev/ttyS3", rw))
        return Waiting;
    return access("/dev/disp", rw) || access("/dev/g2d", rw) || access("/dev/ion", rw) ? Core : All;
}
}
