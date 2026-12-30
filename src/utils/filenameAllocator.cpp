#include "utils/filenameAllocator.h"
#include "mediaStage.h"
#include "systemTuning.h"
#include <atomic>
#include <bitset>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace
{
constexpr int capacity = 100000;
// Move the cover last so an incomplete staging operation can be recovered.
const char *const extensions[] = {".raw", SuperPhotoSuffix, RecordingTimelineSuffix, ".mjpeg", ".jpeg"};
static_assert(sizeof(extensions) / sizeof(extensions[0]) == GalleryCapture::Count, "Missing capture extension");

struct GalleryIndex
{
    std::bitset<capacity> occupied;
    std::bitset<capacity> visible;
    std::string directory;
    dev_t device = 0;
    ino_t inode = 0;
    void (*requestRescan)() = nullptr;
    int total = 0;
    int next = 0;
};

// Readers on the UI thread always see the last complete index. A worker builds
// the next pair of bitmaps separately, including when a scan is cancelled.
GalleryIndex active;

int parseId(const char *name, bool &cover)
{
    if (strncmp(name, "CAP", 3) != 0)
        return -1;
    int id = 0;
    for (int i = 3; i < 8; ++i)
    {
        if (name[i] < '0' || name[i] > '9')
            return -1;
        id = id * 10 + name[i] - '0';
    }
    cover = strcmp(name + 8, ".jpeg") == 0;
    for (const char *extension : extensions)
        if (strcmp(name + 8, extension) == 0)
            return id;
    return -1;
}

void indexEntry(GalleryIndex &index, DIR *reader, const dirent &entry)
{
    bool cover;
    const int id = parseId(entry.d_name, cover);
    if (id < 0)
        return;
    // Even orphan companions, directories and links block creation of a matching filename.
    index.occupied.set(id);
    if (id >= index.next)
        index.next = id + 1;
    if (!cover || index.visible[id])
        return;

    // Avoid a lookup for every ordinary directory entry on large cards.
    if (entry.d_type == DT_UNKNOWN)
    {
        struct stat info;
        if (fstatat(dirfd(reader), entry.d_name, &info, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(info.st_mode))
            return;
    }
    else if (entry.d_type != DT_REG)
        return;
    index.visible.set(id);
    ++index.total;
}

int openVerifiedDirectory(const char *path, dev_t device, ino_t inode)
{
    const int fd = openStorageDirectory(path);
    if (fd < 0)
        return -1;
    struct stat info;
    if (fstat(fd, &info) == 0 && info.st_dev == device && info.st_ino == inode)
        return fd;
    close(fd);
    return -1;
}

void rescanDirectory()
{
    if (active.requestRescan)
        active.requestRescan();
    else if (!active.directory.empty())
        beginGalleryScan(active.directory.c_str());
}

std::string captureName(int id)
{
    char name[16];
    snprintf(name, sizeof(name), "CAP%05d", id);
    return name;
}

// A normal read can change atime. Size, mtime and ctime also catch in-place edits.
bool sameAfterMove(const struct stat &a, const struct stat &b)
{
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_mode == b.st_mode &&
           a.st_size == b.st_size && a.st_nlink == b.st_nlink &&
           a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec;
}

bool sameFile(const struct stat &a, const struct stat &b)
{
    return sameAfterMove(a, b) &&
           a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

void partName(char (&name)[16], int id, int part)
{
    snprintf(name, sizeof(name), "CAP%05d%s", id, extensions[part]);
}

bool inspectCapture(int dir, int id, GalleryCapture &capture)
{
    struct stat parent;
    if (fstat(dir, &parent) != 0)
        return false;
    capture.directoryDevice = parent.st_dev;
    capture.directoryInode = parent.st_ino;
    for (int i = 0; i < GalleryCapture::Count; ++i)
    {
        char name[16];
        partName(name, id, i);
        struct stat info;
        if (fstatat(dir, name, &info, AT_SYMLINK_NOFOLLOW) == 0)
            capture.files[i] = info;
        else if (errno != ENOENT)
            return false;
    }
    if (!S_ISREG(capture.files[GalleryCapture::Cover].st_mode))
        return false;
    capture.id = id;
    return true;
}

// Bind the identity used for confirmation to the descriptor actually decoded.
int openPart(int dir, const GalleryCapture &capture, int part)
{
    char name[16];
    partName(name, capture.id, part);
    const int fd = openat(dir, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    struct stat info;
    if (fd >= 0 && (fstat(fd, &info) != 0 || !sameFile(info, capture.files[part])))
    {
        close(fd);
        return -1;
    }
    return fd;
}

bool matchesPhoto(int dir, const GalleryCapture &shown)
{
    GalleryCapture current;
    if (shown.id < 0 || shown.id >= capacity || shown.files[GalleryCapture::Video].st_mode ||
        shown.files[GalleryCapture::Timeline].st_mode || !inspectCapture(dir, shown.id, current) ||
        current.files[GalleryCapture::Video].st_mode || current.files[GalleryCapture::Timeline].st_mode ||
        !current.sameDirectory(shown))
        return false;
    for (auto part : {GalleryCapture::Cover, GalleryCapture::Raw})
    {
        const auto &file = current.files[part];
        if (!S_ISREG(file.st_mode) || file.st_nlink != 1 || file.st_dev != current.directoryDevice ||
            !sameFile(file, shown.files[part]))
            return false;
    }
    return true;
}

int navigate(int current, int step)
{
    if (!active.total)
        return -1;
    if (current < 0 || current >= capacity)
        current = step > 0 ? capacity - 1 : 0;
    do
    {
        current += step;
        if (current == capacity)
            current = 0;
        else if (current < 0)
            current = capacity - 1;
    } while (!active.visible[current]);
    return current;
}

struct DirectoryScan
{
    std::unique_ptr<GalleryIndex> index;
    DIR *reader = nullptr;
    struct stat original{};

    ~DirectoryScan() { cancel(); }

    void cancel()
    {
        if (reader)
            closedir(reader);
        reader = nullptr;
        index.reset();
    }

    bool begin(const char *directory, void (*requestRescan)())
    {
        if (!directory || !*directory)
            return false;
        index.reset(new GalleryIndex);
        index->directory = directory;
        index->requestRescan = requestRescan;
        const int fd = openStorageDirectory(directory);
        if (fd < 0)
            return false;
        if (fstat(fd, &original) != 0 || !(reader = fdopendir(fd)))
        {
            close(fd);
            return false;
        }
        index->device = original.st_dev;
        index->inode = original.st_ino;
        return true;
    }

    GalleryScan readBatch(unsigned maxEntries)
    {
        if (!reader)
            return GalleryScan::Failed;
        for (unsigned i = 0; i < maxEntries; ++i)
        {
            errno = 0;
            const dirent *entry = readdir(reader);
            if (entry)
            {
                indexEntry(*index, reader, *entry);
                continue;
            }
            const bool ok = errno == 0;
            const int result = closedir(reader);
            reader = nullptr;
            if (!ok || result != 0)
                return GalleryScan::Failed;

            // An import or a directory replacement during iteration can yield
            // a mixed listing. Reopen the entire path without following links.
            const int fd = openVerifiedDirectory(index->directory.c_str(), index->device, index->inode);
            if (fd < 0)
                return GalleryScan::Failed;
            struct stat finalInfo;
            const bool stable = fstat(fd, &finalInfo) == 0 && sameFile(original, finalInfo);
            close(fd);
            return stable ? GalleryScan::Complete : GalleryScan::Failed;
        }
        return GalleryScan::Reading;
    }
};

DirectoryScan synchronous;

bool indexed(const GalleryCapture &shown)
{
    return shown.id >= 0 && shown.id < capacity && active.visible[shown.id] &&
           shown.directoryDevice == active.device && shown.directoryInode == active.inode;
}

// Only unlink inside a new, private directory. Keep each displayed inode
// pinned through the move so a late replacement cannot pass as the original.
struct Removal : MediaStage
{
    struct Part
    {
        char name[16]{};
        int pinned = -1;
        struct stat staged{};
        bool moved = false, removed = false;
    };
    Part parts[GalleryCapture::Count];

    bool prepare(const GalleryCapture &shown)
    {
        GalleryCapture current;
        if (!inspectCapture(album, shown.id, current) || !current.sameGroup(shown) ||
            (current.files[GalleryCapture::Timeline].st_mode && !current.hasVideo()) ||
            (current.files[GalleryCapture::SuperPhoto].st_mode &&
             (current.hasVideo() || !current.files[GalleryCapture::Raw].st_mode)))
            return false;
        for (int i = 0; i < GalleryCapture::Count; ++i)
        {
            auto &p = parts[i];
            partName(p.name, shown.id, i);
            const auto &file = current.files[i];
            if (!file.st_mode)
                continue;
            if (file.st_nlink != 1 || file.st_dev != current.directoryDevice ||
                (p.pinned = openPart(album, shown, i)) < 0)
                return false;
        }

        return beginStage(shown.id);
    }

    bool moveGroup(const GalleryCapture &shown)
    {
        for (int i = 0; i < GalleryCapture::Count; ++i)
        {
            auto &p = parts[i];
            if (p.pinned < 0)
                continue;
            struct stat info;
            if (fstatat(album, p.name, &info, AT_SYMLINK_NOFOLLOW) != 0 || !sameFile(info, shown.files[i]))
                return false;
            if (!take(p.name))
                return false;
            p.moved = true;
            // A rename can update ctime. Check the moved entry against both
            // the pinned descriptor and the pre-rename measurement.
            if (fstat(p.pinned, &p.staged) != 0 || !sameAfterMove(p.staged, shown.files[i]) ||
                fstatat(stage, p.name, &info, AT_SYMLINK_NOFOLLOW) != 0 || !sameFile(info, p.staged))
                return false;
        }
        return syncDirectory(stage) && syncDirectory(album);
    }

    bool publicNamesFree() const
    {
        for (const auto &p : parts)
            if (!absent(album, p.name))
                return false;
        return true;
    }

    bool verifyGroup() const
    {
        if (!stageAttached() || !publicNamesFree())
            return false;
        for (const auto &p : parts)
        {
            struct stat info;
            if (p.moved && !p.removed &&
                (fstatat(stage, p.name, &info, AT_SYMLINK_NOFOLLOW) != 0 || !sameFile(info, p.staged)))
                return false;
        }
        return true;
    }

    bool commit()
    {
        // Delete the potentially large video last. A failed later unlink can
        // still recover smaller companions from their open file descriptors.
        for (auto i : {GalleryCapture::Raw, GalleryCapture::SuperPhoto, GalleryCapture::Timeline,
                       GalleryCapture::Cover, GalleryCapture::Video})
        {
            auto &p = parts[i];
            if (!p.moved)
                continue;
            if (!verifyGroup() || unlinkat(stage, p.name, 0) != 0)
                return false;
            p.removed = true;
        }
        return true;
    }

    // Failure path only. Recreate a previously unlinked sibling in private,
    // with bounded memory, before trying to publish it back to the album.
    bool recover(const Part &p) const
    {
        const int fd = openat(stage, p.name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                              p.staged.st_mode & 0777);
        if (fd < 0)
            return false;
        char buffer[4096];
        off_t offset = 0;
        while (offset < p.staged.st_size)
        {
            const auto n = pread(p.pinned, buffer, sizeof(buffer), offset);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0 || n > p.staged.st_size - offset)
                break;
            ssize_t written = 0;
            while (written < n)
            {
                const auto part = write(fd, buffer + written, n - written);
                if (part < 0 && errno == EINTR)
                    continue;
                if (part <= 0)
                    break;
                written += part;
            }
            if (written != n || !mediaBytesMatch(fd, offset, buffer, n))
                break;
            offset += n;
        }
        StorageError error;
        const bool ok = offset == p.staged.st_size && syncStorage(fd, error);
        return close(fd) == 0 && ok;
    }

    void restore() const
    {
        // If another capture has already claimed a moved name, keep the
        // staged group together. Never attach stale RAW to a replacement JPEG.
        bool complete = true;
        for (const auto &p : parts)
            if (p.moved && ((p.removed && !recover(p)) || !absent(album, p.name)))
                complete = false;
        if (!complete)
            return;
        // Publish the cover first. A replacement JPEG must not acquire the
        // previous capture's RAW, log or video if it wins the restore race.
        for (int i = GalleryCapture::Count - 1; i >= 0; --i)
            if (parts[i].moved && !putBack(parts[i].name))
                break;
    }

    bool finish()
    {
        bool ok = true;
        for (auto &p : parts)
            if (p.pinned >= 0 && close(p.pinned) != 0)
                ok = false;
        const bool done = finishStage() && publicNamesFree();
        return close(album) == 0 && done && ok;
    }
};

bool albumCurrent(const char *directory, const GalleryCapture &shown)
{
    const int fd = openVerifiedDirectory(directory, shown.directoryDevice, shown.directoryInode);
    return fd >= 0 && close(fd) == 0;
}

bool eraseFiles(const char *directory, const GalleryCapture &shown)
{
    Removal job;
    job.album = openVerifiedDirectory(directory, shown.directoryDevice, shown.directoryInode);
    if (job.album < 0)
        return false;
    bool ok = job.prepare(shown) && job.moveGroup(shown) && albumCurrent(directory, shown) && job.commit();
    if (!ok && job.stage >= 0)
        job.restore();
    return job.finish() && ok && albumCurrent(directory, shown);
}

void removeFromIndex(int id)
{
    active.occupied.reset(id);
    active.visible.reset(id);
    --active.total;
    if (active.next == id + 1)
        active.next = id;
}

// A late-mounted card may need the same directory setup as at boot.
bool createAlbum(const std::string &path)
{
    const auto slash = path.rfind('/');
    const auto leaf = path.substr(slash + 1);
    if (leaf.empty() || leaf == "." || leaf == "..")
        return false;
    const auto parent = slash == std::string::npos ? "." : path.substr(0, slash ? slash : 1);
    const int fd = openStorageDirectory(parent.c_str());
    if (fd < 0)
        return false;
    const bool ok = mkdirat(fd, leaf.c_str(), 0755) == 0 || errno == EEXIST;
    close(fd);
    return ok;
}

// One I/O owner handles both scans and deletions. No worker access to the active
// index, LVGL objects or the camera. Cancellation discards an obsolete result
// even if its final readdir was still blocked when the user left the album.
class GalleryIO
{
    struct Request
    {
        std::string directory;
        void (*rescan)() = nullptr;
        GalleryCapture shown;
    };

    std::thread worker;
    std::mutex mutex;
    std::condition_variable wake;
    std::atomic<bool> cancelled{false};
    bool scheduled = false, pending = false, stopping = false;
    Request request;
    std::unique_ptr<GalleryIndex> complete;
    GalleryWork result = GalleryWork::Pending;

    std::unique_ptr<GalleryIndex> scan(const Request &job)
    {
        for (int attempt = 0; attempt < 2 && !cancelled; ++attempt)
        {
            DirectoryScan next;
            if (!next.begin(job.directory.c_str(), job.rescan) &&
                (errno != ENOENT || !createAlbum(job.directory) || !next.begin(job.directory.c_str(), job.rescan)))
                break;
            while (!cancelled)
            {
                const auto state = next.readBatch(32);
                if (state == GalleryScan::Complete)
                    return std::move(next.index);
                if (state == GalleryScan::Failed)
                    break; // One retry for an MTP import that finished during the scan.
            }
        }
        return {};
    }

    void run()
    {
        tuneBackgroundThread();
        std::unique_lock<std::mutex> lock(mutex);
        for (;;)
        {
            wake.wait(lock, [this] { return pending || stopping; });
            if (!pending)
                return;
            Request job = std::move(request);
            pending = false;
            cancelled = false;
            lock.unlock();

            const bool deleting = job.shown.id >= 0;
            bool erased = false;
            std::unique_ptr<GalleryIndex> listing;
            if (deleting)
                erased = eraseFiles(job.directory.c_str(), job.shown);
            else
            {
                try { listing = scan(job); }
                catch (const std::bad_alloc &) {} // A failed scan leaves the previous index intact.
            }
            lock.lock();
            if (cancelled)
                continue;
            complete = std::move(listing);
            if (deleting)
                result = erased ? GalleryWork::Deleted : GalleryWork::DeleteFailed;
            else
                result = complete ? GalleryWork::Updated : GalleryWork::ScanFailed;
        }
    }

public:
    // Main-thread state. Scans are dispatched on the first poll so a camera
    // writer still completing a reservation can finish before enumeration.
    bool busy = false;
    int deletingId = -1;

    bool queue(const char *directory, void (*rescan)(), const GalleryCapture &shown = {})
    {
        if (busy || synchronous.reader || !directory || !*directory)
            return false;
        try
        {
            Request job{directory, rescan, shown};
            if (!worker.joinable())
                worker = std::thread(&GalleryIO::run, this);
            std::lock_guard<std::mutex> lock(mutex);
            request = std::move(job);
            busy = true;
            deletingId = shown.id;
            result = GalleryWork::Pending;
            scheduled = deletingId < 0;
            if (!scheduled)
            {
                pending = true;
                wake.notify_one();
            }
            return true;
        }
        catch (const std::system_error &) { return false; }
        catch (const std::bad_alloc &) { return false; }
    }

    void cancelScan()
    {
        if (!busy || deletingId >= 0)
            return;
        std::lock_guard<std::mutex> lock(mutex);
        cancelled = true;
        scheduled = pending = busy = false;
        complete.reset();
        request = {};
    }

    GalleryWork poll()
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!busy)
            return GalleryWork::ScanFailed;
        if (result == GalleryWork::Pending)
        {
            if (scheduled)
            {
                scheduled = false;
                pending = true;
                wake.notify_one();
            }
            return result;
        }
        if (result == GalleryWork::Updated)
        {
            if (active.device == complete->device && active.inode == complete->inode &&
                active.visible == complete->visible)
                result = GalleryWork::Unchanged;
            active = std::move(*complete);
            complete.reset();
        }
        else if (result == GalleryWork::Deleted)
            removeFromIndex(deletingId);
        busy = false;
        deletingId = -1;
        return result;
    }

    bool stop()
    {
        if (!worker.joinable())
            return true;
        cancelScan();
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            wake.notify_one();
        }
        worker.join();
        stopping = false;
        // A confirmed deletion is never cancelled, including on power-off.
        return deletingId < 0 || poll() == GalleryWork::Deleted;
    }

    ~GalleryIO() { stop(); }
} io;
} // namespace

bool beginGalleryScan(const char *directory, void (*requestRescan)())
{
    if (io.busy)
        return false;
    synchronous.cancel();
    return synchronous.begin(directory, requestRescan);
}

GalleryScan scanGalleryBatch(unsigned maxEntries)
{
    const auto result = synchronous.readBatch(maxEntries);
    if (result == GalleryScan::Complete)
        active = std::move(*synchronous.index);
    if (result != GalleryScan::Reading)
        synchronous.cancel();
    return result;
}

void cancelGalleryScan()
{
    synchronous.cancel();
    io.cancelScan();
}

bool galleryIndexBusy()
{
    return io.busy || synchronous.reader;
}

bool queueGalleryScan(const char *directory, void (*requestRescan)())
{
    return io.queue(directory, requestRescan);
}

bool queueGalleryDelete(const GalleryCapture &shown)
{
    return indexed(shown) && io.queue(active.directory.c_str(), nullptr, shown);
}

GalleryWork pollGalleryWork()
{
    return io.poll();
}

bool stopGalleryWork()
{
    cancelGalleryScan();
    return io.stop();
}

bool readFiles(const char *directory)
{
    if (!beginGalleryScan(directory))
        return false;
    GalleryScan state;
    do
        state = scanGalleryBatch(1024);
    while (state == GalleryScan::Reading);
    return state == GalleryScan::Complete;
}

int getTotalImages()
{
    return active.total;
}

int getLastImageID()
{
    int id = active.next;
    for (int n = 0; n < capacity; ++n, ++id)
    {
        if (id == capacity)
            id = 0;
        if (!active.occupied[id])
            return id;
    }
    return capacity;
}

int getNextImage(int current)
{
    return navigate(current, 1);
}

int getPrevImage(int current)
{
    return navigate(current, -1);
}

int getImagePosition(int id)
{
    if (id < 0 || id >= capacity || !active.visible[id])
        return 0;
    int position = 1;
    for (int i = 0; i < id; ++i)
        position += active.visible[i];
    return position;
}

CaptureTarget allocateCaptureTarget()
{
    if (galleryIndexBusy())
        return {};
    const int fd = openVerifiedDirectory(active.directory.c_str(), active.device, active.inode);
    if (fd < 0)
    {
        rescanDirectory();
        return {};
    }

    // Check late additions, but don't synchronously walk a whole newly imported album.
    // Writers still use O_EXCL at creation.
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        const int id = getLastImageID();
        if (id == capacity)
        {
            close(fd);
            return {};
        }
        const auto base = captureName(id);
        bool occupied = false;
        for (const char *extension : extensions)
        {
            const auto name = base + extension;
            struct stat info;
            if (fstatat(fd, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0)
            {
                occupied = true;
                break;
            }
            if (errno != ENOENT)
            {
                close(fd);
                return {};
            }
        }
        active.occupied.set(id);
        active.next = id + 1;
        if (!occupied)
        {
            CaptureTarget result(active.directory + "/" + base);
            if (!result.pin(fd))
                return {};
            return result;
        }
    }
    close(fd);
    rescanDirectory();
    return {};
}

const char *allocateNewFilename()
{
    static std::string result;
    result = allocateCaptureTarget().base;
    return result.empty() ? nullptr : result.c_str();
}

int openGalleryMedia(const char *directory, int id, bool fullscreen, GalleryCapture &capture)
{
    capture = {};
    if (id < 0 || id >= capacity)
        return -1;
    const int dir = openStorageDirectory(directory);
    if (dir < 0)
        return -1;
    int fd = -1;
    if (inspectCapture(dir, id, capture))
        fd = openPart(dir, capture, fullscreen && capture.hasVideo() ? GalleryCapture::Video : GalleryCapture::Cover);
    close(dir);
    if (fd < 0)
        capture.id = -1;
    return fd;
}

bool GalleryCapture::sameGroup(const GalleryCapture &other) const
{
    if (id < 0 || id != other.id || !sameDirectory(other))
        return false;
    for (int i = 0; i < Count; ++i)
        if ((files[i].st_mode && !S_ISREG(files[i].st_mode)) || !sameFile(files[i], other.files[i]))
            return false;
    return true;
}

bool GalleryCapture::sameVideo(const GalleryCapture &other) const
{
    // An unavailable optional log must not prevent an old MJPEG from looping.
    return id >= 0 && id == other.id && hasVideo() && sameDirectory(other) &&
           sameFile(files[Video], other.files[Video]) && sameFile(files[Cover], other.files[Cover]);
}

int GalleryCapture::openPhotoDirectory(const char *directory) const
{
    const int dir = openStorageDirectory(directory);
    if (dir >= 0 && !matchesPhoto(dir, *this))
    {
        close(dir);
        return -1;
    }
    return dir;
}

int openGalleryRaw(const char *directory, const GalleryCapture &shown)
{
    const int dir = shown.openPhotoDirectory(directory);
    if (dir < 0)
        return -1;
    const int fd = openPart(dir, shown, GalleryCapture::Raw);
    close(dir);
    return fd;
}

int openGallerySuperPhoto(const char *directory, const GalleryCapture &shown)
{
    const auto &extra = shown.files[GalleryCapture::SuperPhoto];
    if (!S_ISREG(extra.st_mode) || extra.st_nlink != 1 || extra.st_dev != shown.directoryDevice)
        return -1;
    const int dir = shown.openPhotoDirectory(directory);
    if (dir < 0)
        return -1;
    const int fd = openPart(dir, shown, GalleryCapture::SuperPhoto);
    close(dir);
    return fd;
}

int openGalleryTimeline(const char *directory, const GalleryCapture &shown)
{
    const auto &log = shown.files[GalleryCapture::Timeline];
    if (shown.id < 0 || shown.id >= capacity || !shown.hasVideo() || !S_ISREG(log.st_mode) ||
        log.st_nlink != 1 || log.st_dev != shown.directoryDevice)
        return -1;
    const int dir = openStorageDirectory(directory);
    if (dir < 0)
        return -1;
    GalleryCapture current;
    int fd = -1;
    if (inspectCapture(dir, shown.id, current) && current.sameGroup(shown))
        fd = openPart(dir, shown, GalleryCapture::Timeline);
    close(dir);
    return fd;
}

bool galleryCaptureMatches(const char *directory, const GalleryCapture &shown)
{
    const int dir = shown.openPhotoDirectory(directory);
    if (dir < 0)
        return false;
    close(dir);
    return true;
}

bool deleteGalleryCapture(const GalleryCapture &shown)
{
    if (galleryIndexBusy() || !indexed(shown) || !eraseFiles(active.directory.c_str(), shown))
        return false;
    removeFromIndex(shown.id);
    return true;
}
