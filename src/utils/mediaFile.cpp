#include "utils/mediaFile.h"
#include "mediaStage.h"
#include <cstdio>
#include <sys/syscall.h>
#include <time.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <sys/statvfs.h>
#include <unistd.h>

// Older Tina musl headers expose the Linux syscall but no libc wrapper.
extern "C" int renameat2(int, const char *, int, const char *, unsigned) noexcept __attribute__((weak));

namespace
{
std::string parentName(const std::string &path)
{
    const auto slash = path.rfind('/');
    return slash == std::string::npos ? "." : path.substr(0, slash ? slash : 1);
}

bool validLeaf(const std::string &name)
{
    return !name.empty() && name != "." && name != ".." && name.size() <= NAME_MAX &&
           name.find('/') == std::string::npos && name.find('\0') == std::string::npos;
}

bool sameFile(const struct stat &a, const struct stat &b, bool afterMove = false)
{
    return S_ISREG(a.st_mode) && a.st_mode == b.st_mode && a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
           a.st_nlink == 1 && b.st_nlink == 1 && a.st_size == b.st_size &&
           a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
           (afterMove || (a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec));
}

bool moveExclusive(int from, int to, const char *name)
{
    constexpr unsigned noReplace = 1; // Linux RENAME_NOREPLACE
    if (renameat2)
        return renameat2(from, name, to, name, noReplace) == 0;
#ifdef SYS_renameat2
    return syscall(SYS_renameat2, from, name, to, name, noReplace) == 0;
#else
    errno = ENOSYS;
    return false;
#endif
}

bool unsupportedMove()
{
    return errno == ENOSYS || errno == EINVAL || errno == EOPNOTSUPP;
}
} // namespace

int openStorageDirectory(const char *path)
{
    if (!path || !*path)
    {
        errno = EINVAL;
        return -1;
    }
    // O_NOFOLLOW alone only protects the last component (and not a trailing slash).
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
    int dir = open(*path == '/' ? "/" : ".", flags);
    while (dir >= 0 && *path)
    {
        path += strspn(path, "/");
        const auto len = strcspn(path, "/");
        if (!len)
            break;
        if (len > NAME_MAX || (len == 2 && path[0] == '.' && path[1] == '.'))
        {
            close(dir);
            errno = EINVAL;
            return -1;
        }
        char component[NAME_MAX + 1];
        memcpy(component, path, len);
        component[len] = '\0';
        const int child = openat(dir, component, flags);
        const int error = errno;
        close(dir);
        if (child < 0)
            errno = error;
        dir = child;
        path += len;
    }
    return dir;
}

StorageError storageError(int code)
{
    switch (code)
    {
    case ENOSPC:
    case EDQUOT:
    case EFBIG:
        return StorageError::Full;
    case EROFS:
    case EPERM:
    case EACCES:
        return StorageError::ReadOnly;
    case EEXIST:
    case ELOOP:
    case ESTALE:
        return StorageError::Changed;
    default:
        return StorageError::IO;
    }
}

StorageInfo storageInfo(int directoryFd)
{
    using namespace std::chrono;
    StorageInfo result;
    struct statvfs fs{};
    if (directoryFd < 0 || fstatvfs(directoryFd, &fs) != 0)
        result.error = storageError(errno);
    else
    {
        const uint64_t unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
        if (!unit || fs.f_bavail > UINT64_MAX / unit)
            result.error = StorageError::IO;
        else
        {
            result.availableBytes = fs.f_bavail * unit;
            if (fs.f_flag & ST_RDONLY)
                result.error = StorageError::ReadOnly;
            else if (result.availableBytes <= StorageReserveBytes)
                result.error = StorageError::Full;
        }
    }
    result.checkedMs = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    return result;
}

StorageInfo storageInfo(const char *directory)
{
    int fd = openStorageDirectory(directory);
    const auto result = storageInfo(fd);
    if (fd >= 0)
        close(fd);
    return result;
}

bool syncStorage(int fd, StorageError &error, bool directory)
{
    while (fsync(fd) != 0)
    {
        if (errno == EINTR)
            continue;
        if (directory && (errno == EINVAL || errno == EOPNOTSUPP))
            return true; // Some FAT implementations lack directory fsync.
        error = storageError(errno);
        return false;
    }
    return true;
}

struct CaptureTarget::Folder
{
    const int fd;
    const std::string original, parent;
    Folder(int fd, const std::string &base) : fd(fd), original(base), parent(parentName(base)) {}
    ~Folder() { close(fd); }
};

bool CaptureTarget::pin(int fd)
{
    if (fd < 0)
        return false;
    try
    {
        folder = std::make_shared<Folder>(fd, base);
        return true;
    }
    catch (const std::bad_alloc &)
    {
        close(fd);
        errno = ENOMEM;
        return false;
    }
}

int CaptureTarget::directoryFd() const
{
    return folder ? folder->fd : -1;
}

std::string CaptureTarget::leaf(const char *extension) const
{
    return base.substr(base.rfind('/') + 1) + extension;
}

bool CaptureTarget::current() const
{
    if (!folder || base != folder->original)
        return false;
    const int fd = openStorageDirectory(folder->parent.c_str());
    if (fd < 0)
        return false;
    struct stat a, b;
    const bool ok = fstat(fd, &a) == 0 && fstat(folder->fd, &b) == 0 &&
                    a.st_dev == b.st_dev && a.st_ino == b.st_ino;
    close(fd);
    return ok;
}

bool CaptureTarget::absent(const char *extension) const
{
    struct stat info;
    return fstatat(directoryFd(), leaf(extension).c_str(), &info, AT_SYMLINK_NOFOLLOW) < 0 &&
           errno == ENOENT;
}

StorageError CaptureTarget::prepare(uint64_t required, StorageInfo *space)
{
    if (base.find('\0') != std::string::npos || !validLeaf(leaf("")))
        return StorageError::IO;
    if (!folder && !pin(openStorageDirectory(parentName(base).c_str())))
        return storageError(errno);
    if (!current() || !absent(".jpeg") || !absent(".mjpeg") || !absent(".raw") ||
        !absent(RecordingTimelineSuffix) || !absent(SuperPhotoSuffix))
        return StorageError::Changed;
    const auto info = storageInfo(directoryFd());
    if (space)
        *space = info;
    if (info.error != StorageError::None)
        return info.error;
    return required > info.availableBytes - StorageReserveBytes ? StorageError::Full : StorageError::None;
}

bool MediaStage::absent(int dir, const char *name)
{
    struct stat info;
    return fstatat(dir, name, &info, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT;
}

bool MediaStage::syncDirectory(int fd)
{
    StorageError error;
    return syncStorage(fd, error, true);
}

bool MediaStage::stageAttached() const
{
    struct stat path, handle;
    return fstat(stage, &handle) == 0 &&
           fstatat(album, folder, &path, AT_SYMLINK_NOFOLLOW) == 0 &&
           path.st_dev == handle.st_dev && path.st_ino == handle.st_ino && S_ISDIR(path.st_mode);
}

bool MediaStage::beginStage(int id)
{
    // Never reuse an interrupted deletion. If even mkdir cannot fit,
    // leave every original untouched rather than unlinking public names.
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const unsigned nonce = unsigned(now.tv_nsec) ^ unsigned(now.tv_sec) ^ unsigned(getpid());
    for (unsigned n = 0; n < 32; ++n)
    {
        if (id < 0)
            snprintf(folder, sizeof(folder), ".lt-undo-%08x", nonce + n);
        else
            snprintf(folder, sizeof(folder), ".lt-del-%05d-%08x", id, nonce + n);
        if (mkdirat(album, folder, 0700) == 0)
        {
            stage = openat(album, folder, O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
            if (stage < 0)
            {
                // No file has moved. Only discard an empty directory.
                unlinkat(album, folder, AT_REMOVEDIR);
                return false;
            }
            return stageAttached() && syncDirectory(album);
        }
        if (errno != EEXIST)
            break;
    }
    return false;
}

bool MediaStage::take(const char *name) const
{
    // Old kernels can move into this private directory with renameat.
    // Never use a replacing rename to move back into the public album.
    return stageAttached() && (moveExclusive(album, stage, name) ||
           (unsupportedMove() && absent(stage, name) && renameat(album, name, stage, name) == 0));
}

bool MediaStage::putBack(const char *name) const
{
    if (!stageAttached())
        return false;
    if (moveExclusive(stage, album, name))
        return true;
    // linkat is also exclusive. Old FAT without either facility keeps the
    // staged original for manual recovery.
    return unsupportedMove() && linkat(stage, name, album, name, 0) == 0 && syncDirectory(album) &&
           unlinkat(stage, name, 0) == 0;
}

bool MediaStage::finishStage()
{
    if (stage < 0)
        return true;
    bool ok = syncDirectory(stage);
    // AT_REMOVEDIR never removes nonempty recovery directories.
    if (!stageAttached() || unlinkat(album, folder, AT_REMOVEDIR) != 0)
    {
        fprintf(stderr, "Storage: check recovery directory %s\n", folder);
        ok = false;
    }
    if (close(stage) != 0)
        ok = false;
    stage = -1;
    return syncDirectory(album) && ok;
}

void discardMediaPart(int directory, const char *name, const struct stat &expected)
{
    // Pin the original inode across the move. It must still match the entry
    // in private storage before any unlink, even after a public name swap.
    const int pinned = openat(directory, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (pinned < 0)
        return;
    struct stat before, after, staged;
    MediaStage job;
    job.album = directory;
    if (fstat(pinned, &before) == 0 && sameFile(expected, before) && job.beginStage() &&
        fstatat(directory, name, &before, AT_SYMLINK_NOFOLLOW) == 0 && sameFile(expected, before) && job.take(name))
    {
        if (fstat(pinned, &after) != 0 || !sameFile(expected, after, true) || !job.stageAttached() ||
            fstatat(job.stage, name, &staged, AT_SYMLINK_NOFOLLOW) != 0 || !sameFile(after, staged) ||
            unlinkat(job.stage, name, 0) != 0)
            job.putBack(name);
    }
    close(pinned);
}

bool MediaIdentity::remember(int fd, int64_t size)
{
    struct stat current;
    if (fstat(fd, &current) != 0 || !S_ISREG(current.st_mode) || current.st_nlink != 1 ||
        current.st_size != size)
        return false;
    file = current;
    return true;
}

bool MediaIdentity::matches(int dir, const std::string &name) const
{
    struct stat current;
    return S_ISREG(file.st_mode) && validLeaf(name) &&
           fstatat(dir, name.c_str(), &current, AT_SYMLINK_NOFOLLOW) == 0 && sameFile(file, current);
}

bool MediaIdentity::matchesDescriptor(int fd) const
{
    struct stat actual;
    return fstat(fd, &actual) == 0 && sameFile(file, actual);
}

bool mediaBytesMatch(int fd, int64_t offset, const void *data, size_t size)
{
    if (offset < 0 || (!data && size))
        return false;
    const auto *expected = static_cast<const unsigned char *>(data);
    unsigned char bytes[4096];
    while (size)
    {
        const auto n = pread(fd, bytes, std::min(size, sizeof(bytes)), offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0 || memcmp(bytes, expected, n) != 0)
            return false;
        expected += n;
        offset += n;
        size -= n;
    }
    return true;
}

bool MediaIdentity::verify(int dir, const std::string &name, const void *data, size_t size) const
{
    if (file.st_size != static_cast<int64_t>(size) || !matches(dir, name))
        return false;
    const int fd = openat(dir, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return false;
    const bool ok = matchesDescriptor(fd) && mediaBytesMatch(fd, 0, data, size);
    return close(fd) == 0 && ok && matches(dir, name);
}

void MediaIdentity::rollback(int dir, const std::string &name, const void *data, size_t size) const
{
    if (verify(dir, name, data, size))
        discardMediaPart(dir, name.c_str(), file);
}

bool writeMediaPart(int dir, const std::string &name, const void *data, size_t size,
                    MediaIdentity &identity, StorageError &error)
{
    identity = {};
    if (!data || !size || !validLeaf(name))
    {
        error = StorageError::IO;
        return false;
    }
    const int fd = openat(dir, name.c_str(), O_RDWR | O_APPEND | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0)
    {
        error = storageError(errno);
        return false;
    }
    const auto *bytes = static_cast<const unsigned char *>(data);
    size_t written = 0;
    while (written < size)
    {
        const auto n = write(fd, bytes + written, size - written);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
        {
            error = n < 0 ? storageError(errno) : StorageError::IO;
            break;
        }
        written += n;
    }
    bool ok = written == size && syncStorage(fd, error);
    // The descriptor can still name an inode edited in place by the host.
    // Only an exact match of our accepted prefix authorizes cleanup.
    MediaIdentity mark;
    const bool verified = mark.remember(fd, written) && mediaBytesMatch(fd, 0, data, written);
    if (close(fd) != 0 && ok)
    {
        error = storageError(errno);
        ok = false;
    }
    if (!verified || !mark.matches(dir, name))
    {
        if (ok)
            error = StorageError::Changed;
        return false;
    }
    if (!ok)
    {
        mark.rollback(dir, name, data, written);
        return false;
    }
    identity = mark;
    return true;
}

static StorageError savePhoto(CaptureTarget target, const void *jpeg, size_t size, const std::string *raw,
                              const char *extension, PhotoReceipt *receipt = nullptr)
{
    if (!jpeg || !size || (raw && (raw->empty() || raw->size() > UINT64_MAX - size)))
        return StorageError::IO;
    StorageError error = target.prepare(static_cast<uint64_t>(size) + (raw ? raw->size() : 0));
    if (error != StorageError::None)
        return error;
    const int dir = target.directoryFd();
    const auto rawName = target.leaf(".raw");
    const auto jpegName = target.leaf(extension);
    MediaIdentity rawId, jpegId;
    if (raw && !writeMediaPart(dir, rawName, raw->data(), raw->size(), rawId, error))
        return error;
    if (target.current() && writeMediaPart(dir, jpegName, jpeg, size, jpegId, error) &&
        syncStorage(dir, error, true) && target.current() &&
        target.absent(".mjpeg") && target.absent(RecordingTimelineSuffix) && target.absent(SuperPhotoSuffix) &&
        (raw ? rawId.verify(dir, rawName, raw->data(), raw->size()) :
                                        target.absent(".raw")) &&
        jpegId.verify(dir, jpegName, jpeg, size) && target.current())
    {
        if (receipt)
            *receipt = {std::move(target), rawId, jpegId};
        return StorageError::None;
    }

    jpegId.rollback(dir, jpegName, jpeg, size);
    if (raw)
        rawId.rollback(dir, rawName, raw->data(), raw->size());
    return error == StorageError::None ? StorageError::Changed : error;
}

bool writeNewFile(const std::string &path, const void *data, size_t size)
{
    return savePhoto(path, data, size, nullptr, "") == StorageError::None;
}

bool writePhoto(const CaptureTarget &target, const void *jpeg, size_t size, StorageError *error)
{
    const auto result = savePhoto(target, jpeg, size, nullptr, ".jpeg");
    if (error)
        *error = result;
    return result == StorageError::None;
}

bool writeCapturePair(const CaptureTarget &target, const std::string &raw, const std::string &jpeg,
                      StorageError *error, PhotoReceipt *receipt)
{
    if (receipt)
        *receipt = {};
    const auto result = savePhoto(target, jpeg.data(), jpeg.size(), &raw, ".jpeg", receipt);
    if (error)
        *error = result;
    return result == StorageError::None;
}

bool appendSuperPhoto(const PhotoReceipt &photo, const void *data, size_t size)
{
    const auto &target = photo.target;
    const int dir = target.directoryFd();
    const auto raw = target.leaf(".raw"), cover = target.leaf(".jpeg"), name = target.leaf(SuperPhotoSuffix);
    const auto unchanged = [&] {
        return target.current() && photo.raw.matches(dir, raw) && photo.jpeg.matches(dir, cover) &&
               target.absent(".mjpeg") && target.absent(RecordingTimelineSuffix);
    };
    const auto space = storageInfo(dir);
    if (space.error != StorageError::None || size > space.availableBytes - StorageReserveBytes ||
        !unchanged())
        return false;
    StorageError error = StorageError::None;
    MediaIdentity derived;
    if (!writeMediaPart(dir, name, data, size, derived, error))
        return false;
    if (syncStorage(dir, error, true) && derived.verify(dir, name, data, size) && unchanged())
        return true;
    // The first frame was already committed. Only undo the optional rendering.
    derived.rollback(dir, name, data, size);
    return false;
}
