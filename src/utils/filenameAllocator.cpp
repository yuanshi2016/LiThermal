#include "utils/filenameAllocator.h"
#include <bitset>
#include <cerrno>
#include <climits>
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
           a.st_size == b.st_size && a.st_nlink == b.st_nlink &&
           a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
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
        !inspectCapture(dir, shown.id, current) || current.files[GalleryCapture::Video].st_mode ||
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

int GalleryCapture::openPhotoDirectory(const char *directory) const
{
    const int dir = openDirectory(directory);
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
    const int id = shown.id;
    if (reader || id < 0 || id >= capacity || !active->visible[id])
        return false;
    const int fd = openIndexedDirectory();
    if (fd < 0)
        return false;

    // Preflight the entire displayed group before unlinking anything. A new, removed or
    // replaced companion also invalidates the confirmation, even if the JPEG is unchanged.
    GalleryCapture current;
    bool ok = inspectCapture(fd, id, current) && current.sameGroup(shown);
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
