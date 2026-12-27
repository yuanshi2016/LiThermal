// Standalone Linux tests. Only files inside a fresh temporary album are used.
#include "utils/thermalFiles.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <memory>
#include <new>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

using namespace thermal;
constexpr char directory[] = "DCIM";
constexpr char cover[] = "DCIM/CAP00042.jpeg";
constexpr char raw[] = "DCIM/CAP00042.raw";
constexpr char video[] = "DCIM/CAP00042.mjpeg";
constexpr char referenceCover[] = "DCIM/CAP99999.jpeg";
constexpr char referenceRaw[] = "DCIM/CAP99999.raw";
constexpr char folder[] = "DCIM/ThermalCSV";
constexpr char first[] = "DCIM/ThermalCSV/CAP00042-0001.csv";
constexpr Rect full{0, 0, Width, Height};
constexpr Rect selection{3, 5, 3, 1};
const std::string header = "source_id,reference_id,x,y,current_c,reference_c,current_minus_ref_c\r\n";

// Interpose only in this test executable to simulate MTP changes at an exact
// point during a write. The hooks run in the caller's own worker thread.
static thread_local void (*afterWrite)(const void *, size_t);
extern "C" ssize_t write(int fd, const void *data, size_t size)
{
    const auto n = syscall(SYS_write, fd, data, size);
    if (afterWrite && n > 0)
    {
        const auto hook = afterWrite;
        afterWrite = nullptr;
        hook(data, static_cast<size_t>(n));
    }
    return n;
}

static thread_local int (*onSync)(int);
extern "C" int fsync(int fd)
{
    const auto hook = onSync;
    onSync = nullptr;
    return hook ? hook(fd) : static_cast<int>(syscall(SYS_fsync, fd));
}

static void save(const char *path, const std::string &data = "old")
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size()));
    assert(close(fd) == 0);
}

static std::string contents(const std::string &path)
{
    std::ifstream stream(path, std::ios::binary);
    assert(stream);
    return {std::istreambuf_iterator<char>(stream), {}};
}

static std::string plane(bool reference)
{
    std::string bytes(RawBytes, '\0');
    for (int y = 0; y < Height; ++y)
        for (int x = 0; x < Width; ++x)
        {
            const float value = 20 + x * .25f - y * .5f + (reference ? (x % 3 - 1) * 1.5f : 0);
            uint32_t bits;
            memcpy(&bits, &value, sizeof(bits));
            for (int b = 0; b < 4; ++b)
                bytes[(y * Width + x) * 4 + b] = static_cast<char>(bits >> (8 * b));
        }
    return bytes;
}

static GalleryCapture snapshot(int id = 42)
{
    GalleryCapture shown;
    int fd = openGalleryMedia(directory, id, false, shown);
    assert(fd >= 0 && close(fd) == 0 && shown.id == id);
    return shown;
}

static void reject(const GalleryCapture &shown, const char *path = directory)
{
    assert(!galleryCaptureMatches(path, shown) && openGalleryRaw(path, shown) < 0);
}

static void loading()
{
    std::unique_ptr<Map> map(new Map);
    const auto shown = snapshot();
    const int fd = openGalleryRaw(directory, shown);
    assert(fd >= 0 && (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY && close(fd) == 0);
    assert(loadMap("./DCIM/", shown, *map) && map->values[0] == 20);
    assert(matchesMap(directory, shown, *map));
    // A stale cached plane and unchanged file metadata, as with two same-size
    // writes within one FAT timestamp interval. Differ only at the last pixel.
    map->values[Width * Height - 1] += 1;
    assert(galleryCaptureMatches(directory, shown) && !matchesMap(directory, shown, *map));
    map->values[Width * Height - 1] -= 1;
    assert(matchesMap(directory, shown, *map));
    for (int id : {INT_MIN, -1, 100000, INT_MAX})
    {
        auto invalid = shown;
        invalid.id = id;
        reject(invalid);
    }
    reject(shown, nullptr);
    reject(shown, "DCIM/../DCIM");
    assert(symlink(".", "alias") == 0 && symlink(directory, "shortcut") == 0);
    reject(shown, "alias/DCIM");
    reject(shown, "shortcut/");
    assert(unlink("alias") == 0 && unlink("shortcut") == 0);
    assert(link(cover, "copy") == 0);
    reject(snapshot());
    assert(unlink("copy") == 0);
    const auto photo = snapshot();
    save(video);
    reject(photo);
    reject(snapshot());
    assert(unlink(video) == 0 && mkfifo(video, 0600) == 0);
    reject(snapshot());
    assert(unlink(video) == 0);
    save("incoming");
    assert(rename("incoming", cover) == 0);
    reject(photo);
    const auto changed = snapshot();
    save("incoming", plane(false));
    assert(rename("incoming", raw) == 0);
    reject(changed);
    assert(!matchesMap(directory, changed, *map)); // Same pixels, new file.
    const auto edited = snapshot();
    const timespec timestamp[2] = {{1000000000, 0}, {1000000000, 0}};
    assert(utimensat(AT_FDCWD, raw, timestamp, 0) == 0);
    reject(edited);

    assert(unlink(raw) == 0);
    reject(snapshot());
    assert(mkdir(raw, 0700) == 0);
    reject(snapshot());
    assert(rmdir(raw) == 0 && mkfifo(raw, 0600) == 0);
    reject(snapshot());
    assert(unlink(raw) == 0 && symlink("CAP99999.raw", raw) == 0);
    reject(snapshot());
    assert(unlink(raw) == 0 && link(referenceRaw, raw) == 0);
    reject(snapshot());
    assert(unlink(raw) == 0);
    auto corrupt = plane(false);
    corrupt.replace(RawBytes - 4, 4, "\x00\x00\xc0\x7f", 4); // Last sample is NaN.
    for (const auto &bad : {plane(false).substr(1), plane(false) + "x", corrupt})
    {
        save(raw, bad);
        map->values[0] = 25;
        assert(!loadMap(directory, snapshot(), *map));
        for (float value : map->values)
            assert(std::isnan(value));
        assert(unlink(raw) == 0);
    }
    save(raw, plane(false));
    // Change a valid raw sample on disk without replacing the file. Snapshot
    // its current timestamps to exercise a cache hit on every metadata field.
    const auto original = snapshot();
    assert(loadMap(directory, original, *map));
    const int host = open(raw, O_WRONLY);
    assert(host >= 0 && pwrite(host, "\x00\x00\x80\x3f", 4, RawBytes - 4) == 4 && close(host) == 0);
    const auto cached = snapshot();
    assert(cached.files[GalleryCapture::Raw].st_ino == original.files[GalleryCapture::Raw].st_ino);
    assert(galleryCaptureMatches(directory, cached) && !matchesMap(directory, cached, *map));
    assert(unlink(raw) == 0);
    save(raw, plane(false));
    puts("PASS RAW length, data validation, group identity, links and non-regular companions");
}

struct Photos
{
    GalleryCapture shown = snapshot(), reference = snapshot(99999);
    std::unique_ptr<Map> current{new Map}, baseline{new Map};
    Photos()
    {
        assert(loadMap(directory, shown, *current));
        assert(loadMap(directory, reference, *baseline));
    }
    bool compare(std::string &path, Rect region = selection, int dx = 0, int dy = 0) const
    {
        return exportCsv(directory, shown, *current, region, &reference, baseline.get(), path, dx, dy);
    }
};

static void fieldsAndCollisions()
{
    Photos p;
    std::string path = "old-result";
    assert(!p.compare(path, {1, 1, INT_MAX, 1}) && path.empty());
    assert(!exportCsv(directory, p.shown, *p.current, full, &p.reference, nullptr, path));
    assert(!exportCsv(directory, p.shown, *p.current, full, nullptr, p.baseline.get(), path));
    assert(!exportCsv(directory, p.shown, *p.current, full, &p.shown, p.current.get(), path));
    assert(!exportCsv(directory, p.shown, *p.baseline, selection, nullptr, nullptr, path));
    assert(symlink(".", "alias") == 0);
    assert(!exportCsv("alias/DCIM", p.shown, *p.current, selection, nullptr, nullptr, path));
    assert(unlink("alias") == 0 && access(folder, F_OK) != 0);
    p.baseline->values[0] += 1;
    assert(!p.compare(path));
    p.baseline->values[0] -= 1;
    assert(mkdir("elsewhere", 0700) == 0 && symlink("../elsewhere", folder) == 0);
    assert(!p.compare(path) && unlink(folder) == 0 && rmdir("elsewhere") == 0);
    save(folder);
    assert(!p.compare(path) && contents(folder) == "old" && unlink(folder) == 0);

    assert(mkdir(folder, 0700) == 0);
    save(first);
    const char *linkName = "DCIM/ThermalCSV/CAP00042-0002.csv";
    assert(symlink("../CAP00042.raw", linkName) == 0);
    assert(exportCsv(directory, p.shown, *p.current, {0, 119, 2, 1}, nullptr, nullptr, path));
    assert(path == "ThermalCSV/CAP00042-0003.csv");
    const auto output = "DCIM/" + path;
    assert(contents(output) == header + "CAP00042,,0,119,-39.5,,\r\nCAP00042,,1,119,-39.25,,\r\n");
    assert(unlink(output.c_str()) == 0);
    assert(p.compare(path) && output == "DCIM/" + path);
    assert(contents(output) == header + "CAP00042,CAP99999,3,5,18.25,16.75,1.5\r\n"
                                      "CAP00042,CAP99999,4,5,18.5,18.5,0\r\n"
                                      "CAP00042,CAP99999,5,5,18.75,20.25,-1.5\r\n");
    assert(contents(first) == "old" && contents(linkName) == plane(false));
    assert(readFiles(directory) && getTotalImages() == 2 && getLastImageID() == 0);
    assert(unlink(output.c_str()) == 0 && unlink(first) == 0 && unlink(linkName) == 0);
    puts("PASS CSV coordinates, signed deltas, empty fields, map pairing and collision handling");
}

static void shiftedReference()
{
    Photos p;
    std::string path;
    assert(!exportCsv(directory, p.shown, *p.current, selection, nullptr, nullptr, path, 1, 0));
    for (const int offset : {INT_MIN, INT_MAX})
    {
        assert(!p.compare(path, selection, offset, 0) && path.empty());
        assert(!p.compare(path, selection, 0, offset) && path.empty());
    }
    assert(!p.compare(path, full, 1, 0));
    assert(!p.compare(path, full, 0, -1));
    assert(!p.compare(path, {157, 117, 3, 3}, 1, 1));
    assert(!p.compare(path, {1, 1, 3, 3}, -2, -2));
    assert(access(first, F_OK) != 0);

    const auto shifted = header.substr(0, header.size() - 2) + ",reference_x,reference_y\r\n";
    assert(p.compare(path, selection, 1, -2));
    assert(contents(first) == shifted + "CAP00042,CAP99999,3,5,18.25,19.5,-1.25,4,3\r\n"
                                       "CAP00042,CAP99999,4,5,18.5,21.25,-2.75,5,3\r\n"
                                       "CAP00042,CAP99999,5,5,18.75,18.5,0.25,6,3\r\n");
    assert(unlink(first) == 0);
    assert(p.compare(path, {159, 0, 1, 1}, -1, 1));
    assert(contents(first) == shifted + "CAP00042,CAP99999,159,0,59.75,60.5,-0.75,158,1\r\n");
    assert(unlink(first) == 0);
    assert(p.compare(path, {0, 1, Width, Height - 1}, 0, -1));
    const auto csv = contents(first);
    assert(csv.find(shifted) == 0);
    assert(std::count(csv.begin(), csv.end(), '\n') == 1 + Width * (Height - 1));
    assert(csv.find("CAP00042,CAP99999,159,119,0.25,-0.75,1,159,118\r\n") != std::string::npos);
    assert(unlink(first) == 0);
    puts("PASS shifted reference coordinates, signed deltas and strict whole-ROI bounds");
}

// The kernel accepted the last bytes, but control has not yet returned to
// the exporter. Use a separate descriptor to change the same inode in place.
static void overwriteFirstBlock(const void *data, size_t size)
{
    if (std::string(static_cast<const char *>(data), size).find(",159,119,") == std::string::npos)
    {
        afterWrite = overwriteFirstBlock;
        return;
    }
    int host = open(first, O_WRONLY);
    assert(host >= 0 && pwrite(host, "host", 4, 0) == 4 && close(host) == 0);
}

static void changedDuringWrite()
{
    Photos p;
    std::string path;
    afterWrite = overwriteFirstBlock;
    assert(!p.compare(path, full) && !afterWrite && path.empty());
    assert(contents(first).compare(0, 4, "host") == 0 && unlink(first) == 0);
    afterWrite = [](const void *, size_t) {
        int host = open(first, O_WRONLY | O_TRUNC);
        assert(host >= 0 && write(host, "host", 4) == 4 && close(host) == 0);
    };
    assert(!p.compare(path) && !afterWrite && path.empty());
    assert(contents(first) == "host" && unlink(first) == 0);
    afterWrite = [](const void *, size_t) {
        int host = open(first, O_WRONLY | O_APPEND);
        assert(host >= 0 && write(host, "host", 4) == 4 && close(host) == 0);
    };
    assert(!p.compare(path) && !afterWrite && path.empty());
    const auto appended = contents(first);
    assert(appended.substr(appended.size() - 4) == "host" && unlink(first) == 0);
    puts("PASS same-inode overwrite, truncation and append immediately after the last CSV write");
}

static void interrupted()
{
    Photos p;
    std::string path;
    struct rlimit original;
    assert(getrlimit(RLIMIT_FSIZE, &original) == 0);
    auto limited = original;
    limited.rlim_cur = 9000;
    auto handler = signal(SIGXFSZ, SIG_IGN);
    assert(prlimit(0, RLIMIT_FSIZE, &limited, nullptr) == 0);
    assert(!p.compare(path, full) && path.empty());
    assert(access(first, F_OK) != 0);
    // An externally edited short write is not our partial file to remove.
    afterWrite = [](const void *, size_t) {
        int host = open(first, O_WRONLY);
        assert(host >= 0 && pwrite(host, "host", 4, 0) == 4 && close(host) == 0);
    };
    assert(!p.compare(path, full) && !afterWrite && path.empty());
    assert(prlimit(0, RLIMIT_FSIZE, &original, nullptr) == 0);
    signal(SIGXFSZ, handler);
    const auto partial = contents(first);
    assert(partial.size() == limited.rlim_cur && partial.compare(0, 4, "host") == 0 && unlink(first) == 0);
    onSync = [](int) { errno = EINTR; return -1; };
    assert(p.compare(path) && !onSync && unlink(first) == 0);
    onSync = [](int) { errno = EIO; return -1; };
    assert(!p.compare(path) && path.empty() && !onSync && access(first, F_OK) != 0);
    static int abandoned;
    onSync = [](int fd) -> int {
        abandoned = fd;
        throw std::bad_alloc();
    };
    assert(!p.compare(path) && !onSync && access(first, F_OK) != 0);
    assert(fcntl(abandoned, F_GETFD) == -1 && errno == EBADF);
    onSync = [](int) {
        onSync = [](int) { errno = EIO; return -1; };
        return 0;
    };
    assert(!p.compare(path) && !onSync && access(first, F_OK) != 0);
    onSync = [](int) {
        assert(rename(first, "moved") == 0);
        save(first);
        errno = EIO;
        return -1;
    };
    assert(!p.compare(path) && !onSync && contents(first) == "old");
    assert(unlink(first) == 0 && unlink("moved") == 0);
    onSync = [](int fd) {
        assert(ftruncate(fd, 0) == 0 && pwrite(fd, "host", 4, 0) == 4);
        return 0;
    };
    assert(!p.compare(path) && !onSync && contents(first) == "host" && unlink(first) == 0);
    onSync = [](int) {
        assert(rename(folder, "saved") == 0 && mkdir(folder, 0700) == 0);
        save(first);
        return 0;
    };
    assert(!p.compare(path) && !onSync && contents(first) == "old");
    assert(unlink(first) == 0 && rmdir("saved") == 0);
    onSync = [](int) {
        assert(rename(directory, "old") == 0 && mkdir(directory, 0700) == 0);
        assert(mkdir(folder, 0700) == 0);
        save(first);
        return 0;
    };
    assert(!p.compare(path) && !onSync && contents(first) == "old");
    assert(!p.compare(path) && contents(first) == "old");
    assert(unlink(first) == 0 && rmdir(folder) == 0 && rmdir(directory) == 0);
    assert(rename("old", directory) == 0 && access(first, F_OK) != 0);
    onSync = [](int) {
        save("incoming");
        assert(rename("incoming", referenceCover) == 0);
        return 0;
    };
    assert(!p.compare(path) && !onSync && access(first, F_OK) != 0);
    assert(!p.compare(path) && contents(referenceCover) == "old");
    puts("PASS short write, file/directory sync errors, MTP replacement, card swap and stale reference");
}

static void *exportAll(void *arg)
{
    Photos p;
    assert(matchesMap(directory, p.shown, *p.current));
    assert(p.compare(*static_cast<std::string *>(arg), full));
    return nullptr;
}

int main()
{
    char root[] = "/tmp/lithermal thermal-XXXXXX";
    assert(mkdtemp(root) && chdir(root) == 0 && mkdir(directory, 0700) == 0);
    save(cover);
    save(raw, plane(false));
    save(referenceCover);
    save(referenceRaw, plane(true));
    loading();
    fieldsAndCollisions();
    shiftedReference();
    changedDuringWrite();
    interrupted();
    // First use creates ThermalCSV and changes DCIM itself. The scanner
    // must reject that snapshot. Later exports change only the subdirectory.
    assert(rmdir(folder) == 0 && beginGalleryScan(directory));
    std::string firstExport;
    assert(Photos().compare(firstExport) && unlink(first) == 0);
    assert(scanGalleryBatch(32) == GalleryScan::Failed);
    assert(beginGalleryScan(directory));
    pthread_attr_t attr;
    assert(pthread_attr_init(&attr) == 0 && pthread_attr_setstacksize(&attr, 64 * 1024) == 0);
    constexpr int workers = 3;
    pthread_t threads[workers];
    std::string paths[workers];
    for (int i = 0; i < workers; ++i)
        assert(pthread_create(&threads[i], &attr, exportAll, &paths[i]) == 0);
    assert(pthread_attr_destroy(&attr) == 0);
    for (auto thread : threads)
        assert(pthread_join(thread, nullptr) == 0);
    assert(galleryIndexBusy() && scanGalleryBatch(32) == GalleryScan::Complete && getTotalImages() == 2);
    for (const auto &path : paths)
    {
        const auto file = "DCIM/" + path;
        const auto csv = contents(file);
        assert(csv.find(header) == 0 && std::count(csv.begin(), csv.end(), '\n') == 1 + Width * Height);
        assert(csv.find("CAP00042,CAP99999,159,119,0.25,-1.25,1.5\r\n") != std::string::npos);
        assert(unlink(file.c_str()) == 0);
    }
    for (const char *file : {cover, raw, referenceCover, referenceRaw})
        assert(unlink(file) == 0);
    assert(rmdir(folder) == 0 && rmdir(directory) == 0 && chdir("/") == 0 && rmdir(root) == 0);
    puts("PASS concurrent full-frame exports on 64 KiB stacks during an album scan");
    return 0;
}
