#include "utils/mediaFile.h"
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

bool writeNewFile(const std::string &path, const void *data, size_t size)
{
    if (!data || !size)
        return false;
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0)
        return false;
    const char *p = static_cast<const char *>(data);
    while (size)
    {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        p += n;
        size -= n;
    }
    bool ok = !size && fsync(fd) == 0;
    if (close(fd) != 0)
        ok = false;
    if (!ok)
        unlink(path.c_str());
    return ok;
}
