#include "utils/thermalFiles.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <locale>
#include <memory>
#include <new>
#include <sstream>
#include <unistd.h>

namespace thermal
{
namespace
{
constexpr char csvFolder[] = "ThermalCSV";
constexpr int dirFlags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

struct Directory
{
    const int fd;
    explicit Directory(int fd) : fd(fd) {}
    Directory(const Directory &) = delete;
    ~Directory() { if (fd >= 0) close(fd); }
};

bool readRaw(int fd, Map &out)
{
    static_assert(sizeof(out.values) == RawBytes, "RAW plane and decoded map must have equal sizes");
    auto *data = reinterpret_cast<unsigned char *>(out.values);
    size_t used = 0;
    while (used < RawBytes)
    {
        const auto n = read(fd, data + used, RawBytes - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        used += n;
    }
    return true;
}

bool syncFile(int fd, bool directory = false)
{
    while (fsync(fd) != 0)
    {
        if (errno == EINTR)
            continue;
        // Some FAT implementations cannot sync a directory. File sync is mandatory.
        return directory && (errno == EINVAL || errno == EOPNOTSUPP);
    }
    return true;
}

bool writeBlock(int fd, const std::string &bytes, off_t &sent)
{
    size_t used = 0;
    while (used < bytes.size())
    {
        const auto n = write(fd, bytes.data() + used, bytes.size() - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        used += n;
        sent += n;
    }
    return true;
}

bool matchesBlock(int fd, const std::string &bytes, off_t &checked, off_t sent)
{
    char actual[4096];
    const size_t length = std::min(bytes.size(), static_cast<size_t>(sent - checked));
    size_t offset = 0;
    while (offset < length)
    {
        const auto n = pread(fd, actual, std::min(sizeof(actual), length - offset), checked + offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0 || memcmp(actual, bytes.data() + offset, n) != 0)
            return false;
        offset += n;
    }
    checked += length;
    return true;
}

template <typename Consumer>
bool renderRows(int id, const Map &current, Rect region, const GalleryCapture *reference,
                const Map *baseline, int refDx, int refDy, Consumer consume)
{
    char prefix[32];
    if (reference)
        snprintf(prefix, sizeof(prefix), "CAP%05d,CAP%05d,", id, reference->id);
    else
        snprintf(prefix, sizeof(prefix), "CAP%05d,,", id);

    // Use decimal points even on a host with a comma locale. Limit buffering
    // to 128 samples, including for very narrow regions and full-frame exports.
    std::ostringstream rows;
    rows.imbue(std::locale::classic());
    rows.precision(std::numeric_limits<float>::max_digits10);
    const bool shifted = refDx || refDy;
    rows << "source_id,reference_id,x,y,current_c,reference_c,current_minus_ref_c";
    if (shifted)
        rows << ",reference_x,reference_y";
    rows << "\r\n";
    int count = 0;
    for (int y = region.y; y < region.y + region.h; ++y)
    {
        for (int x = region.x; x < region.x + region.w; ++x)
        {
            const int i = y * Width + x;
            const double value = current.values[i];
            rows << prefix << x << ',' << y << ',' << value << ',';
            if (baseline)
            {
                const double ref = baseline->values[(y + refDy) * Width + x + refDx];
                rows << ref << ',' << value - ref;
                if (shifted)
                    rows << ',' << x + refDx << ',' << y + refDy;
            }
            else
                rows << ',';
            rows << "\r\n";
            ++count;
            if (count % 128 == 0 || count == region.w * region.h)
            {
                if (!rows || !consume(rows.str()))
                    return false;
                rows.str({});
            }
        }
    }
    return true;
}

bool sameEntry(int parent, const char *name, const struct stat &expected, bool directory)
{
    struct stat actual;
    if (fstatat(parent, name, &actual, AT_SYMLINK_NOFOLLOW) != 0 ||
        actual.st_dev != expected.st_dev || actual.st_ino != expected.st_ino)
        return false;
    if (directory)
        return S_ISDIR(actual.st_mode);
    return actual.st_mode == expected.st_mode && actual.st_nlink == 1 && actual.st_size == expected.st_size &&
           actual.st_mtim.tv_sec == expected.st_mtim.tv_sec &&
           actual.st_mtim.tv_nsec == expected.st_mtim.tv_nsec &&
           actual.st_ctim.tv_sec == expected.st_ctim.tv_sec &&
           actual.st_ctim.tv_nsec == expected.st_ctim.tv_nsec;
}

// A new file is visible to MTP even before the first fstat. Never treat
// its contents as ours solely on the strength of its name, size or inode.
class PendingCsv
{
    const int parent;
    char name[32];
    struct stat written{};
    bool published = false;

    int fd = -1;

public:
    PendingCsv(const PendingCsv &) = delete;

    PendingCsv(int parent, int id) : parent(parent)
    {
        // O_EXCL works on FAT and arbitrates simultaneous exports.
        for (int sequence = 1; sequence <= 9999; ++sequence)
        {
            snprintf(name, sizeof(name), "CAP%05d-%04d.csv", id, sequence);
            fd = openat(parent, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
            if (fd >= 0 || errno != EEXIST)
                break;
        }
    }

    template <typename Render>
    bool save(Render render)
    {
        if (fd < 0)
            return false;
        off_t sent = 0;
        bool ok = false;
        try
        {
            ok = render([&](const std::string &block) { return writeBlock(fd, block, sent); }) &&
                 syncFile(fd);
        }
        catch (const std::bad_alloc &)
        {
            // Check any bytes already written before attempting rollback.
        }

        struct stat info;
        if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_nlink != 1 || info.st_size != sent)
            return false;

        // Regenerate bounded blocks from the immutable maps. On a short write,
        // only the exact prefix actually accepted by write() is ours to remove.
        off_t checked = 0;
        if (sent)
        {
            render([&](const std::string &block) {
                return matchesBlock(fd, block, checked, sent) && checked < sent;
            });
            if (checked != sent)
                return false;
        }
        written = info;
        const int result = close(fd);
        fd = -1;
        return ok && result == 0;
    }

    bool publish(std::string &filename)
    {
        if (!sameEntry(parent, name, written, false))
            return false;
        filename = std::string(csvFolder) + "/" + name;
        published = true;
        return true;
    }

    ~PendingCsv()
    {
        if (fd >= 0)
            close(fd);
        // MTP may have replaced or moved the output while it was syncing.
        if (!published && written.st_mode &&
            sameEntry(parent, name, written, false) && unlinkat(parent, name, 0) == 0)
            syncFile(parent, true);
    }
};

bool sourceMatches(const char *directory, const GalleryCapture &shown, const Map &map, Map &scratch)
{
    // A FAT timestamp may not change between two writes. Validate the pixels as
    // well as the group identity before labelling this export with its source ID.
    return loadMap(directory, shown, scratch) &&
           memcmp(map.values, scratch.values, sizeof(map.values)) == 0;
}
} // namespace

bool loadMap(const char *directory, const GalleryCapture &shown, Map &out)
{
    const int fd = shown.files[GalleryCapture::Raw].st_size == RawBytes ?
                   openGalleryRaw(directory, shown) : -1;
    bool ok = fd >= 0 && readRaw(fd, out);
    if (fd >= 0 && close(fd) != 0)
        ok = false;
    // decode supports in-place conversion. Reuse the caller's storage instead
    // of putting a second 76,800-byte plane on the worker's small stack.
    ok = ok && galleryCaptureMatches(directory, shown);
    return decode(ok ? out.values : nullptr, RawBytes, out);
}

bool matchesMap(const char *directory, const GalleryCapture &shown, const Map &map)
{
    std::unique_ptr<Map> scratch(new (std::nothrow) Map);
    return scratch && sourceMatches(directory, shown, map, *scratch);
}

bool exportCsv(const char *directory, const GalleryCapture &shown, const Map &current, Rect region,
               const GalleryCapture *reference, const Map *baseline, std::string &filename,
               int refDx, int refDy)
{
    filename.clear();
    Stats stats;
    if ((reference == nullptr) != (baseline == nullptr) ||
        (reference && (reference->id == shown.id || !shown.sameDirectory(*reference))) ||
        !measure(current, region, stats))
        return false;
    // Bound the shifts before adding them, including INT_MIN/MAX callers.
    if ((!reference && (refDx || refDy)) ||
        refDx < -region.x || refDx > Width - region.w - region.x ||
        refDy < -region.y || refDy > Height - region.h - region.y)
        return false;
    std::unique_ptr<Map> scratch(new (std::nothrow) Map);
    const auto sourcesMatch = [&] {
        return sourceMatches(directory, shown, current, *scratch) &&
               (!reference || sourceMatches(directory, *reference, *baseline, *scratch));
    };
    if (!scratch || !sourcesMatch())
        return false;

    // Pin both directories before creation. A card or subdirectory swap must
    // never redirect creation or cleanup through a newly resolved pathname.
    Directory album(shown.openPhotoDirectory(directory));
    if (album.fd < 0 || (mkdirat(album.fd, csvFolder, 0755) != 0 && errno != EEXIST))
        return false;
    Directory output(openat(album.fd, csvFolder, dirFlags));
    struct stat folder;
    if (output.fd < 0 || fstat(output.fd, &folder) != 0 || folder.st_dev != shown.directoryDevice)
        return false;

    PendingCsv file(output.fd, shown.id);
    try
    {
        const auto render = [&](auto consume) {
            return renderRows(shown.id, current, region, reference, baseline, refDx, refDy, consume);
        };
        return file.save(render) && syncFile(output.fd, true) && syncFile(album.fd, true) &&
               sourcesMatch() && sameEntry(album.fd, csvFolder, folder, true) && file.publish(filename);
    }
    catch (const std::bad_alloc &)
    {
        return false;
    }
}
} // namespace thermal
