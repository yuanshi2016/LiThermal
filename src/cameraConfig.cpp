#include "cameraConfig.h"
#include <arpa/inet.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

// Percent-encode each component separately. HTTP Basic needs the original
// bytes, while an unescaped '@' or '/' changes how RTSP parses the endpoint.
static std::string encode(const std::string &value)
{
    const char hex[] = "0123456789ABCDEF";
    std::string result;
    for (unsigned char c : value)
    {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~')
            result += c;
        else
        {
            result += '%';
            result += hex[c >> 4];
            result += hex[c & 15];
        }
    }
    return result;
}

std::string CameraConfig::httpUrl() const
{
    return valid() ? "http://" + cameraIp : "";
}

std::string CameraConfig::rtspUrl() const
{
    return valid() ? "rtsp://" + encode(username) + ":" + encode(password) + "@" + cameraIp : "";
}

static CameraConfig invalid(const char *error)
{
    CameraConfig config{};
    config.error = error;
    return config;
}

static bool hostAddress(const std::string &text, uint32_t &ip)
{
    in_addr addr{};
    // Reject noncanonical forms that another resolver could treat as octal.
    char canonical[INET_ADDRSTRLEN];
    if (inet_pton(AF_INET, text.c_str(), &addr) != 1 ||
        !inet_ntop(AF_INET, &addr, canonical, sizeof(canonical)) || text != canonical)
        return false;
    ip = ntohl(addr.s_addr);
    const unsigned first = ip >> 24, last = ip & 255;
    return first && first != 127 && first < 224 && last && last != 255;
}

CameraConfig loadCameraConfig(const char *path, bool optional)
{
    CameraConfig config{"admin", "Ab123456", "192.168.64.64", "192.168.64.32"};
    if (!path || !*path)
        return invalid("empty camera configuration path");
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0)
    {
        if (optional && errno == ENOENT)
            return config;
        return invalid("cannot open camera configuration");
    }

    // Bound startup work and reject special files, short reads and embedded NUL.
    char data[4097];
    struct stat st{};
    bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    size_t length = 0;
    while (ok && length < sizeof(data))
    {
        ssize_t n = read(fd, data + length, sizeof(data) - length);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
        {
            ok = n == 0;
            break;
        }
        length += n;
    }
    close(fd);
    if (!ok || length >= sizeof(data) || length != static_cast<size_t>(st.st_size) ||
        std::memchr(data, 0, length))
        return invalid("unreadable or oversized camera configuration");

    struct Field { const char *name; std::string *value; bool seen; };
    Field fields[] = {{"username", &config.username, false}, {"password", &config.password, false},
                      {"camera_ip", &config.cameraIp, false}, {"usb_ip", &config.usbIp, false}};
    std::istringstream input(std::string(data, length));
    std::string line;
    bool any = false;
    while (std::getline(input, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const auto start = line.find_first_not_of(" \t");
        if (start == std::string::npos || line[start] == '#')
            continue;
        const auto sep = line.find('=', start);
        if (sep == std::string::npos || sep + 1 == line.size())
            return invalid("expected nonempty key=value");
        const auto key = line.substr(start, sep - start);
        Field *target = nullptr;
        for (auto &field : fields)
            if (key == field.name)
                target = &field;
        if (!target || target->seen)
            return invalid("unknown or duplicate camera setting");
        *target->value = line.substr(sep + 1); // '#' and '=' may be part of a password.
        target->seen = any = true;
    }
    if (!any)
        return invalid("empty camera configuration");

    for (const auto *value : {&config.username, &config.password})
    {
        if (value->find_first_not_of(' ') == std::string::npos)
            return invalid("empty camera login field");
        for (unsigned char c : *value)
            if (c < 32 || c == 127)
                return invalid("control character in camera login");
    }
    // FFmpeg 4.4 stores the encoded user:password in a 128-byte buffer.
    if (config.username.find(':') != std::string::npos ||
        encode(config.username).size() + 1 + encode(config.password).size() >= 128)
        return invalid("invalid or oversized camera login");

    uint32_t camera, usb;
    if (!hostAddress(config.cameraIp, camera) || !hostAddress(config.usbIp, usb) ||
        camera == usb || (camera >> 8) != (usb >> 8))
        return invalid("camera_ip and usb_ip must be distinct IPv4 hosts on one /24");
    return config;
}

const CameraConfig &cameraConfig()
{
    static const CameraConfig config = [] {
        const char *path = std::getenv("LITHERMAL_CAMERA_CONFIG");
        return path ? loadCameraConfig(path) : loadCameraConfig("/etc/lithermal-camera.conf", true);
    }();
    return config;
}
