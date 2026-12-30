// Linux-only. Exercise the real writer and allocator in a temporary album.
#include "utils/filenameAllocator.h"
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>

static const char *jpegPath = "DCIM/CAP00000.jpeg";
static const char *rawPath = "DCIM/CAP00000.raw";
static const char *srPath = "DCIM/CAP00000.sr.jpg";
static const char *videoPath = "DCIM/CAP00000.mjpeg";
static const char *logPath = "DCIM/CAP00000.t.csv";
static const std::string jpeg(12223, 'J'), raw(76800, 'R');
static uint64_t available = 64 * 1024 * 1024;
static int mode, queryError;

extern "C" int fstatvfs(int fd, struct statvfs *out) noexcept(noexcept(::fstatvfs(fd, out)))
{
    assert(fd >= 0);
    if (queryError)
    {
        errno = queryError;
        return -1;
    }
    *out = {};
    out->f_flag = mode;
    out->f_bsize = 512;
    out->f_frsize = 1024;
    out->f_bavail = available / 1024;
    out->f_bfree = out->f_bavail + 32; // Not all blocks are user-available.
    return 0;
}

// One-shot faults are scoped to this test thread and leave production code intact.
static thread_local ssize_t (*writeHook)(int, const void *, size_t);
static thread_local int (*syncHook)(int);
extern "C" ssize_t write(int fd, const void *data, size_t size)
{
    const auto hook = writeHook;
    writeHook = nullptr;
    return hook ? hook(fd, data, size) : syscall(SYS_write, fd, data, size);
}

extern "C" int fsync(int fd)
{
    const auto hook = syncHook;
    syncHook = nullptr;
    return hook ? hook(fd) : static_cast<int>(syscall(SYS_fsync, fd));
}

static void save(const char *path, const std::string &data = "host")
{
    const int fd = open(path, O_EXCL | O_CREAT | O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size()));
    assert(close(fd) == 0);
}

enum class RollbackSwap { None, BeforeMove, BeforeUnlink };
static thread_local RollbackSwap rollbackSwap;

extern "C" int renameat2(int from, const char *name, int to, const char *dest, unsigned flags) noexcept
{
    if (rollbackSwap == RollbackSwap::BeforeMove && !strcmp(name, "CAP00000.jpeg"))
    {
        rollbackSwap = RollbackSwap::None;
        assert(unlink(jpegPath) == 0);
        save(jpegPath);
    }
    return static_cast<int>(syscall(SYS_renameat2, from, name, to, dest, flags));
}

extern "C" int unlinkat(int fd, const char *name, int flags) noexcept(noexcept(::unlinkat(fd, name, flags)))
{
    if (rollbackSwap == RollbackSwap::BeforeUnlink && !flags && !strcmp(name, "CAP00000.jpeg"))
    {
        rollbackSwap = RollbackSwap::None;
        // A partial write can be discarded only from private storage.
        assert(access(jpegPath, F_OK) != 0);
        save(jpegPath);
    }
    return static_cast<int>(syscall(SYS_unlinkat, fd, name, flags));
}

static std::string contents(const char *path)
{
    std::ifstream in(path, std::ios::binary);
    assert(in);
    return {std::istreambuf_iterator<char>(in), {}};
}

static void overwrite(const char *path)
{
    const int fd = open(path, O_WRONLY);
    assert(fd >= 0 && pwrite(fd, "HOST", 4, 0) == 4 && close(fd) == 0);
}

static void emptyAlbum()
{
    assert(access(jpegPath, F_OK) != 0 && access(rawPath, F_OK) != 0 && access(videoPath, F_OK) != 0);
}

static int handles()
{
    DIR *entries = opendir("/proc/self/fd");
    assert(entries);
    int count = 0;
    while (readdir(entries))
        ++count;
    assert(closedir(entries) == 0);
    return count;
}

static CaptureTarget reserve()
{
    assert(readFiles("DCIM"));
    auto target = allocateCaptureTarget();
    assert(target && target.current() && target.base == "DCIM/CAP00000");
    return target;
}

static void capacity()
{
    const auto target = reserve();
    StorageError error;
    const auto capacity = available;
    available = (UINT64_C(8) << 30);
    auto info = storageInfo("DCIM");
    assert(info.checkedMs && info.availableBytes == available && info.error == StorageError::None);
    mode = ST_RDONLY;
    assert(!writeCapturePair(target, raw, jpeg, &error) && error == StorageError::ReadOnly);
    mode = 0;
    available = StorageReserveBytes + raw.size() + jpeg.size() - 1;
    assert(!writeCapturePair(target, raw, jpeg, &error) && error == StorageError::Full);
    available = StorageReserveBytes;
    assert(!writePhoto(target, jpeg.data(), jpeg.size(), &error) && error == StorageError::Full);
    available = capacity;
    queryError = EIO;
    assert(!writeCapturePair(target, raw, jpeg, &error) && error == StorageError::IO);
    queryError = 0;
    emptyAlbum();
    assert(writeCapturePair(target, raw, jpeg, &error) && error == StorageError::None);
    assert(contents(jpegPath) == jpeg && contents(rawPath) == raw);
    assert(!writePhoto(target, "new", 3, &error) && error == StorageError::Changed);
    assert(unlink(jpegPath) == 0 && unlink(rawPath) == 0);
    puts("PASS exact pair budget, large cards, read-only, capacity query failure and original contents");
}

static bool swapOnVerify;
extern "C" int __real_close(int);
extern "C" int __wrap_close(int fd)
{
    if (swapOnVerify && (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY)
    {
        struct stat st, expected;
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && !stat(jpegPath, &expected) &&
            st.st_dev == expected.st_dev && st.st_ino == expected.st_ino)
        {
            swapOnVerify = false;
            assert(rename("DCIM", "old") == 0 && mkdir("DCIM", 0700) == 0);
            save(jpegPath);
        }
    }
    return __real_close(fd);
}

static void changes()
{
    const auto target = reserve();
    StorageError error;
    for (auto *late : {jpegPath, rawPath, videoPath, logPath, srPath})
    {
        save(late);
        assert(!writeCapturePair(target, raw, jpeg, &error) && error == StorageError::Changed);
        assert(contents(late) == "host" && unlink(late) == 0);
        emptyAlbum();
    }
    assert(symlink("missing", rawPath) == 0);
    assert(!writePhoto(target, "jpg", 3, &error) && error == StorageError::Changed);
    assert(unlink(rawPath) == 0 && symlink(".", "alias") == 0);
    assert(!writePhoto("alias/DCIM/test", "jpg", 3, &error));
    assert(!writePhoto("DCIM/../test", "jpg", 3, &error));
    assert(unlink("alias") == 0);

    // Replace the directory after the raw write and before JPEG creation.
    syncHook = [](int) {
        assert(rename("DCIM", "old") == 0 && mkdir("DCIM", 0700) == 0);
        save(rawPath);
        return 0;
    };
    assert(!writeCapturePair(target, raw, jpeg, &error) && error == StorageError::Changed);
    assert(!syncHook && contents(rawPath) == "host" && access(jpegPath, F_OK) != 0);
    assert(unlink(rawPath) == 0 && rmdir("DCIM") == 0 && rename("old", "DCIM") == 0);
    emptyAlbum();

    // A swap during JPEG read-back must not publish success on the wrong card.
    swapOnVerify = true;
    assert(!writeCapturePair(target, raw, jpeg, &error) && error == StorageError::Changed);
    assert(!swapOnVerify && contents(jpegPath) == "host" && unlink(jpegPath) == 0);
    assert(rmdir("DCIM") == 0 && rename("old", "DCIM") == 0);
    emptyAlbum();

    // A new JPEG arrives between the two parts. The host file must survive.
    syncHook = [](int) { save(jpegPath); return 0; };
    assert(!writeCapturePair(target, raw, jpeg, &error) && error == StorageError::Changed);
    assert(contents(jpegPath) == "host" && unlink(jpegPath) == 0);
    emptyAlbum();
    syncHook = [](int) { save(logPath); return 0; };
    assert(!writeCapturePair(target, raw, jpeg, &error) && error == StorageError::Changed);
    assert(contents(logPath) == "host" && unlink(logPath) == 0);
    emptyAlbum();
    syncHook = [](int) {
        syncHook = [](int) { overwrite(rawPath); return 0; };
        return 0;
    };
    assert(!writeCapturePair(target, raw, jpeg, &error) && error == StorageError::Changed);
    assert(!syncHook && contents(rawPath) == "HOST" + raw.substr(4) && unlink(rawPath) == 0);
    emptyAlbum();
    puts("PASS no parent traversal, late companions, card swap and modified RAW preserved on rollback");
}

static ssize_t shortWrite(int fd, const void *data, size_t size)
{
    assert(size > 123);
    const auto n = syscall(SYS_write, fd, data, 123);
    writeHook = [](int, const void *, size_t) -> ssize_t { errno = ENOSPC; return -1; };
    return n;
}

static void superPhotoErrors()
{
    const auto target = reserve();
    PhotoReceipt receipt;
    assert(writeCapturePair(target, raw, jpeg, nullptr, &receipt));
    auto extra = [&] { return appendSuperPhoto(receipt, jpeg.data(), jpeg.size()); };
    const auto capacity = available;
    available = StorageReserveBytes + jpeg.size() - 1;
    assert(!extra() && access(srPath, F_OK) != 0);
    available = capacity;
    writeHook = shortWrite;
    assert(!extra() && !writeHook && access(srPath, F_OK) != 0);
    syncHook = [](int) { errno = EIO; return -1; };
    assert(!extra() && !syncHook && access(srPath, F_OK) != 0);
    assert(contents(jpegPath) == jpeg && contents(rawPath) == raw);
    assert(extra() && contents(srPath) == jpeg && !extra());
    assert(unlink(srPath) == 0);
    syncHook = [](int) {
        assert(rename("DCIM", "old") == 0 && mkdir("DCIM", 0700) == 0);
        save(srPath);
        return 0;
    };
    assert(!extra() && !syncHook && contents(srPath) == "host");
    assert(unlink(srPath) == 0 && rmdir("DCIM") == 0 && rename("old", "DCIM") == 0);
    assert(contents(jpegPath) == jpeg && contents(rawPath) == raw);
    assert(unlink(jpegPath) == 0 && unlink(rawPath) == 0);
    emptyAlbum();
    puts("PASS SR space, short write, sync error, collision and card swap preserve first exposure");
}

static void writeErrors()
{
    const auto target = reserve();
    StorageError error;
    auto shot = [&] { return writePhoto(target, jpeg.data(), jpeg.size(), &error); };
    writeHook = shortWrite;
    assert(!shot() && !writeHook && error == StorageError::Full);
    emptyAlbum();
    writeHook = [](int fd, const void *data, size_t size) {
        const auto n = shortWrite(fd, data, size);
        overwrite(jpegPath);
        return n;
    };
    assert(!shot() && !writeHook && error == StorageError::Full);
    assert(contents(jpegPath) == "HOST" + jpeg.substr(4, 119) && unlink(jpegPath) == 0);
    writeHook = [](int fd, const void *data, size_t size) {
        const auto n = syscall(SYS_write, fd, data, size);
        overwrite(jpegPath);
        return static_cast<ssize_t>(n);
    };
    assert(!shot() && !writeHook && error == StorageError::Changed);
    assert(contents(jpegPath) == "HOST" + jpeg.substr(4) && unlink(jpegPath) == 0);
    syncHook = [](int) { errno = EROFS; return -1; };
    assert(!shot() && error == StorageError::ReadOnly);
    emptyAlbum();
    syncHook = [](int) {
        assert(unlink(jpegPath) == 0);
        save(jpegPath);
        errno = EIO;
        return -1;
    };
    assert(!shot() && contents(jpegPath) == "host" && unlink(jpegPath) == 0);
    syncHook = [](int) {
        syncHook = [](int) { errno = EIO; return -1; };
        return 0;
    };
    assert(!shot() && !syncHook && error == StorageError::IO);
    emptyAlbum();
    writeHook = [](int, const void *, size_t) -> ssize_t { errno = EINTR; return -1; };
    syncHook = [](int) { errno = EINTR; return -1; };
    assert(shot() && contents(jpegPath) == jpeg && unlink(jpegPath) == 0);
    for (auto when : {RollbackSwap::BeforeMove, RollbackSwap::BeforeUnlink})
    {
        writeHook = shortWrite;
        rollbackSwap = when;
        assert(!shot() && !writeHook && error == StorageError::Full);
        assert(rollbackSwap == RollbackSwap::None);
        assert(contents(jpegPath) == "host" && unlink(jpegPath) == 0);
        emptyAlbum();
    }
    puts("PASS foreign replacement before the rollback move or unlink is preserved");
    puts("PASS short write, external same-inode overwrite, sync failure, replacement and EINTR retry");
}

static void simultaneous()
{
    auto original = reserve();
    auto target = original;
    original = {};
    assert(target.current());
    std::atomic<unsigned> saved{0};
    std::thread writers[4];
    for (auto &worker : writers)
        worker = std::thread([&] { if (writeCapturePair(target, raw, jpeg)) ++saved; });
    for (auto &worker : writers)
        worker.join();
    assert(saved == 1 && contents(rawPath) == raw && contents(jpegPath) == jpeg);
    assert(unlink(rawPath) == 0 && unlink(jpegPath) == 0);
    puts("PASS one winner from four simultaneous captures targeting a shared reservation");
}

int main()
{
    char root[] = "/tmp/lithermal-storage-test-XXXXXX";
    assert(mkdtemp(root) && chdir(root) == 0 && mkdir("DCIM", 0700) == 0);
    const int before = handles();
    capacity();
    changes();
    writeErrors();
    superPhotoErrors();
    simultaneous();
    assert(handles() == before);
    assert(rmdir("DCIM") == 0 && chdir("/") == 0 && rmdir(root) == 0);
    return 0;
}
