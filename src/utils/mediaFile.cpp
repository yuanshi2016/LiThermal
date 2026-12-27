#include "utils/mediaFile.h"
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

bool writeNewFile(const std::string &path, const void *data, size_t size, MediaIdentity &identity)
{
    if (!data || !size)
        return false;
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0)
        return false;
    if (!identity.remember(fd))
    {
        close(fd);
        return false;
    }
    const auto expected = static_cast<int64_t>(size);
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
    if (ok && identity.matches(path, expected))
        return true;
    if (identity.matches(path))
        unlink(path.c_str());
    return false;
}

bool writeNewFile(const std::string &path, const void *data, size_t size)
{
    MediaIdentity identity;
    return writeNewFile(path, data, size, identity);
}

bool writeCapturePair(const std::string &base, const std::string &raw, const std::string &jpeg)
{
    MediaIdentity rawId, jpegId;
    const auto rawPath = base + ".raw";
    const auto jpegPath = base + ".jpeg";
    if (!writeNewFile(rawPath, raw.data(), raw.size(), rawId))
        return false;
    if (!writeNewFile(jpegPath, jpeg.data(), jpeg.size(), jpegId))
    {
        if (rawId.matches(rawPath))
            unlink(rawPath.c_str());
        return false;
    }
    if (rawId.matches(rawPath, raw.size()))
        return true;
    if (jpegId.matches(jpegPath))
        unlink(jpegPath.c_str());
    return false;
}
