// g++ -std=c++14 -Iinclude tests/usb_gadget.cpp -o /tmp/usb-gadget-test
// The production transaction runs against this in-memory configfs/sysfs only.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstdio>
#include <map>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace usb {
namespace io {
bool mounted();
bool info(const std::string &, struct stat &, bool);
bool list(const std::string &, std::vector<std::string> &);
bool read(const std::string &, std::string &);
bool write(const std::string &, const std::string &);
bool create(const char *, const char *);
bool remove(const char *, bool);
void wait();
void settle();
} // namespace io
} // namespace usb
#define LITHERMAL_TEST_GADGET_IO
#include "../src/usbGadget.cpp"

namespace usb {
namespace io {
constexpr char Udc[] = "soc@3000000:usbc0@0";
const string Controller = string(Controllers) + "/" + Udc;
const string Video = string(Videos) + "/video7";
const string Serial = "/sys/class/tty/ttyGS2";
struct Node {
    mode_t mode;
    ino_t ino;
    string target;
    dev_t device;
    bool manual;
};
struct Model {
    std::map<string, Node> nodes;
    std::map<string, string> attrs;
    ino_t ino = 1;
    void add(const string &path, mode_t mode = S_IFDIR, string target = "",
             dev_t device = 0, bool manual = false)
    {
        assert(!nodes.count(path));
        nodes[path] = {mode, ++ino, target, device, manual};
    }
    void erase(const string &path)
    {
        nodes.erase(path);
        const string prefix = path + "/";
        for (auto it = nodes.lower_bound(prefix); it != nodes.end() && !it->first.compare(0, prefix.size(), prefix);)
            it = nodes.erase(it);
        for (auto it = attrs.lower_bound(prefix); it != attrs.end() && !it->first.compare(0, prefix.size(), prefix);)
            it = attrs.erase(it);
    }
} model;

enum Fault {
    None, NoMount, UvcMissing, WrongFormat, Occupied, SerialMissing, SerialNumber,
    NoVideo, VideoBefore, VideoDuplicate, WrongFunction, WrongParent, VideoNumber,
    VideoSymlink, WrongInterface, ErrorAfterDetach, ErrorAfterBind, Reclaimed, Delayed
};
struct Trace {
    Fault fault = None;
    unsigned mutations = 0, failAt = 0, detach = 0, waitCount = 0, rejectRestore = 0;
    bool capture = false, failed = false;
    std::vector<Model> snapshots;
    Names order;
} trace;

static void reset(Fault fault = None)
{
    trace = {};
    trace.fault = fault;
    model = {};
    for (const auto *name : {GADGETS, TINA, TINA "/configs", TINA "/configs/c.1",
             TINA "/configs/c.1/strings", TINA "/functions", TINA "/functions/ffs.adb",
             TINA "/functions/ffs.mtp", Controllers, Videos, "/sys/class/tty", "/dev"})
        model.add(name);
    model.add(TINA "/configs/c.1/MaxPower", S_IFREG);
    model.add(TINA "/configs/c.1/ffs.adb", S_IFLNK, TINA "/functions/ffs.adb");
    model.add(TINA "/configs/c.1/ffs.mtp", S_IFLNK, TINA "/functions/ffs.mtp");
    model.add(Controller);
    model.add(Controller + "/device/gadget");
    model.attrs[Controller + "/function"] = "g1";
    model.attrs[TINA "/UDC"] = Udc;
    model.attrs[TINA "/idVendor"] = "0x1234";
    model.attrs[TINA "/idProduct"] = "0xabcd";
    model.attrs[TINA "/strings/0x409/serialnumber"] = "board123";
    model.attrs[TINA "/strings/0x409/manufacturer"] = "Tina test";
    // Existing capture, serial and USB1 devices must stay intact.
    model.add("/sys/class/video4linux/video0");
    model.add("/dev/video0", S_IFCHR, "", makedev(81, 0));
    model.add("/sys/class/tty/ttyGS0");
    model.add("/dev/ttyGS0", S_IFCHR, "", makedev(239, 0));
    model.add("/sys/class/net/usb1");
    if (fault == VideoBefore)
        model.add(Video);
}

static bool mutation()
{
    if (++trace.mutations != trace.failAt)
        return true;
    trace.failed = true;
    errno = EIO;
    return false;
}

static bool done()
{
    if (trace.capture)
        trace.snapshots.push_back(model);
    return true;
}

bool mounted() { return trace.fault != NoMount; }

bool info(const string &path, struct stat &st, bool follow)
{
    const auto it = model.nodes.find(path);
    if (it == model.nodes.end()) {
        errno = ENOENT;
        return false;
    }
    const Node &node = it->second;
    if (follow && S_ISLNK(node.mode))
        return info(node.target, st, true);
    st.st_mode = node.mode;
    st.st_ino = node.ino;
    st.st_dev = 1;
    st.st_rdev = node.device;
    return true;
}

bool list(const string &path, Names &names)
{
    if (!model.nodes.count(path)) {
        errno = ENOENT;
        return false;
    }
    const string prefix = path + "/";
    for (auto it = model.nodes.lower_bound(prefix);
         it != model.nodes.end() && !it->first.compare(0, prefix.size(), prefix); ++it)
        if (it->first.find('/', prefix.size()) == string::npos)
            names.push_back(it->first.substr(prefix.size()));
    return true;
}

bool read(const string &path, string &text)
{
    const auto it = model.attrs.find(path);
    if (it == model.attrs.end())
        return false;
    text = it->second;
    return true;
}

static void video(const string &sys, const string &dev, int n)
{
    if (!model.nodes.count(sys))
        model.add(sys);
    model.add(sys + "/device", S_IFLNK, trace.fault == WrongParent
            ? "/sys/class/net/usb1" : Controller + "/device/gadget");
    model.attrs[sys + "/function_name"] = trace.fault == WrongFunction ? "uvc.other" : VIDEO_FN;
    model.attrs[sys + "/dev"] = "81:" + std::to_string(n);
    if (trace.fault == VideoSymlink)
        model.add(dev, S_IFLNK, "/dev/video0");
    else
        model.add(dev, S_IFCHR, "", makedev(81, trace.fault == VideoNumber ? n + 1 : n));
}

void settle()
{
    assert(model.attrs[TINA "/UDC"].empty() && model.attrs[CAMERA "/UDC"].empty());
    if (trace.fault == Reclaimed) {
        // Tina may already have restored its own functions while detached.
        model.attrs[TINA "/UDC"] = Udc;
        model.attrs[Controller + "/function"] = "g1";
    }
}

void wait()
{
    ++trace.waitCount;
    if (trace.fault == Delayed && trace.waitCount == 3)
        video(Video, "/dev/video7", 7);
}

bool write(const string &path, const string &bytes)
{
    assert(!bytes.empty() && bytes.back() == '\n');
    assert(path == TINA "/UDC" || path.find(CAMERA "/") == 0);
    if (!mutation())
        return false;
    const string value = bytes.substr(0, bytes.size() - 1);
    if (path != TINA "/UDC" && path != CAMERA "/UDC") {
        assert(model.nodes.count(path.substr(0, path.rfind('/'))));
        assert(model.attrs[CAMERA "/UDC"].empty());
        model.attrs[path] = value;
        return done();
    }
    const bool camera = path == CAMERA "/UDC";
    auto &driver = model.attrs[Controller + "/function"];
    if (value.empty()) {
        assert(bytes.size() == 1 && model.attrs[path] == Udc);
        assert(driver == (camera ? "lithermal" : "g1"));
        driver.clear();
        model.attrs[path].clear();
        if (camera) {
            model.erase(Video);
            model.erase("/dev/video7");
            model.erase("/sys/class/video4linux/video8");
            model.erase("/dev/video8");
            if (trace.fault == VideoBefore)
                model.add(Video);
        } else {
            ++trace.detach;
            if (trace.fault == ErrorAfterDetach)
                return false;
        }
    } else {
        assert(value == Udc && driver.empty());
        if (!camera && trace.rejectRestore) {
            --trace.rejectRestore;
            return false;
        }
        model.attrs[path] = value;
        driver = camera ? "lithermal" : "g1";
        if (camera) {
            assert(linked(CONFIG "/" VIDEO_FN, UVC));
            model.attrs[UVC "/control/bInterfaceNumber"] = "0";
            model.attrs[UVC "/streaming/bInterfaceNumber"] = trace.fault == WrongInterface ? "3" : "1";
            if (trace.fault != NoVideo && trace.fault != Delayed)
                video(Video, "/dev/video7", 7);
            if (trace.fault == VideoDuplicate)
                video("/sys/class/video4linux/video8", "/dev/video8", 8);
            if (trace.fault == ErrorAfterBind)
                return false;
        }
    }
    return done();
}

bool create(const char *name, const char *to)
{
    const string path(name);
    assert(path.find(CAMERA) == 0 && model.nodes.count(path.substr(0, path.rfind('/'))));
    if (!mutation() || model.nodes.count(path) || (path == UVC && trace.fault == UvcMissing))
        return false;
    if (to) {
        assert(model.nodes.count(to));
        model.add(path, S_IFLNK, to, 0, true);
        trace.order.push_back(path);
        if (path.find(STREAM "/header/") == 0)
            model.attrs[string(to) + "/240p/bFrameIndex"] = "1";
        if (path == STREAM "/class/fs/full")
            model.attrs[STREAM "/mjpeg/full/bFormatIndex"] = "1";
        if (path == STREAM "/class/hs/high") {
            model.attrs[STREAM "/mjpeg/high/bFormatIndex"] = "1";
            model.attrs[STREAM "/uncompressed/yuyv/bFormatIndex"] = trace.fault == WrongFormat ? "1" : "2";
        }
    } else {
        model.add(path, S_IFDIR, "", 0, true);
        if (path == CAMERA) {
            model.attrs[CAMERA "/UDC"] = "";
            for (const auto *part : {"/strings", "/configs", "/functions", "/os_desc"})
                model.add(path + part);
        } else if (path == CONFIG)
            model.add(path + "/strings");
        else if (path == UVC) {
            for (const auto *part : {"/control", "/control/header", "/control/class",
                     "/control/class/fs", "/control/class/ss", "/streaming", "/streaming/header",
                     "/streaming/mjpeg", "/streaming/uncompressed", "/streaming/class",
                     "/streaming/class/fs", "/streaming/class/hs", "/streaming/class/ss"})
                model.add(path + part);
        } else if (path == ACM) {
            model.attrs[ACM "/port_num"] = trace.fault == Occupied ? "0" : "2";
            model.add(Serial);
            model.attrs[Serial + "/dev"] = "239:2";
            if (trace.fault != SerialMissing)
                model.add("/dev/ttyGS2", S_IFCHR, "", makedev(239, trace.fault == SerialNumber ? 3 : 2));
        }
    }
    return done();
}

bool remove(const char *name, bool link)
{
    const string path(name);
    assert(path.find(CAMERA "/") == 0 && path != LABEL);
    assert(model.attrs[CAMERA "/UDC"].empty());
    assert(model.nodes.at(path).manual && (bool)S_ISLNK(model.nodes.at(path).mode) == link);
    if (!mutation())
        return false;
    for (const auto &n : model.nodes)
        if ((n.second.manual && !n.first.compare(0, path.size() + 1, path + "/")) ||
            n.second.target == path)
            return false;
    if (path == ACM) {
        model.erase(Serial);
        model.erase("/dev/ttyGS2");
    }
    model.erase(path);
    return done();
}

static void intact()
{
    assert(equals(TINA "/UDC", Udc) && equals(Controller + "/function", "g1"));
    assert(linked(TINA "/configs/c.1/ffs.adb", TINA "/functions/ffs.adb"));
    assert(linked(TINA "/configs/c.1/ffs.mtp", TINA "/functions/ffs.mtp"));
    assert(model.nodes.count("/dev/ttyGS0") && model.nodes.count("/dev/video0"));
    assert(model.nodes.count("/sys/class/net/usb1"));
    if (directory(CAMERA)) {
        assert(equals(CAMERA "/UDC", "") && only(CAMERA "/configs", {}) && only(CAMERA "/functions", {}));
        assert(!model.nodes.count("/dev/ttyGS2"));
    }
}

static void sessions()
{
    reset();
    Gadget g;
    assert(g.recover() && !g.connect());
    for (unsigned mode = 0; mode < 4; ++mode) {
        const bool temperatures = mode % 2;
        trace.order.clear();
        assert(g.prepare(temperatures) && !g.prepare(temperatures));
        assert(!*g.videoNode() && !*g.serialNode() && trace.detach == mode);
        assert(equals(CAMERA "/idVendor", "0x1234") && equals(CAMERA "/idProduct", "0xabcd"));
        assert(equals(LABEL "/serialnumber", temperatures ? "board123-UVCT" : "board123-UVC"));
        assert(equals(UVC "/streaming_interval", "1") && equals(UVC "/streaming_maxpacket", "1024"));
        assert(equals(UVC "/streaming_maxburst", "0") && equals(UVC "/control/header/h/bcdUVC", "0x0100"));
        assert(equals(STREAM "/mjpeg/full/240p/dwFrameInterval", "2000000"));
        assert(linked(STREAM "/class/fs/full", STREAM "/header/full"));
        assert(linked(STREAM "/class/hs/high", STREAM "/header/high"));
        assert(linked(STREAM "/class/ss/high", STREAM "/header/high"));
        for (const string fmt : {"mjpeg/full", "mjpeg/high", "uncompressed/yuyv"}) {
            const string base = STREAM "/" + fmt + "/240p/";
            assert(equals(base + "wWidth", "320") && equals(base + "wHeight", "240"));
            assert(equals(base + "dwMaxVideoFrameBufferSize", fmt.front() == 'm' ? "131072" : "153600"));
            if (fmt != "mjpeg/full")
                assert(equals(base + "dwFrameInterval", "400000\n666666\n1000000\n2000000"));
        }
        assert(trace.order[3] == STREAM "/header/high/m" && trace.order[4] == STREAM "/header/high/y");
        assert((directory(ACM) != 0) == temperatures && trace.order[8] == CONFIG "/" VIDEO_FN);
        assert(g.connect() && !g.connect());
        assert(string(g.videoNode()) == "/dev/video7");
        assert(string(g.serialNode()) == (temperatures ? "/dev/ttyGS2" : ""));
        assert(g.restore() && g.restore() && g.recover());
        assert(!*g.videoNode() && !*g.serialNode());
        intact();
    }
    puts("PASS FS/HS/SS descriptors, unique output/ACM nodes, UDC ordering and shell reuse");
}

static void faults()
{
    for (int f = NoMount; f < Delayed; ++f) {
        reset(static_cast<Fault>(f));
        Gadget g;
        if (g.prepare(true))
            assert(!g.connect());
        assert(*g.error() && !*g.videoNode() && !*g.serialNode());
        if (f <= SerialNumber)
            assert(trace.detach == 0);
        intact();
    }
    reset(Delayed);
    {
        Gadget g;
        assert(g.prepare(true) && g.connect());
        trace.rejectRestore = 4; // last permitted rebind succeeds
    }
    intact();
    reset();
    Gadget g;
    assert(g.prepare(false) && g.connect());
    trace.rejectRestore = 10;
    assert(!g.restore() && directory(UVC)); // keep descriptors until g1 recovers
    trace.rejectRestore = 0;
    assert(g.restore());
    intact();
    puts("PASS unavailable drivers, bad device identities, late nodes and ambiguous UDC writes");
}

static void ownership()
{
    for (unsigned i = 0; i < 7; ++i) {
        reset();
        if (i == 0) model.add("/sys/class/udc/other");
        if (i == 1) model.add(GADGETS "/unrelated");
        if (i == 2) model.erase(TINA "/configs/c.1/ffs.adb");
        if (i == 3) model.attrs[TINA "/UDC"] = "";
        if (i == 4) model.add(TINA "/configs/c.1/disk", S_IFLNK, "/sys/class/net/usb1");
        if (i == 5) model.nodes[TINA "/configs/c.1/ffs.mtp"].target = TINA "/functions/ffs.adb";
        if (i == 6) { model.add(CAMERA); model.attrs[CAMERA "/UDC"] = ""; }
        Gadget g;
        assert(!g.prepare(false) && !g.recover() && !trace.mutations);
    }
    reset();
    Gadget g;
    assert(g.prepare(false));
    model.add("/sys/class/udc/other");
    assert(!g.connect() && !trace.detach);
    model.erase("/sys/class/udc/other");
    intact();
    model.add(CAMERA "/functions/other");
    const unsigned before = trace.mutations;
    assert(!g.prepare(false) && !g.recover() && trace.mutations == before);
    assert(directory(CAMERA "/functions/other"));
    reset();
    assert(g.prepare(false));
    auto &link = model.nodes.at(CONFIG "/" VIDEO_FN);
    const auto original = link.ino;
    link.ino = ++model.ino;
    assert(!g.connect() && !g.restore() && !trace.detach && linked(CONFIG "/" VIDEO_FN, UVC));
    link.ino = original;
    assert(g.restore());
    intact();
    assert(g.prepare(false));
    model.add(STREAM "/header/high/unexpected", S_IFLNK, STREAM "/mjpeg/full");
    const unsigned changes = trace.mutations;
    Gadget guard;
    assert(!guard.recover() && trace.mutations == changes);
    model.erase(STREAM "/header/high/unexpected");
    assert(g.restore());
    puts("PASS foreign links, missing FunctionFS and multiple controllers fail closed");
}

static void interruptions()
{
    reset();
    trace.capture = true;
    {
        Gadget g;
        assert(g.prepare(true) && g.connect() && g.restore());
    }
    const unsigned n = trace.mutations;
    auto states = std::move(trace.snapshots);
    for (unsigned fault = 1; fault <= n; ++fault) {
        reset();
        trace.failAt = fault;
        Gadget g;
        if (g.prepare(true) && g.connect())
            g.restore(); // Inject one failure during rollback as well.
        assert(trace.failed && g.restore());
        intact();
    }
    unsigned recovered = 0;
    for (const auto &state : states) {
        reset();
        model = state;
        Gadget guard;
        if (managed()) {
            assert(guard.recover() && guard.recover());
            ++recovered;
        } else
            assert(!guard.recover() && !trace.mutations); // interrupted before the ownership marker
        intact();
    }
    assert(recovered > 60);
    printf("PASS %u individual mutation faults and %u interrupted managed states recovered twice\n",
           n, recovered);
}
} // namespace io
} // namespace usb

int main()
{
    usb::io::sessions();
    usb::io::faults();
    usb::io::ownership();
    usb::io::interruptions();
}
