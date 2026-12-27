#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <sys/stat.h>

// A host can move or replace a capture over MTP while a write is pending.
// Check the directory entry again before reporting success or rolling back.
struct MediaIdentity
{
    struct stat file{};
    bool remember(int fd)
    {
        return fstat(fd, &file) == 0 && S_ISREG(file.st_mode);
    }

    bool matches(const std::string &path, int64_t expectedSize = -1) const
    {
        struct stat current{};
        return S_ISREG(file.st_mode) && lstat(path.c_str(), &current) == 0 &&
               S_ISREG(current.st_mode) && current.st_dev == file.st_dev && current.st_ino == file.st_ino &&
               (expectedSize < 0 || current.st_size == expectedSize);
    }
};

// Never truncate an existing capture.
bool writeNewFile(const std::string &path, const void *data, size_t size);
bool writeNewFile(const std::string &path, const void *data, size_t size, MediaIdentity &identity);
bool writeCapturePair(const std::string &base, const std::string &raw, const std::string &jpeg);
