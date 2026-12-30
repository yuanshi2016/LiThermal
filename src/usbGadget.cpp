#include "usbGadget.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <initializer_list>
#include <new>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>

namespace usb {
namespace {
using std::string;
using Names = std::vector<string>;

// No configurable paths or shell commands. Only the device-side controller
// is involved. The camera module's USB host port and network stay untouched.
#define GADGETS "/sys/kernel/config/usb_gadget"
#define TINA GADGETS "/g1"
#define CAMERA GADGETS "/lithermal"
#define LABEL CAMERA "/strings/0x409"
#define CONFIG CAMERA "/configs/c.1"
#define VIDEO_FN "uvc.lithermal"
#define SERIAL_FN "acm.lithermal"
#define UVC CAMERA "/functions/" VIDEO_FN
#define ACM CAMERA "/functions/" SERIAL_FN
#define STREAM UVC "/streaming"
constexpr char Controllers[] = "/sys/class/udc";
constexpr char Videos[] = "/sys/class/video4linux";
constexpr char Product[] = "LiThermal USB Camera";

#ifndef LITHERMAL_TEST_GADGET_IO
namespace io {
bool mounted()
{
    struct statfs fs{};
    return statfs(GADGETS, &fs) == 0 && fs.f_type == 0x62656570; // CONFIGFS_MAGIC
}

bool info(const string &path, struct stat &st, bool follow)
{
    return (follow ? stat(path.c_str(), &st) : lstat(path.c_str(), &st)) == 0;
}

bool list(const string &path, Names &names)
{
    DIR *d = opendir(path.c_str());
    if (!d)
        return false;
    errno = 0;
    while (const dirent *e = readdir(d)) {
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            names.emplace_back(e->d_name);
        errno = 0;
    }
    const bool ok = errno == 0;
    closedir(d);
    return ok;
}

bool read(const string &path, string &value)
{
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    char buf[256];
    ssize_t n;
    do n = ::read(fd, buf, sizeof(buf)); while (n < 0 && errno == EINTR);
    close(fd);
    if (n < 0 || n == sizeof(buf) || memchr(buf, 0, n))
        return false;
    if (n && buf[n - 1] == '\n')
        --n;
    value.assign(buf, n);
    return true;
}

bool write(const string &path, const string &bytes)
{
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    // A configfs attribute is a single transaction, including multi-line
    // dwFrameInterval. A partial write must never become a second store.
    ssize_t n;
    do n = ::write(fd, bytes.data(), bytes.size()); while (n < 0 && errno == EINTR);
    return close(fd) == 0 && n == static_cast<ssize_t>(bytes.size());
}

bool create(const char *path, const char *target)
{
    return (target ? symlink(target, path) : mkdir(path, 0755)) == 0;
}

bool remove(const char *path, bool link)
{
    return (link ? unlink(path) : rmdir(path)) == 0;
}

void wait() { usleep(25000); }

// After a suspend sunxi_udc can deliver its VBUS disconnect 100 ms
// late. Leave USB0 unbound for a short interval, then recheck it.
void settle() { usleep(150000); }
} // namespace io
#endif

bool equals(const string &path, const string &value)
{
    string actual;
    return io::read(path, actual) && actual == value;
}

bool put(const string &path, const string &value)
{
    // For UDC, an empty value must still write a byte to trigger unbind.
    return io::write(path, value + '\n');
}

std::uint64_t directory(const string &path)
{
    struct stat st{};
    return io::info(path, st, false) && S_ISDIR(st.st_mode) ? st.st_ino : 0;
}

bool same(const string &a, const string &b)
{
    struct stat x{}, y{};
    return io::info(a, x, true) && io::info(b, y, true) &&
           x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}

bool linked(const string &path, const string &target)
{
    struct stat st{};
    return io::info(path, st, false) && S_ISLNK(st.st_mode) && same(path, target);
}

// Ignore the kernel's attribute files, never an unexpected directory/link.
bool only(const string &path, std::initializer_list<const char *> allowed)
{
    Names entries;
    if (!io::list(path, entries))
        return false;
    for (const auto &name : entries) {
        struct stat st{};
        if (!io::info(path + "/" + name, st, false) ||
            (!S_ISREG(st.st_mode) && std::find(allowed.begin(), allowed.end(), name) == allowed.end()))
            return false;
    }
    return true;
}

struct Board {
    string udc, driver, tina, camera;
    std::uint64_t original = 0, owned = 0;

    bool inspect()
    {
        Names controllers;
        if (!io::mounted() || !only(GADGETS, {"g1", "lithermal"}) ||
            !io::list(Controllers, controllers) || controllers.size() != 1)
            return false;
        udc = controllers.front();
        if (udc.empty() || udc == "." || udc == ".." ||
            udc.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_@.:+-") != string::npos)
            return false;
        original = directory(TINA);
        if (!original || !only(TINA "/configs", {"c.1"}) ||
            !only(TINA "/configs/c.1", {"strings", "ffs.adb", "ffs.mtp"}) ||
            !linked(TINA "/configs/c.1/ffs.adb", TINA "/functions/ffs.adb") ||
            !linked(TINA "/configs/c.1/ffs.mtp", TINA "/functions/ffs.mtp") ||
            !io::read(TINA "/UDC", tina) || !io::read(string(Controllers) + "/" + udc + "/function", driver))
            return false;
        struct stat st{};
        if (io::info(CAMERA, st, false)) {
            if (!S_ISDIR(st.st_mode) || !io::read(CAMERA "/UDC", camera))
                return false;
            owned = st.st_ino;
        } else if (errno != ENOENT)
            return false;
        return normal() || switched() || (tina.empty() && camera.empty() && driver.empty());
    }

    bool normal() const { return tina == udc && driver == "g1" && camera.empty(); }
    bool switched() const { return camera == udc && driver == "lithermal" && tina.empty(); }
};

bool id(const string &path, string &value)
{
    return io::read(path, value) && value.size() == 6 && !value.compare(0, 2, "0x") &&
           value != "0x0000" && value.find_first_not_of("0123456789abcdefABCDEF", 2) == string::npos;
}

bool managed()
{
    string vendor, product;
    return equals(LABEL "/product", Product) &&
           id(TINA "/idVendor", vendor) && equals(CAMERA "/idVendor", vendor) &&
           id(TINA "/idProduct", product) && equals(CAMERA "/idProduct", product) &&
           only(CAMERA, {"configs", "functions", "os_desc", "strings"}) &&
           only(CAMERA "/strings", {"0x409"}) && only(LABEL, {}) && only(CAMERA "/os_desc", {}) &&
           only(CAMERA "/functions", {VIDEO_FN, SERIAL_FN}) && only(CAMERA "/configs", {"c.1"}) &&
           (!directory(CONFIG) || only(CONFIG, {"strings", VIDEO_FN, SERIAL_FN}));
}

bool setupShell(bool existing, bool temperatures)
{
    string vendor, product, manufacturer, serial;
    if (!id(TINA "/idVendor", vendor) || !id(TINA "/idProduct", product) ||
        !io::read(TINA "/strings/0x409/manufacturer", manufacturer) || manufacturer.empty() ||
        !io::read(TINA "/strings/0x409/serialnumber", serial) || serial.empty() || serial.size() > 119)
        return false;
    // Tina's CONFIG_USB_CONFIGFS_UEVENT destroys androidN by a shared dev_t.
    // Removing a second gadget can unregister android0 (g1). Keep the named,
    // unbound shell until reboot, and never adopt an unmarked existing one.
    if (existing) {
        if (!managed() || !only(CAMERA "/functions", {}) || !only(CAMERA "/configs", {}))
            return false;
    } else if (!io::create(CAMERA, nullptr) || !io::create(LABEL, nullptr) ||
               !put(CAMERA "/idVendor", vendor) || !put(CAMERA "/idProduct", product) ||
               !put(LABEL "/product", Product))
        return false;
    // Give each interface layout a stable identity separate from MTP/ADB.
    return put(LABEL "/manufacturer", manufacturer) &&
           put(LABEL "/serialnumber", serial + (temperatures ? "-UVCT" : "-UVC")) &&
           put(CAMERA "/bcdUSB", "0x0200") && put(CAMERA "/bcdDevice", temperatures ? "0x0101" : "0x0100") &&
           put(CAMERA "/bDeviceClass", "0xef") && put(CAMERA "/bDeviceSubClass", "0x02") &&
           put(CAMERA "/bDeviceProtocol", "0x01");
}

// In Linux 5.4 format indices follow link insertion order. The FS MJPEG
// descriptor has its own frame intervals. HS and SS share an ordered header.
enum Operation { Dir, Link, Set };
struct Step { Operation op; const char *path; const char *value; };
#define FRAME(path, minimum, maximum, bytes, def, intervals) \
    {Dir, path, nullptr}, {Dir, path "/240p", nullptr}, \
    {Set, path "/240p/wWidth", "320"}, {Set, path "/240p/wHeight", "240"}, \
    {Set, path "/240p/dwMinBitRate", minimum}, {Set, path "/240p/dwMaxBitRate", maximum}, \
    {Set, path "/240p/dwMaxVideoFrameBufferSize", bytes}, \
    {Set, path "/240p/dwDefaultFrameInterval", def}, {Set, path "/240p/dwFrameInterval", intervals}
constexpr char Intervals[] = "400000\n666666\n1000000\n2000000";
constexpr Step Setup[] = {
    {Dir, CONFIG, nullptr},
    {Set, CONFIG "/bmAttributes", "0xc0"},
    {Set, CONFIG "/MaxPower", "500"},
    {Dir, UVC, nullptr},
    {Set, UVC "/streaming_maxpacket", "1024"},
    {Set, UVC "/streaming_interval", "1"},
    {Set, UVC "/streaming_maxburst", "0"},
    {Dir, UVC "/control/header/h", nullptr},
    {Set, UVC "/control/header/h/bcdUVC", "0x0100"},
    {Set, UVC "/control/header/h/dwClockFrequency", "48000000"},
    {Link, UVC "/control/class/fs/h", UVC "/control/header/h"},
    {Link, UVC "/control/class/ss/h", UVC "/control/header/h"},
    FRAME(STREAM "/mjpeg/full", "5242880", "5242880", "131072", "2000000", "2000000"),
    FRAME(STREAM "/mjpeg/high", "5242880", "26214400", "131072", "400000", Intervals),
    FRAME(STREAM "/uncompressed/yuyv", "6144000", "30720000", "153600", "400000", Intervals),
    {Dir, STREAM "/header/full", nullptr},
    {Dir, STREAM "/header/high", nullptr},
    {Link, STREAM "/header/full/m", STREAM "/mjpeg/full"},
    {Link, STREAM "/header/high/m", STREAM "/mjpeg/high"},
    {Link, STREAM "/header/high/y", STREAM "/uncompressed/yuyv"},
    {Link, STREAM "/class/fs/full", STREAM "/header/full"},
    {Link, STREAM "/class/hs/high", STREAM "/header/high"},
    {Link, STREAM "/class/ss/high", STREAM "/header/high"},
    {Link, CONFIG "/" VIDEO_FN, UVC},
    {Dir, ACM, nullptr},
    {Link, CONFIG "/" SERIAL_FN, ACM},
};
#undef FRAME
constexpr unsigned AllSteps = sizeof(Setup) / sizeof(Setup[0]);
constexpr unsigned VideoSteps = AllSteps - 2;

// Interrupted construction and reverse-order cleanup both leave a prefix of
// the manifest. Never unlink by glob or follow an unexpected link target.
bool inspectLayout(std::vector<std::uint64_t> &entries)
{
    if (directory(UVC) &&
        (!only(UVC "/control/header", {"h"}) || !only(UVC "/control/class/fs", {"h"}) ||
         !only(UVC "/control/class/ss", {"h"}) || !only(STREAM "/mjpeg", {"full", "high"}) ||
         !only(STREAM "/uncompressed", {"yuyv"}) || !only(STREAM "/header", {"full", "high"}) ||
         !only(STREAM "/class/fs", {"full"}) || !only(STREAM "/class/hs", {"high"}) ||
         !only(STREAM "/class/ss", {"high"}) ||
         (directory(STREAM "/header/full") && !only(STREAM "/header/full", {"m"})) ||
         (directory(STREAM "/header/high") && !only(STREAM "/header/high", {"m", "y"}))))
        return false;
    entries.clear();
    bool gap = false;
    for (unsigned i = 0; i < AllSteps; ++i) {
        const auto &s = Setup[i];
        if (s.op == Set)
            continue;
        struct stat st{};
        if (!io::info(s.path, st, false)) {
            if (errno != ENOENT)
                return false;
            gap = true;
            continue;
        }
        if (gap || (s.op == Dir ? !S_ISDIR(st.st_mode) : !linked(s.path, s.value)))
            return false;
        entries.resize(i + 1);
        entries[i] = st.st_ino;
    }
    return true;
}

bool nodeMatches(const string &sys, const string &dev)
{
    string number;
    struct stat st{};
    return io::info(dev, st, false) && S_ISCHR(st.st_mode) && io::read(sys + "/dev", number) &&
           number == std::to_string(major(st.st_rdev)) + ":" + std::to_string(minor(st.st_rdev));
}

bool serialReady(const string &node)
{
    return nodeMatches("/sys/class/tty/" + node.substr(5), node) &&
           equals(ACM "/port_num", node.substr(sizeof("/dev/ttyGS") - 1));
}

bool findVideo(const string &udc, const Names &before, string &node)
{
    // f_uvc's read-only function_name is available after bind. Match
    // v4l2_dev->dev to this UDC's gadget and verify the devtmpfs number.
    // Do not probe by opening candidates: our module grants one open per binding.
    Names names;
    if (!io::list(Videos, names))
        return false;
    node.clear();
    for (const auto &name : names) {
        if (name.size() <= 5 || name.compare(0, 5, "video") ||
            name.find_first_not_of("0123456789", 5) != string::npos)
            continue;
        const string sys = string(Videos) + "/" + name;
        if (!equals(sys + "/function_name", VIDEO_FN))
            continue;
        if (!node.empty() || std::find(before.begin(), before.end(), name) != before.end() ||
            !same(sys + "/device", string(Controllers) + "/" + udc + "/device/gadget") ||
            !nodeMatches(sys, "/dev/" + name))
            return false;
        node = "/dev/" + name;
    }
    return !node.empty();
}

} // namespace

Gadget::~Gadget()
{
    // The explicit restore path reports failure and the watchdog retries
    // independently. Never terminate the process while unwinding an OOM.
    try { restore(); }
    catch (const std::bad_alloc &) {}
}

bool Gadget::fail(const char *reason)
{
    error_ = reason;
    return false;
}

bool Gadget::rollback(const char *reason)
{
    if (!restore())
        return false;
    return fail(reason);
}

bool Gadget::prepare(bool temperatures)
{
    if (!completed_.empty() || detached_)
        return fail("USB camera is busy");
    Board board;
    if (!board.inspect() || !board.normal())
        return fail("Expected one UDC with Tina MTP and ADB");
    if (!setupShell(board.owned != 0, temperatures))
        return fail("Cannot prepare an empty LiThermal gadget");
    temperatures_ = temperatures;
    serial_.clear();
    udc_ = board.udc;
    original_ = board.original;
    owned_ = directory(CAMERA);
    if (!owned_ || (board.owned && owned_ != board.owned))
        return fail("USB gadget changed");

    // f_acm allocates one of Linux 5.4's four gserial lines at mkdir time.
    bool occupied[4]{};
    if (temperatures) {
        for (unsigned i = 0; i < 4; ++i) {
            struct stat st{};
            const string name = "ttyGS" + std::to_string(i);
            occupied[i] = io::info("/sys/class/tty/" + name, st, false) || errno != ENOENT ||
                          io::info("/dev/" + name, st, false) || errno != ENOENT;
        }
    }
    const unsigned limit = temperatures ? AllSteps : VideoSteps;
    completed_.reserve(limit);
    for (unsigned i = 0; i < limit; ++i) {
        const auto &s = Setup[i];
        if (!(s.op == Set ? put(s.path, s.value) : io::create(s.path, s.value)))
            return rollback(s.path);
        // Linux configfs pins directory and link dentries. Refuse to remove
        // even an identically named replacement from another owner.
        struct stat st{};
        if (s.op != Set && !io::info(s.path, st, false))
            return rollback(s.path);
        completed_.push_back(st.st_ino);
    }
    if (!equals(STREAM "/mjpeg/full/bFormatIndex", "1") ||
        !equals(STREAM "/mjpeg/high/bFormatIndex", "1") ||
        !equals(STREAM "/uncompressed/yuyv/bFormatIndex", "2") ||
        !equals(STREAM "/mjpeg/full/240p/bFrameIndex", "1") ||
        !equals(STREAM "/mjpeg/high/240p/bFrameIndex", "1") ||
        !equals(STREAM "/uncompressed/yuyv/240p/bFrameIndex", "1"))
        return rollback("Unexpected UVC format or frame indices");
    if (temperatures) {
        string port;
        if (!io::read(ACM "/port_num", port) || port.size() != 1 ||
            port[0] < '0' || port[0] > '3' || occupied[port[0] - '0'])
            return rollback("Invalid or occupied USB temperature port");
        serial_ = "/dev/ttyGS" + port;
        for (unsigned i = 0; i < 20 && !serialReady(serial_); ++i)
            io::wait();
        if (!serialReady(serial_))
            return rollback("USB temperature port did not appear");
    }
    prepared_ = true;
    error_ = "";
    return true;
}

bool Gadget::connect()
{
    if (!prepared_ || detached_)
        return fail("USB camera is not prepared");
    Board board;
    Names before;
    std::vector<std::uint64_t> entries;
    if (!board.inspect() || !board.normal() || board.original != original_ ||
        board.owned != owned_ || board.udc != udc_ || !managed() || !inspectLayout(entries) ||
        entries != completed_ || (temperatures_ && !serialReady(serial_)) ||
        (!io::list(Videos, before) && errno != ENOENT))
        return rollback("USB configuration changed before switching");
    for (const auto &name : before)
        if (equals(string(Videos) + "/" + name + "/function_name", VIDEO_FN))
            return rollback("USB camera output already exists");

    detached_ = true; // Even an error result may follow an applied write.
    if (!put(TINA "/UDC", ""))
        return rollback("Cannot detach Tina");
    io::settle();
    if (!board.inspect() || !board.driver.empty() || board.original != original_ ||
        board.owned != owned_ || board.udc != udc_ || !managed() ||
        !inspectLayout(entries) || entries != completed_ ||
        !put(CAMERA "/UDC", udc_) || !equals(CAMERA "/UDC", udc_) ||
        !equals(string(Controllers) + "/" + udc_ + "/function", "lithermal"))
        return rollback("Cannot switch the USB controller");
    if (!equals(UVC "/control/bInterfaceNumber", "0") ||
        !equals(UVC "/streaming/bInterfaceNumber", "1"))
        return rollback("Unexpected UVC interfaces");
    for (unsigned i = 0; i < 20; ++i) {
        if (findVideo(udc_, before, video_) && (!temperatures_ || serialReady(serial_))) {
            connected_ = true;
            error_ = "";
            return true;
        }
        io::wait();
    }
    return rollback("No unique LiThermal UVC output node");
}

bool Gadget::restoreController()
{
    // Restore g1 before dismantling any descriptors. Re-read ownership on
    // each bounded retry, including after an ambiguous UDC write failure.
    for (unsigned i = 0; ; ++i) {
        Board board;
        if (!board.inspect() || board.udc != udc_ || board.original != original_ ||
            board.owned != owned_ || !managed())
            return fail("USB ownership changed during recovery");
        if (board.normal()) {
            detached_ = false;
            return true;
        }
        if (i == 6)
            return fail("Cannot restore Tina MTP and ADB");
        if (board.switched())
            put(CAMERA "/UDC", "");
        else {
            io::settle();
            if (!board.inspect() || !board.driver.empty() || board.udc != udc_ ||
                board.original != original_ || board.owned != owned_ || !managed())
                continue;
            put(TINA "/UDC", udc_);
        }
        io::wait();
    }
}

bool Gadget::restore()
{
    prepared_ = connected_ = false;
    if (detached_ && !restoreController())
        return false;
    if (!completed_.empty() && (directory(CAMERA) != owned_ || !equals(CAMERA "/UDC", "")))
        return fail("Cannot clean a changed or bound USB gadget");
    while (!completed_.empty()) {
        const auto &s = Setup[completed_.size() - 1];
        if (s.op != Set) {
            struct stat st{};
            if (!io::info(s.path, st, false) || st.st_ino != completed_.back() ||
                (s.op == Link ? !linked(s.path, s.value) : !S_ISDIR(st.st_mode)) ||
                !io::remove(s.path, s.op == Link))
                return fail(s.path);
        }
        completed_.pop_back();
    }
    error_ = "";
    return true;
}

bool Gadget::recover()
{
    if (!completed_.empty() || detached_)
        return restore();
    error_ = "";
    Board board;
    if (!board.inspect())
        return fail("Unknown USB configuration");
    if (!board.owned)
        return board.normal() || fail("Tina USB controller is not bound");
    std::vector<std::uint64_t> entries;
    if (!managed() || !inspectLayout(entries) ||
        (!board.normal() && entries.size() != VideoSteps && entries.size() != AllSteps))
        return fail("Unrecognized interrupted USB configuration");
    original_ = board.original;
    owned_ = board.owned;
    udc_ = board.udc;
    completed_.swap(entries);
    detached_ = !board.normal();
    return restore();
}

} // namespace usb
