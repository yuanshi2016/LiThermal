// Linux-only. No camera, board paths or LVGL required.
#include "utils/filenameAllocator.h"
#include <cassert>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

// Inject failures only for synchronous deletion tests. The normal paths use
// the real Linux syscalls, including exclusive rename of a staged entry.
enum class Fault
{
    None, Full, LastMove, Sync, LastErase, Conflict, Legacy, LegacyFail, LegacyFat,
    FinalSync, FinalCollision, VideoErase, LegacyConflict
};
static Fault fault;
static unsigned syncs;
static bool restoring, stageRemoved;
static constexpr char cover[] = "CAP00012.jpeg";

static void replaceCover(int directory)
{
    const int other = openat(directory, cover, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(other >= 0 && write(other, "new", 3) == 3 && close(other) == 0);
}

extern "C" int mkdirat(int fd, const char *name, mode_t mode) noexcept(noexcept(::mkdirat(fd, name, mode)))
{
    if (fault == Fault::Full && !strncmp(name, ".lt-del-", 8))
    {
        errno = ENOSPC;
        return -1;
    }
    return static_cast<int>(syscall(SYS_mkdirat, fd, name, mode));
}

extern "C" int renameat2(int from, const char *name, int to, const char *dest, unsigned flags) noexcept
{
    assert(flags == 1); // RENAME_NOREPLACE
    if (fault == Fault::Legacy || fault == Fault::LegacyFail || fault == Fault::LegacyFat ||
        fault == Fault::LegacyConflict)
    {
        errno = ENOSYS;
        return -1;
    }
    if (fault == Fault::LastMove && !strcmp(name, cover))
    {
        errno = ENOSPC;
        return -1;
    }
    if (fault == Fault::Conflict && restoring && !strcmp(name, cover))
    {
        // Race the final restore after the public vacancy check.
        replaceCover(to);
    }
    return static_cast<int>(syscall(SYS_renameat2, from, name, to, dest, flags));
}

extern "C" int linkat(int from, const char *name, int to, const char *dest, int flags)
    noexcept(noexcept(::linkat(from, name, to, dest, flags)))
{
    if (fault == Fault::LegacyFat)
    {
        errno = EPERM;
        return -1;
    }
    if (fault == Fault::LegacyConflict && restoring && !strcmp(name, cover))
        replaceCover(to);
    return static_cast<int>(syscall(SYS_linkat, from, name, to, dest, flags));
}

extern "C" int unlinkat(int fd, const char *name, int flags) noexcept(noexcept(::unlinkat(fd, name, flags)))
{
    if (!flags && !strcmp(name, cover) && !restoring &&
        (fault == Fault::LastErase || fault == Fault::Conflict ||
         fault == Fault::LegacyFail || fault == Fault::LegacyFat || fault == Fault::LegacyConflict))
    {
        restoring = true;
        errno = EIO;
        return -1;
    }
    if (!flags && fault == Fault::VideoErase && !strcmp(name, "CAP00012.mjpeg"))
    {
        // The largest part is last. Exercise restoration of all three
        // already-unlinked companions from their open descriptors.
        struct stat info;
        for (const char *path : {"CAP00012.jpeg", "CAP00012.raw", "CAP00012.t.csv"})
            assert(fstatat(fd, path, &info, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT);
        restoring = true;
        errno = EIO;
        return -1;
    }
    const int result = static_cast<int>(syscall(SYS_unlinkat, fd, name, flags));
    if (!result && flags == AT_REMOVEDIR &&
        (fault == Fault::FinalSync || fault == Fault::FinalCollision))
        stageRemoved = true;
    return result;
}

extern "C" int fsync(int fd)
{
    if (fault == Fault::Sync && ++syncs == 2)
    {
        errno = EIO;
        return -1;
    }
    if (stageRemoved)
    {
        stageRemoved = false;
        if (fault == Fault::FinalSync)
        {
            errno = EIO;
            return -1;
        }
        assert(fault == Fault::FinalCollision);
        replaceCover(fd); // Public JPEG arrives while the last directory sync is pending.
    }
    return static_cast<int>(syscall(SYS_fsync, fd));
}

static std::string name(int id)
{
    char buffer[20];
    snprintf(buffer, sizeof(buffer), "CAP%05d", id);
    return buffer;
}

static void createFile(const std::string &path)
{
    const int fd = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0);
    assert(write(fd, "old", 3) == 3);
    assert(close(fd) == 0);
}

static void removeFile(const std::string &path)
{
    assert(unlink(path.c_str()) == 0);
}

static void checkOldFile(const std::string &path)
{
    char data[4]{};
    const int fd = open(path.c_str(), O_RDONLY);
    assert(fd >= 0 && read(fd, data, sizeof(data)) == 3 && std::string(data) == "old");
    assert(close(fd) == 0);
}

static void checkReplacement()
{
    char value[4]{};
    const int other = open(cover, O_RDONLY);
    assert(other >= 0 && read(other, value, sizeof(value)) == 3 && !strcmp(value, "new"));
    assert(close(other) == 0);
}

static GalleryCapture snapshot(int id, const char *directory = ".")
{
    GalleryCapture shown;
    const int fd = openGalleryMedia(directory, id, false, shown);
    if (fd >= 0)
        assert(close(fd) == 0);
    return shown;
}

static bool removeCapture(int id)
{
    return deleteGalleryCapture(snapshot(id));
}

static void checkAllocation(const std::string &dir, int id)
{
    const auto target = allocateCaptureTarget();
    assert(target && target.directoryFd() >= 0 && dir + "/" + name(id) == target.base);
}

static void fileTests(const std::string &dir)
{
    assert(!readFiles(nullptr) && !readFiles("") && !readFiles("not-a-directory"));
    assert(!allocateNewFilename());
    const std::vector<std::string> junk = {
        "nodot", "CAP", "CAP1.jpeg", "CAP0000.jpeg", "CAP000000.jpeg", "CAP100000.jpeg",
        "CAP-0001.jpeg", "CAP+0001.jpeg", "CAP12 34.jpeg", "CAP0000a.jpeg", "cap00000.jpeg",
        "CAP00000.JPG", "CAP00000.JPEG", "CAP00000.jpg", "CAP00000.unknown", "CAP00000.jpeg.tmp",
        "CAP00012.jpeg.bak", "CAP00012.raw.old", "CAP00012.txt", "CAP00012.*", "CAP00012.",
        "CAP00012.csv", "CAP00012.t.csv.bak", "CAP00012.t.CSV",
        "CAP00000", "CAP00000mjpeg", "CAP999999999999999999999999999999.jpeg",
        "CAP00001." + std::string(240, 'x')};
    for (const auto &file : junk)
        createFile(file);
    assert(readFiles(dir.c_str()));
    assert(getTotalImages() == 0 && getLastImageID() == 0);
    assert(getNextImage(INT_MAX) == -1 && getPrevImage(INT_MIN) == -1);
    assert(!removeCapture(0) && !removeCapture(-1) && !removeCapture(100000));

    for (const auto *file : {"CAP00000.jpeg", "CAP00000.raw", "CAP00001.raw", "CAP00002.mjpeg",
                             "CAP00012.jpeg", "CAP00012.mjpeg", "CAP99999.jpeg"})
        createFile(file);
    assert(mkdir("CAP00003.jpeg", 0700) == 0);
    assert(mkfifo("CAP00004.jpeg", 0600) == 0);
    assert(symlink("CAP00000.jpeg", "CAP00005.jpeg") == 0);
    assert(readFiles(dir.c_str()) && getTotalImages() == 3);
    assert(getNextImage(INT_MIN) == 0 && getNextImage(0) == 12 && getNextImage(12) == 99999);
    assert(getNextImage(99999) == 0 && getNextImage(INT_MAX) == 0);
    assert(getPrevImage(INT_MAX) == 99999 && getPrevImage(0) == 99999 && getPrevImage(99999) == 12);
    assert(getPrevImage(12) == 0 && getPrevImage(INT_MIN) == 99999);
    assert(!removeCapture(1) && !removeCapture(2) && getLastImageID() == 6);

    // Files can arrive after scanning. Check companions and dangling links.
    createFile("CAP00006.raw");
    createFile("CAP00007.mjpeg");
    createFile("CAP00008.jpeg");
    assert(mkdir("CAP00009.raw", 0700) == 0);
    assert(symlink("absent", "CAP00010.jpeg") == 0);
    createFile("CAP00011.sr.jpg");
    checkAllocation(dir, 13);
    removeFile("CAP00011.sr.jpg");
    assert(getTotalImages() == 3);
    assert(beginGalleryScan(dir.c_str()) && galleryIndexBusy());
    assert(scanGalleryBatch(1) == GalleryScan::Reading);
    assert(!allocateNewFilename() && !removeCapture(12));
    cancelGalleryScan();
    assert(!galleryIndexBusy() && getTotalImages() == 3 && getLastImageID() == 14);
    assert(!readFiles("CAP00000.jpeg") && getTotalImages() == 3);
    assert(symlink(".", "alias") == 0 && !readFiles("alias"));
    removeFile("alias");

    // A conflicting companion must not cause partial deletion of the other files.
    assert(mkdir("CAP00012.raw", 0700) == 0 && !removeCapture(12));
    assert(rmdir("CAP00012.raw") == 0);
    assert(symlink("CAP00001.raw", "CAP00012.raw") == 0 && !removeCapture(12));
    removeFile("CAP00012.raw");
    checkOldFile("CAP00012.mjpeg");
    checkOldFile("CAP00012.jpeg");
    assert(getTotalImages() == 3 && removeCapture(12));
    assert(getTotalImages() == 2 && !removeCapture(12));
    assert(access("CAP00012.jpeg", F_OK) != 0 && access("CAP00012.mjpeg", F_OK) != 0);
    removeFile("CAP00000.jpeg");
    assert(!removeCapture(0));
    checkOldFile("CAP00000.raw");
    createFile("CAP00000.jpeg");
    assert(removeCapture(0) && access("CAP00000.raw", F_OK) != 0);
    assert(getTotalImages() == 1 && getPrevImage(99999) == 99999 && getNextImage(99999) == 99999);
    assert(removeCapture(99999) && getTotalImages() == 0);
    for (const auto &file : junk)
    {
        checkOldFile(file);
        removeFile(file);
    }
    for (const auto *file : {"CAP00001.raw", "CAP00002.mjpeg", "CAP00006.raw", "CAP00007.mjpeg", "CAP00008.jpeg"})
    {
        checkOldFile(file);
        removeFile(file);
    }
    for (const auto *file : {"CAP00004.jpeg", "CAP00005.jpeg", "CAP00010.jpeg"})
        removeFile(file);
    assert(rmdir("CAP00003.jpeg") == 0 && rmdir("CAP00009.raw") == 0);

    assert(mkdir("album", 0700) == 0);
    createFile("album/CAP00012.jpeg");
    assert(readFiles("album"));
    const auto oldAlbum = snapshot(12, "album");
    const auto queued = allocateCaptureTarget();
    assert(queued && queued.current() && queued.base == "album/CAP00013");
    assert(oldAlbum.id == 12);
    assert(beginGalleryScan("album") && scanGalleryBatch(1) == GalleryScan::Reading);
    assert(rename("album", "previous") == 0 && mkdir("album", 0700) == 0);
    createFile("album/CAP00012.jpeg");
    StorageError error;
    assert(!queued.current() && !writePhoto(queued, "jpeg", 4, &error) && error == StorageError::Changed);
    assert(access("album/CAP00013.jpeg", F_OK) != 0 && access("previous/CAP00013.jpeg", F_OK) != 0);
    assert(scanGalleryBatch(32) == GalleryScan::Failed && !galleryIndexBusy());
    assert(!deleteGalleryCapture(oldAlbum));
    assert(!allocateNewFilename() && galleryIndexBusy());
    assert(scanGalleryBatch(32) == GalleryScan::Complete);
    checkAllocation("album", 13);
    assert(!deleteGalleryCapture(oldAlbum));
    for (const char *folder : {"album", "previous"})
    {
        const auto file = std::string(folder) + "/CAP00012.jpeg";
        checkOldFile(file);
        removeFile(file);
        assert(rmdir(folder) == 0);
    }
    assert(readFiles(dir.c_str()) && !getTotalImages());
    puts("PASS gallery names, orphan files, live collisions, navigation and exact deletion");
}

static void changedFileTests(const std::string &dir)
{
    createFile("CAP00000.t.csv");
    assert(readFiles(dir.c_str()) && !getTotalImages() && getLastImageID() == 1);
    createFile("CAP00000.jpeg");
    assert(readFiles(dir.c_str()) && !removeCapture(0));
    checkOldFile("CAP00000.t.csv");
    removeFile("CAP00000.t.csv");
    removeFile("CAP00000.jpeg");
    const char *files[] = {"CAP00012.jpeg", "CAP00012.mjpeg", "CAP00012.raw", "CAP00012.t.csv"};
    for (const auto *path : files)
        createFile(path);
    assert(readFiles(dir.c_str()));
    for (const auto *path : files)
    {
        // Same name and size, new inode between rendering and confirmation.
        const auto shown = snapshot(12);
        assert(shown.id == 12);
        const int log = openGalleryTimeline(".", shown);
        assert(log >= 0 && close(log) == 0);
        createFile("incoming");
        assert(rename("incoming", path) == 0);
        assert(openGalleryTimeline(".", shown) < 0);
        assert(!deleteGalleryCapture(shown) && getTotalImages() == 1);
        for (const auto *file : files)
            checkOldFile(file);
    }
    auto shown = snapshot(12);
    const timespec oldTime[2] = {{1000000000, 0}, {1000000000, 0}};
    assert(utimensat(AT_FDCWD, files[0], oldTime, 0) == 0);
    assert(!deleteGalleryCapture(shown)); // In-place change, still the same inode.
    shown = snapshot(12);
    removeFile(files[1]);
    assert(!deleteGalleryCapture(shown)); // Companion removed.
    shown = snapshot(12);
    createFile(files[1]);
    assert(!deleteGalleryCapture(shown)); // Companion added.
    assert(link(files[1], "alias") == 0 && !removeCapture(12));
    removeFile("alias"); // Never delete a group with an aliased companion.
    for (const auto *file : files)
        checkOldFile(file);
    assert(removeCapture(12) && getTotalImages() == 0);
    assert(access("CAP00012.t.csv", F_OK) != 0);
    puts("PASS gallery rejects changed covers and companions and rescans a replacement directory");
}

static GalleryWork completed()
{
    for (int i = 0; i < 10000; ++i)
    {
        const auto result = pollGalleryWork();
        if (result != GalleryWork::Pending)
            return result;
        usleep(1000);
    }
    assert(false);
    return GalleryWork::Pending;
}

static std::string recoveryFolder()
{
    DIR *list = opendir(".");
    assert(list);
    std::string result;
    while (const auto *entry = readdir(list))
        if (!strncmp(entry->d_name, ".lt-del-", 8))
        {
            assert(result.empty());
            result = entry->d_name;
        }
    assert(closedir(list) == 0);
    return result;
}

static void failedVideoDelete(const std::string &dir)
{
    createFile(cover);
    createFile("CAP00012.mjpeg");
    createFile("CAP00012.t.csv");
    std::vector<unsigned char> data(76800);
    for (size_t i = 0; i < data.size(); ++i)
        data[i] = static_cast<unsigned char>(i * 31 + i / 4096);
    const int fd = open("CAP00012.raw", O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, data.data(), data.size()) == ssize_t(data.size()) && close(fd) == 0);
    assert(readFiles(dir.c_str()));
    restoring = false;
    fault = Fault::VideoErase;
    assert(!removeCapture(12) && restoring);
    fault = Fault::None;
    checkOldFile(cover);
    checkOldFile("CAP00012.mjpeg");
    checkOldFile("CAP00012.t.csv");
    std::vector<unsigned char> copy(data.size() + 1);
    const int input = open("CAP00012.raw", O_RDONLY);
    assert(input >= 0 && read(input, copy.data(), copy.size()) == ssize_t(data.size()) && close(input) == 0);
    assert(!memcmp(copy.data(), data.data(), data.size()) && recoveryFolder().empty());
    assert(removeCapture(12));
    puts("PASS last video unlink failed and all unlinked companions were restored byte-for-byte");
}

static void restoreCollision(const std::string &dir, Fault action)
{
    const char *raw = "CAP00012.raw";
    createFile(cover);
    createFile(raw);
    assert(readFiles(dir.c_str()));
    restoring = false;
    fault = action;
    assert(!removeCapture(12) && restoring);
    fault = Fault::None;
    checkReplacement();
    const auto recovered = recoveryFolder();
    assert(!recovered.empty() && access(raw, F_OK) != 0);
    checkOldFile(recovered + "/" + cover);
    checkOldFile(recovered + "/" + raw);
    // A later scan and deletion must not consume old recovery folders.
    assert(readFiles(dir.c_str()) && getTotalImages() == 1 && removeCapture(12));
    checkOldFile(recovered + "/" + cover);
    checkOldFile(recovered + "/" + raw);
    removeFile(recovered + "/" + cover);
    removeFile(recovered + "/" + raw);
    assert(rmdir(recovered.c_str()) == 0);
}

static void stagedDeletionTests(const std::string &dir)
{
    const char *raw = "CAP00012.raw";
    createFile(cover);
    createFile(raw);
    assert(readFiles(dir.c_str()));
    for (auto action : {Fault::Full, Fault::LastMove, Fault::Sync, Fault::LastErase, Fault::LegacyFail})
    {
        syncs = 0;
        restoring = false;
        fault = action;
        assert(!removeCapture(12));
        fault = Fault::None;
        checkOldFile(cover);
        checkOldFile(raw);
        assert(recoveryFolder().empty() && getTotalImages() == 1);
    }

    // Old FAT has neither no-replace rename nor hard links. On failure the
    // staged data must remain accessible under the original base names.
    restoring = false;
    fault = Fault::LegacyFat;
    assert(!removeCapture(12));
    fault = Fault::None;
    auto recovered = recoveryFolder();
    assert(!recovered.empty() && access(raw, F_OK) != 0 && access(cover, F_OK) != 0);
    for (auto *path : {raw, static_cast<const char *>(cover)})
    {
        checkOldFile(recovered + "/" + path);
        assert(rename((recovered + "/" + path).c_str(), path) == 0);
    }
    assert(rmdir(recovered.c_str()) == 0);
    fault = Fault::Legacy;
    assert(removeCapture(12) && recoveryFolder().empty());
    fault = Fault::None;
    puts("PASS full card, staged sync and partial deletion failures, legacy rename and recoverable FAT fallback");

    failedVideoDelete(dir);
    restoreCollision(dir, Fault::Conflict);
    restoreCollision(dir, Fault::LegacyConflict);
    puts("PASS no overwrite on restore collision and no reuse of interrupted recovery folders");

    for (auto action : {Fault::FinalSync, Fault::FinalCollision})
    {
        createFile(cover);
        assert(readFiles(dir.c_str()));
        fault = action;
        assert(!removeCapture(12) && !stageRemoved);
        fault = Fault::None;
        assert(recoveryFolder().empty() && getTotalImages() == 1);
        assert(readFiles(dir.c_str()));
        if (action == Fault::FinalCollision)
        {
            checkReplacement();
            assert(getTotalImages() == 1 && removeCapture(12));
        }
        assert(getTotalImages() == 0);
    }
    puts("PASS final directory sync failure and last-minute collision trigger a rescan");
}

static void workerTests(const std::string &dir)
{
    assert(!galleryIndexBusy() && getTotalImages() == 0);
    assert(symlink(".", "redirect") == 0);
    assert(queueGalleryScan("redirect/album", nullptr));
    assert(completed() == GalleryWork::ScanFailed && access("album", F_OK) != 0);
    removeFile("redirect");
    assert(queueGalleryScan("album", nullptr) && completed() == GalleryWork::Updated);
    createFile("album/CAP00009.jpeg");
    assert(queueGalleryScan("album", nullptr) && completed() == GalleryWork::Updated);
    assert(queueGalleryScan("album", nullptr) && completed() == GalleryWork::Unchanged);
    assert(getImagePosition(9) == 1 && !getImagePosition(-1) && !getImagePosition(100000));
    const auto old = snapshot(9, "album");
    createFile("new");
    assert(rename("new", "album/CAP00009.jpeg") == 0);
    assert(queueGalleryDelete(old) && galleryIndexBusy());
    assert(!queueGalleryScan(dir.c_str(), nullptr) && !queueGalleryDelete(old));
    assert(!stopGalleryWork() && stopGalleryWork() && !galleryIndexBusy());
    checkOldFile("album/CAP00009.jpeg");
    assert(getTotalImages() == 1 && queueGalleryDelete(snapshot(9, "album")));
    cancelGalleryScan(); // A confirmed delete must finish even during exit.
    assert(galleryIndexBusy() && stopGalleryWork() && !getTotalImages());
    assert(rmdir("album") == 0 && readFiles(dir.c_str()));
    puts("PASS worker shutdown preserves confirmed deletes and reports stale confirmations once");
}

static void largeDirectoryTests(const std::string &dir)
{
    constexpr int count = 4096;
    assert(readFiles(dir.c_str()));
    for (int i = 0; i < count; ++i)
        createFile(name(i) + ".jpeg");
    assert(!allocateNewFilename() && galleryIndexBusy());
    assert(getLastImageID() == 8); // Bounded live checks, then a batched rescan.
    assert(scanGalleryBatch(64) == GalleryScan::Reading);
    cancelGalleryScan();
    for (int i = 0; i < 10; ++i)
    {
        assert(beginGalleryScan(dir.c_str()) && scanGalleryBatch(128) == GalleryScan::Reading);
        cancelGalleryScan();
        assert(getTotalImages() == 0);
    }
    assert(beginGalleryScan(dir.c_str()));
    unsigned batches = 0;
    GalleryScan result;
    do
    {
        assert(getTotalImages() == 0);
        result = scanGalleryBatch(64);
        ++batches;
    } while (result == GalleryScan::Reading);
    assert(result == GalleryScan::Complete && batches >= 64 && getTotalImages() == count);
    assert(beginGalleryScan(dir.c_str()) && scanGalleryBatch(1) == GalleryScan::Reading);
    createFile("CAP09000.jpeg");
    assert(scanGalleryBatch(8192) == GalleryScan::Failed && getTotalImages() == count);
    for (int i = 0; i < 100; ++i)
    {
        assert(queueGalleryScan(dir.c_str(), nullptr));
        assert(pollGalleryWork() == GalleryWork::Pending);
        assert(!allocateCaptureTarget() && getTotalImages() == count);
        cancelGalleryScan();
        assert(!galleryIndexBusy());
    }
    assert(queueGalleryScan(dir.c_str(), nullptr) && completed() == GalleryWork::Updated);
    assert(getTotalImages() == count + 1 && getImagePosition(9000) == count + 1);
    assert(queueGalleryDelete(snapshot(9000)) && completed() == GalleryWork::Deleted);
    assert(getTotalImages() == count && stopGalleryWork());
    // Rebuild after deleting a noncontiguous highest entry.
    assert(readFiles(dir.c_str()));
    checkAllocation(dir, count);
    for (int i = 0; i < count; ++i)
        removeFile(name(i) + ".jpeg");

    // Exercise all 100000 slots without storing 100000 files on disk.
    createFile("CAP00042.jpeg");
    assert(readFiles(dir.c_str()));
    for (int i = 43; i < 100000; ++i)
        checkAllocation(dir, i);
    for (int i = 0; i < 42; ++i)
        checkAllocation(dir, i);
    assert(getLastImageID() == 100000 && !allocateNewFilename());
    assert(removeCapture(42));
    checkAllocation(dir, 42);
    assert(!allocateNewFilename());
    assert(readFiles(dir.c_str()) && getLastImageID() == 0);
    puts("PASS gallery batched scans, cancellation, full namespace and recycled slot");
}

int main()
{
    char dir[] = "/tmp/lithermal gallery-XXXXXX";
    assert(mkdtemp(dir) && chdir(dir) == 0);
    fileTests(dir);
    changedFileTests(dir);
    stagedDeletionTests(dir);
    workerTests(dir);
    largeDirectoryTests(dir);
    assert(chdir("/") == 0 && rmdir(dir) == 0);
    assert(!allocateNewFilename());
    return 0;
}
