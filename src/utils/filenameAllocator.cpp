#include "utils/filenameAllocator.h"
#include <bitset>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace
{
constexpr int capacity = 100000;
// Remove the cover last. If deleting a companion fails, the user can still see the capture.
const char *const extensions[] = {".raw", ".mjpeg", ".jpeg"};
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

// A partial or cancelled scan must never discard reservations from the last complete one.
GalleryIndex indexes[2];
GalleryIndex *active = &indexes[0];
GalleryIndex *pending = &indexes[1];
DIR *reader = nullptr;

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
    const bool known = cover || strcmp(name + 8, ".raw") == 0 || strcmp(name + 8, ".mjpeg") == 0;
    return known ? id : -1;
}

void indexEntry(const dirent &entry)
{
    bool cover;
    const int id = parseId(entry.d_name, cover);
    if (id < 0)
        return;
    // Even orphan companions, directories and links block creation of a matching filename.
    pending->occupied.set(id);
    if (id >= pending->next)
        pending->next = id + 1;
    if (!cover || pending->visible[id])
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
    pending->visible.set(id);
    ++pending->total;
}

int openDirectory(const char *path)
{
    if (!path || !*path)
        return -1;
    return open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
}

int openIndexedDirectory()
{
    const int fd = openDirectory(active->directory.c_str());
    if (fd < 0)
        return -1;
    struct stat info;
    if (fstat(fd, &info) == 0 && info.st_dev == active->device && info.st_ino == active->inode)
        return fd;
    close(fd);
    return -1;
}

void rescanDirectory()
{
    if (active->requestRescan)
        active->requestRescan();
    else if (!active->directory.empty())
        beginGalleryScan(active->directory.c_str());
}

std::string captureName(int id)
{
    char name[16];
    snprintf(name, sizeof(name), "CAP%05d", id);
    return name;
}

// A normal read can change atime. Size, mtime and ctime also catch in-place edits.
bool sameFile(const struct stat &a, const struct stat &b)
{
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_mode == b.st_mode &&
           a.st_size == b.st_size &&
           a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
           a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

bool inspectCapture(int dir, int id, GalleryCapture &capture)
{
    const auto base = captureName(id);
    for (int i = 0; i < GalleryCapture::Count; ++i)
    {
        const auto name = base + extensions[i];
        struct stat info;
        if (fstatat(dir, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0)
            capture.files[i] = info;
        else if (errno != ENOENT)
            return false;
    }
    if (!S_ISREG(capture.files[GalleryCapture::Cover].st_mode))
        return false;
    capture.id = id;
    return true;
}

int navigate(int current, int step)
{
    if (!active->total)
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
    } while (!active->visible[current]);
    return current;
}
} // namespace

bool beginGalleryScan(const char *directory, void (*requestRescan)())
{
    cancelGalleryScan();
    const int fd = openDirectory(directory);
    if (fd < 0)
        return false;
    struct stat info;
    if (fstat(fd, &info) != 0 || !(reader = fdopendir(fd)))
    {
        close(fd);
        return false;
    }
    pending->directory = directory;
    pending->device = info.st_dev;
    pending->inode = info.st_ino;
    pending->requestRescan = requestRescan;
    pending->occupied.reset();
    pending->visible.reset();
    pending->next = pending->total = 0;
    return true;
}

GalleryScan scanGalleryBatch(unsigned maxEntries)
{
    if (!reader)
        return GalleryScan::Failed;
    for (unsigned i = 0; i < maxEntries; ++i)
    {
        errno = 0;
        dirent *entry = readdir(reader);
        if (!entry)
        {
            const bool ok = errno == 0;
            const int result = closedir(reader);
            reader = nullptr;
            struct stat info;
            if (!ok || result != 0 || lstat(pending->directory.c_str(), &info) != 0 ||
                info.st_dev != pending->device || info.st_ino != pending->inode)
                return GalleryScan::Failed;
            std::swap(active, pending);
            return GalleryScan::Complete;
        }
        indexEntry(*entry);
    }
    return GalleryScan::Reading;
}

void cancelGalleryScan()
{
    if (reader)
        closedir(reader);
    reader = nullptr;
}

bool galleryIndexBusy()
{
    return reader != nullptr;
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
    return active->total;
}

int getLastImageID()
{
    int id = active->next;
    for (int n = 0; n < capacity; ++n, ++id)
    {
        if (id == capacity)
            id = 0;
        if (!active->occupied[id])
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

const char *allocateNewFilename()
{
    static std::string result;
    if (reader)
        return nullptr;
    const int fd = openIndexedDirectory();
    if (fd < 0)
    {
        rescanDirectory();
        return nullptr;
    }

    // Check late additions, but don't synchronously walk a whole newly imported album.
    // Writers still use O_EXCL at creation.
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        const int id = getLastImageID();
        if (id == capacity)
        {
            close(fd);
            return nullptr;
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
                return nullptr;
            }
        }
        active->occupied.set(id);
        active->next = id + 1;
        if (!occupied)
        {
            close(fd);
            result = active->directory + "/" + base;
            return result.c_str();
        }
    }
    close(fd);
    rescanDirectory();
    return nullptr;
}

int openGalleryMedia(const char *directory, int id, bool fullscreen, GalleryCapture &capture)
{
    capture = {};
    if (id < 0 || id >= capacity)
        return -1;
    const int dir = openDirectory(directory);
    if (dir < 0)
        return -1;
    int fd = -1;
    if (inspectCapture(dir, id, capture))
    {
        const int part = fullscreen && capture.hasVideo() ? GalleryCapture::Video : GalleryCapture::Cover;
        const auto name = captureName(id) + extensions[part];
        fd = openat(dir, name.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        // Bind the identity used for confirmation to the descriptor actually decoded.
        struct stat info;
        if (fd >= 0 && (fstat(fd, &info) != 0 || !sameFile(info, capture.files[part])))
        {
            close(fd);
            fd = -1;
        }
    }
    close(dir);
    if (fd < 0)
        capture.id = -1;
    return fd;
}

bool deleteGalleryCapture(const GalleryCapture &shown)
{
    const int id = shown.id;
    if (reader || id < 0 || id >= capacity || !active->visible[id])
        return false;
    const int fd = openIndexedDirectory();
    if (fd < 0)
        return false;

    // Preflight the entire displayed group before unlinking anything. A new, removed or
    // replaced companion also invalidates the confirmation, even if the JPEG is unchanged.
    GalleryCapture current;
    bool ok = inspectCapture(fd, id, current);
    for (int i = 0; ok && i < GalleryCapture::Count; ++i)
    {
        const auto &file = current.files[i];
        ok = (!file.st_mode || S_ISREG(file.st_mode)) && sameFile(file, shown.files[i]);
    }
    const auto base = captureName(id);
    for (int i = 0; ok && i < GalleryCapture::Count; ++i)
    {
        if (!current.files[i].st_mode)
            continue;
        const auto name = base + extensions[i];
        struct stat info;
        ok = fstatat(fd, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0 &&
             sameFile(info, shown.files[i]) && unlinkat(fd, name.c_str(), 0) == 0;
    }
    close(fd);
    if (!ok)
        return false;
    active->occupied.reset(id);
    active->visible.reset(id);
    --active->total;
    if (active->next == id + 1)
        active->next = id;
    return true;
}
