#include "httplib.h"
#include "cameraConfig.h"
#include "cameraUtils.h"

CameraUtils cameraUtils;

#include "cJSON.h"
#include "utils/mediaFile.h"
#include "thermalMap.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cctype>
#include <cstring>
#include <mutex>
#include <net/if.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

bool CameraUtils::checkCameraConnection()
{
    return cameraConfig().valid() && if_nametoindex("usb0") != 0;
}

bool CameraUtils::setCameraIP()
{
    const auto &config = cameraConfig();
    if (!config.valid())
        return false;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return false;
    // Configure only the direct USB link. No shell or variable command line.
    ifreq req{};
    std::strcpy(req.ifr_name, "usb0");
    auto setAddress = [&](unsigned long request, const char *value) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        if (inet_pton(AF_INET, value, &address.sin_addr) != 1)
            return false;
        std::memcpy(&req.ifr_addr, &address, sizeof(address));
        return ioctl(fd, request, &req) == 0;
    };
    bool ok = setAddress(SIOCSIFADDR, config.usbIp.c_str()) &&
              setAddress(SIOCSIFNETMASK, "255.255.255.0") &&
              ioctl(fd, SIOCGIFFLAGS, &req) == 0;
    if (ok && !(req.ifr_flags & IFF_UP))
    {
        req.ifr_flags |= IFF_UP;
        ok = ioctl(fd, SIOCSIFFLAGS, &req) == 0;
    }
    close(fd);
    return ok;
}

namespace
{
// The bundled cJSON parser writes a process-global error location even on
// successful parses. Keep just the two local parse paths mutually exclusive.
std::mutex jsonParsing;

// cpp-httplib's normal read timeout starts over on each read. Use its HTTP
// codec with a nonblocking IPv4 stream so a trickle of bytes cannot keep a
// request alive indefinitely. Only the calling worker touches this socket.
class CameraStream final : public httplib::Stream
{
    const std::atomic<bool> *active;
    const uint64_t deadline;
    int fd = -1;
    bool failed = false;
    size_t remaining = 16 * 1024; // Status line and headers, including CRLF.
    bool headers = true, statusLine = true;
    size_t statusBytes = 0;
    char buffer[4096];
    size_t begin = 0, end = 0;

    bool wait(short event, uint32_t idleMs) const
    {
        const auto until = std::min(deadline, monotonicMs() + idleMs);
        while (!active || active->load())
        {
            const auto now = monotonicMs();
            if (now >= until)
                break;
            pollfd p{fd, event, 0};
            int ms = static_cast<int>(until - now);
            const int n = poll(&p, 1, active ? std::min(ms, 25) : ms);
            if (n > 0)
                return !(p.revents & POLLNVAL) && good();
            if (n < 0 && errno != EINTR)
                break;
        }
        return false;
    }

public:
    CameraStream(const std::atomic<bool> *active, uint32_t timeoutMs)
        : active(active), deadline(monotonicMs() + timeoutMs) {}
    ~CameraStream() override { if (fd >= 0) close(fd); }
    bool good() const { return !failed && (!active || active->load()) && monotonicMs() < deadline; }
    bool connectTo(const std::string &ip, int port)
    {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (!good() || inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1)
            return false;
        fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0)
            return false;
        if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0)
            return true;
        if (errno != EINPROGRESS || !wait(POLLOUT, 500))
            return false;
        int error = 0;
        socklen_t length = sizeof(error);
        return getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0;
    }
    void beginBody(size_t limit)
    {
        headers = false;
        remaining = limit + 64 * 1024; // Include chunk framing.
    }
    bool is_readable() const override { return begin < end || wait(POLLIN, 1000); }
    bool is_writable() const override { return wait(POLLOUT, 1000); }
    int socket() const override { return fd; }
    void get_remote_ip_and_port(std::string &ip, int &port) const override
    {
        httplib::detail::get_remote_ip_and_port(fd, ip, port);
    }
    void get_local_ip_and_port(std::string &ip, int &port) const override
    {
        httplib::detail::get_local_ip_and_port(fd, ip, port);
    }
    ssize_t read(char *dst, size_t size) override
    {
        while (begin == end)
        {
            if (!is_readable())
                break;
            const auto n = recv(fd, buffer, sizeof(buffer), 0);
            if (n == 0)
                return 0;
            if (n < 0)
            {
                if (errno == EINTR || errno == EAGAIN)
                    continue;
                break;
            }
            begin = 0;
            end = n;
        }
        size = std::min(size, end - begin);
        if (!size || size > remaining)
        {
            // httplib treats a read error as EOF on a close-delimited body.
            failed = true;
            return -1;
        }
        // The bundled HTTP parser's status-line regex recurses per character
        // on GCC 6. Bound the reason phrase before it reaches the regex, also
        // when another response follows an interim 100 Continue.
        for (size_t i = 0; headers && i < size; ++i)
        {
            const char c = buffer[begin + i];
            if (c == '\n')
            {
                statusBytes = 0;
                statusLine = true;
            }
            else if (statusLine && statusBytes < 5 && c != "HTTP/"[statusBytes])
                statusLine = false;
            else if (statusLine && ++statusBytes > 128)
            {
                failed = true;
                return -1;
            }
        }
        std::memcpy(dst, buffer + begin, size);
        begin += size;
        remaining -= size;
        return size;
    }
    ssize_t write(const char *src, size_t size) override
    {
        while (is_writable())
        {
            const auto n = send(fd, src, size, MSG_NOSIGNAL);
            if (n > 0)
                return n;
            if (n == 0 || (errno != EINTR && errno != EAGAIN))
                break;
        }
        return -1;
    }
};
}

class CameraUtils::HttpClient : private httplib::ClientImpl
{
    const std::atomic<bool> *active;
    using Reply = std::unique_ptr<httplib::Response>;
    Reply request(const char *path, const std::string &data, const char *type,
                  uint32_t timeoutMs, size_t limit, const std::atomic<bool> *enabled = nullptr)
    {
        CameraStream stream(enabled ? enabled : active, timeoutMs);
        if (!stream.connectTo(host(), port()))
            return {};
        httplib::Request req;
        req.method = type ? "PUT" : "GET";
        req.path = path;
        req.body = data;
        if (type)
            req.set_header("Content-Type", type);
        req.response_handler = [&](const httplib::Response &headers) {
            stream.beginBody(limit);
            return headers.status == 200 && headers.get_header_value_u64("Content-Length") <= limit;
        };
        Reply res(new httplib::Response);
        req.content_receiver = [&](const char *p, size_t n, uint64_t, uint64_t) {
            if (n > limit - res->body.size())
                return false;
            res->body.append(p, n);
            return true;
        };
        auto error = httplib::Error::Success;
        if (!process_request(stream, req, *res, true, error) || !stream.good() || res->status != 200)
            return {};
        return res;
    }
public:
    HttpClient(const httplib::Client &endpoint, const CameraConfig &config,
               const std::atomic<bool> *active)
        : ClientImpl(endpoint.host(), endpoint.port()), active(active)
    {
        set_basic_auth(config.username, config.password);
    }
    Reply Get(const char *path, uint32_t timeoutMs = 1500, size_t limit = 65536,
              const std::atomic<bool> *enabled = nullptr)
    {
        return request(path, {}, nullptr, timeoutMs, limit, enabled);
    }
    bool Put(const char *path, const std::string &data, const char *type)
    {
        return request(path, data, type, 1500, 65536) != nullptr;
    }
};

void CameraUtils::initHTTPClient()
{
    const auto &config = cameraConfig();
    if (!config.valid())
        return;
    cli = std::make_shared<HttpClient>(httplib::Client(config.httpUrl()), config, active);
}

TemperatureSample CameraUtils::getTemperature()
{
    if (!cli)
        return {};
    const uint64_t start = monotonicMs();
    auto res = cli->Get("/ISAPI/Thermal/channels/1/thermometry/1/rulesTemperatureInfo?format=json",
                        TemperatureFreshMs);
    if (!res)
        return {};
    TemperatureSample sample;
    {
        std::lock_guard<std::mutex> lock(jsonParsing);
        sample = parseTemperature(res->body);
    }
    sample.receivedMs = monotonicMs();
    if (sample.receivedMs - start >= TemperatureFreshMs)
        return {};
    return sample;
}

const char *color_palette[] = {
    "WhiteHot",
    "BlackHot",
    "Fusion1",
    "Fusion2",
    "Rainbow",
    "Ironbow1",
    "Ironbow2",
    "Sepia",
    "Color1",
    "Color2",
    "IceFire",
    "Rain",
    "RedHot",
    "GreenHot",
    "DeepBlue",
};

bool CameraUtils::setColorPalette(int palette)
{
    if (!cli)
        return false;
    std::string data = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Palettes><mode>";
    if (palette < 0 || palette >= IR_COLOR_PALETTE_MAX)
        palette = IR_COLOR_PALETTE_DEFAULT;
    data += color_palette[palette];
    data += "</mode></Palettes>";
    return cli->Put("/ISAPI/Image/channels/1/Palettes", data, "application/xml");
}

bool CameraUtils::setDigitalNoiceReduce(int mode, int frameLevel, int interFrameLevel)
{
    if (!cli || mode < IR_DNR_MODE_CLOSE || mode > IR_DNR_MODE_ADVANCED ||
        (mode != IR_DNR_MODE_CLOSE && (frameLevel < 0 || frameLevel > 100)) ||
        (mode == IR_DNR_MODE_ADVANCED && (interFrameLevel < 0 || interFrameLevel > 100)))
        return false;
    std::string data;
    if (mode == IR_DNR_MODE_CLOSE)
    {
        data = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><NoiseReduce><mode>close</mode></NoiseReduce>";
    }
    else if (mode == IR_DNR_MODE_GENERAL)
    {
        data = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><NoiseReduce><mode>general</mode><GeneralMode><generalLevel>" + std::to_string(frameLevel) + "</generalLevel></GeneralMode></NoiseReduce>";
    }
    else
    {
        data = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><NoiseReduce><mode>advanced</mode><AdvancedMode><FrameNoiseReduceLevel>" + std::to_string(frameLevel) + "</FrameNoiseReduceLevel><InterFrameNoiseReduceLevel>" + std::to_string(interFrameLevel) + "</InterFrameNoiseReduceLevel></AdvancedMode></NoiseReduce>";
    }
    return cli->Put("/ISAPI/Image/channels/1/noiseReduce", data, "application/xml");
}

bool CameraUtils::setDigitalDetailEnhancement(bool en, int level)
{
    if (!cli || (en && (level < 0 || level > 100)))
        return false;
    std::string data;
    if (en)
    {
        data = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><DDE><mode>on</mode><GeneralMode><enhanceLevel>" + std::to_string(level) + "</enhanceLevel></GeneralMode></DDE>";
    }
    else
    {
        data = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><DDE><mode>close</mode></DDE>";
    }
    return cli->Put("/ISAPI/Image/channels/1/DDE", data, "application/xml");
}

// Require complete, length-delimited parts; JPEG/RAW bytes may contain arbitrary text.
static bool splitCapture(const std::string &type, const std::string &body, std::string (&parts)[3])
{
    std::string normalized = type;
    for (char &c : normalized)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    size_t pos = normalized.find("boundary=");
    if (pos == std::string::npos)
        return false;
    pos += 9;
    std::string boundary = type.substr(pos, type.find(';', pos) - pos);
    boundary.erase(0, boundary.find_first_not_of(" \t"));
    boundary.erase(boundary.find_last_not_of(" \t") + 1);
    if (boundary.size() >= 2 && boundary.front() == '"' && boundary.back() == '"')
        boundary = boundary.substr(1, boundary.size() - 2);
    if (boundary.empty() || boundary.size() > 128)
        return false;
    const std::string delimiter = "--" + boundary;
    pos = body.find(delimiter);
    for (auto &part : parts)
    {
        if (pos == std::string::npos)
            return false;
        pos += delimiter.size();
        if (body.compare(pos, 2, "\r\n") != 0)
            return false;
        const size_t end = body.find("\r\n\r\n", pos);
        if (end == std::string::npos || end - pos > 8192)
            return false;
        std::string header = body.substr(pos, end - pos);
        for (char &c : header)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        // Only one complete Content-Length line may describe the binary
        // payload. A filename, X-Content-Length or second field cannot set it.
        constexpr char key[] = "\r\ncontent-length:";
        size_t field = header.find(key);
        if (field == std::string::npos || header.find(key, field + 1) != std::string::npos)
            return false;
        field = header.find_first_not_of(" \t", field + sizeof(key) - 1);
        if (field == std::string::npos || !std::isdigit(static_cast<unsigned char>(header[field])))
            return false;
        char *tail;
        const unsigned long length = strtoul(header.c_str() + field, &tail, 10);
        const size_t next = header.find_first_not_of(" \t", tail - header.c_str());
        if ((next != std::string::npos && header.compare(next, 2, "\r\n") != 0) ||
            length == 0 || length > body.size() - end - 4)
            return false;
        pos = end + 4;
        part.assign(body, pos, length);
        pos += length;
        if (body.compare(pos, 2, "\r\n") == 0)
            pos += 2;
        if (body.compare(pos, delimiter.size(), delimiter) != 0)
            return false;
    }
    // A module may append other parts after RAW. Require a complete
    // delimiter line, but leave those optional payloads uninterpreted.
    pos += delimiter.size();
    if (body.compare(pos, 2, "--") == 0)
    {
        pos += 2;
        return pos == body.size() || body.compare(pos, 2, "\r\n") == 0;
    }
    return body.compare(pos, 2, "\r\n") == 0 && pos + 2 < body.size();
}

bool CameraUtils::getPhoto(std::string (&parts)[3], uint32_t timeout, const std::atomic<bool> *enabled)
{
    if (!cli)
        return false;
    auto res = cli->Get("/ISAPI/Thermal/channels/1/thermometry/jpegPicWithAppendData?format=json",
                        timeout, 2 * 1024 * 1024, enabled);
    if (!res ||
        !splitCapture(res->get_header_value("Content-Type"), res->body, parts) ||
        parts[1].size() < 4 || parts[1].compare(0, 2, "\xff\xd8") != 0 ||
        parts[2].size() < thermal::RawBytes || (active && !active->load()))
        return false;
    return !enabled || enabled->load();
}

bool CameraUtils::readJpegWithExtra(const CaptureTarget &base, StorageError *error, PhotoBurst *burst)
{
    if (error)
        *error = StorageError::IO;
    const uint64_t started = monotonicMs();
    std::string parts[3];
    PhotoReceipt receipt;
    if (burst)
        burst->result = PhotoDetail::Unavailable;
    if (base.empty() || !getPhoto(parts, 3000, nullptr) ||
        !writeCapturePair(base, parts[2], parts[1], error, burst ? &receipt : nullptr))
        return false;
    // The first pair is durable before any optional work. On shutdown we
    // still finish the first exposure, but cancel any additional exposures.
    if (burst && burst->active.load())
    {
        try { burst->result = enhance(receipt, parts, burst->active, started); }
        catch (const std::bad_alloc &) { burst->result = PhotoDetail::Unavailable; }
    }
    return true;
}

bool CameraUtils::readPlane(std::string &bytes, const std::atomic<bool> &enabled)
{
    bytes.clear();
    std::string parts[3];
    if (!enabled || !getPhoto(parts, 400, &enabled) || parts[2].size() != thermal::RawBytes)
        return false;
    std::unique_ptr<thermal::Map> map(new thermal::Map);
    if (!thermal::decode(parts[2].data(), parts[2].size(), *map) || !enabled)
        return false;
    bytes.swap(parts[2]);
    return true;
}

bool CameraUtils::setCenterMeasure(bool en)
{
    if (!cli)
        return false;
    const char *path = "/ISAPI/Thermal/channels/1/temperatureCorrect?format=json";
    auto res = cli->Get(path);
    if (!res)
        return false;
    cJSON *root;
    {
        std::lock_guard<std::mutex> lock(jsonParsing);
        root = cJSON_Parse(res->body.c_str());
    }
    auto *overlay = cJSON_GetObjectItem(cJSON_GetObjectItem(root, "TemperatureCorrect"), "streamOverlay");
    if (!cJSON_IsBool(overlay))
    {
        cJSON_Delete(root);
        return false;
    }
    cJSON_SetBoolValue(overlay, en);
    char *data = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!data)
        return false;
    const bool ok = cli->Put(path, data, "application/json");
    cJSON_free(data);
    return ok;
}

bool CameraUtils::calibrateManually()
{
    if (!cli)
        return false;
    return cli->Put("/ISAPI/Image/channels/1/ManualShutterCorrect", "", "application/xml");
}

static bool updateFlag(std::string &xml, const std::string &name, bool value)
{
    auto start = xml.find("<" + name + ">");
    if (start == std::string::npos)
        return false;
    start += name.size() + 2;
    auto end = xml.find("</" + name + ">", start);
    if (end == std::string::npos)
        return false;
    xml.replace(start, end - start, value ? "true" : "false");
    return true;
}

bool CameraUtils::set4117Cursor(bool min, bool max)
{
    if (!cli)
        return false;
    const char *path = "/ISAPI/Thermal/channels/1/thermometry/basicParam";
    auto res = cli->Get(path);
    if (!res)
        return false;
    auto &xml = res->body;
    if (!updateFlag(xml, "displayMaxTemperatureEnabled", max) ||
        !updateFlag(xml, "displayMinTemperatureEnabled", min))
        return false;
    updateFlag(xml, "enabled", true);
    updateFlag(xml, "streamOverlay", true);
    return cli->Put(path, xml, "application/x-www-form-urlencoded; charset=UTF-8");
}
