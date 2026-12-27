#include "httplib.h"
#include "cameraUtils.h"

httplib::Client cli(CAMERA_HOST_URL);
CameraUtils cameraUtils;

#include "cJSON.h"
#include "utils/mediaFile.h"
#include <net/if.h>
#include <unistd.h>

bool CameraUtils::checkCameraConnection()
{
    return if_nametoindex("usb0") != 0;
}

bool CameraUtils::setCameraIP()
{
    return system("ifconfig usb0 192.168.64.32 up") == 0;
}

void CameraUtils::initHTTPClient()
{
    cli.set_basic_auth("admin", "Ab123456");
    cli.set_connection_timeout(0, 500000);
    cli.set_read_timeout(1, 0);
    cli.set_write_timeout(1, 0);
}

TemperatureSample CameraUtils::getTemperature()
{
    const uint64_t start = monotonicMs();
    auto res = cli.Get("/ISAPI/Thermal/channels/1/thermometry/1/rulesTemperatureInfo?format=json");
    if (!res || res->status != 200 || res->body.size() > 65536)
        return {};
    auto sample = parseTemperature(res->body);
    sample.receivedMs = monotonicMs();
    if (sample.receivedMs - start >= 500)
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
    std::string data = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Palettes><mode>";
    if (palette < 0 || palette >= IR_COLOR_PALETTE_MAX)
        palette = IR_COLOR_PALETTE_DEFAULT;
    data += color_palette[palette];
    data += "</mode></Palettes>";
    auto res = cli.Put("/ISAPI/Image/channels/1/Palettes", data, "application/xml");
    return res && res->status == 200;
}

void CameraUtils::setDigitalNoiceReduce(int mode, int frameLevel, int interFrameLevel)
{
    std::string data;
    //= "<?xml version=\"1.0\" encoding=\"UTF-8\"?><DigitalNoiseReduction><mode>";
    if (mode < IR_DNR_MODE_CLOSE || mode > IR_DNR_MODE_ADVANCED)
        mode = IR_DNR_MODE_CLOSE;
    if (frameLevel < 0 || frameLevel > 100)
        frameLevel = 50;
    if (interFrameLevel < 0 || interFrameLevel > 100)
        interFrameLevel = 50;
    if (mode == IR_DNR_MODE_CLOSE)
    {
        data = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><NoiseReduce><mode>close</mode></NoiseReduce>";
    }
    else if (mode == IR_DNR_MODE_GENERAL)
    {
        data = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><NoiseReduce><mode>general</mode><GeneralMode><generalLevel>" + std::to_string(frameLevel) + "</frameLevel></GeneralMode></NoiseReduce>";
    }
    else
    {
        data = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><NoiseReduce><mode>advanced</mode><AdvancedMode><FrameNoiseReduceLevel>" + std::to_string(frameLevel) + "</FrameNoiseReduceLevel><InterFrameNoiseReduceLevel>" + std::to_string(interFrameLevel) + "</InterFrameNoiseReduceLevel></AdvancedMode></NoiseReduce>";
    }
    cli.Put("/ISAPI/Image/channels/1/noiseReduce", data, "application/xml");
}

void CameraUtils::setDigitalDetailEnhancement(bool en, int level)
{
    std::string data;
    if (level < 0 || level > 100)
        level = 50;
    if (en)
    {
        data = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><DDE><mode>on</mode><GeneralMode><enhanceLevel>" + std::to_string(level) + "</enhanceLevel></GeneralMode></DDE>";
    }
    else
    {
        data = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><DDE><mode>close</mode></DDE>";
    }
    cli.Put("/ISAPI/Image/channels/1/DDE", data, "application/xml");
}

// Require complete, length-delimited parts; JPEG/RAW bytes may contain arbitrary text.
static bool splitCapture(const std::string &type, const std::string &body, std::string (&parts)[3])
{
    size_t pos = type.find("boundary=");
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
        const size_t end = body.find("\r\n\r\n", pos);
        if (end == std::string::npos || end - pos > 8192)
            return false;
        std::string header = body.substr(pos, end - pos);
        for (char &c : header)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        size_t field = header.find("content-length:");
        if (field == std::string::npos)
            return false;
        field = header.find_first_not_of(" \t", field + 15);
        if (field == std::string::npos || !std::isdigit(static_cast<unsigned char>(header[field])))
            return false;
        char *tail;
        unsigned long length = strtoul(header.c_str() + field, &tail, 10);
        if ((*tail && *tail != '\r' && *tail != ' ') || length == 0 || length > body.size() - end - 4)
            return false;
        pos = end + 4;
        part.assign(body, pos, length);
        pos += length;
        if (body.compare(pos, 2, "\r\n") == 0)
            pos += 2;
        if (body.compare(pos, delimiter.size(), delimiter) != 0)
            return false;
    }
    return true;
}

bool CameraUtils::readJpegWithExtra(const std::string &base)
{
    auto res = cli.Get("/ISAPI/Thermal/channels/1/thermometry/jpegPicWithAppendData?format=json");
    std::string parts[3];
    if (!res || res->status != 200 || base.empty() ||
        !splitCapture(res->get_header_value("Content-Type"), res->body, parts) ||
        parts[1].size() < 4 || parts[1].compare(0, 2, "\xff\xd8") != 0 ||
        parts[2].size() < 160 * 120 * sizeof(float))
        return false;
    if (!writeNewFile(base + ".raw", parts[2].data(), parts[2].size()))
        return false;
    if (writeNewFile(base + ".jpeg", parts[1].data(), parts[1].size()))
        return true;
    unlink((base + ".raw").c_str());
    return false;
}

bool CameraUtils::setCenterMeasure(bool en)
{
    const char *path = "/ISAPI/Thermal/channels/1/temperatureCorrect?format=json";
    auto res = cli.Get(path);
    if (!res || res->status != 200)
        return false;
    cJSON *root = cJSON_Parse(res->body.c_str());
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
    auto reply = cli.Put(path, data, "application/json");
    cJSON_free(data);
    return reply && reply->status == 200;
}

bool CameraUtils::calibrateManually()
{
    auto res = cli.Put("/ISAPI/Image/channels/1/ManualShutterCorrect", "", "application/xml");
    return res && res->status == 200;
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
    const char *path = "/ISAPI/Thermal/channels/1/thermometry/basicParam";
    auto res = cli.Get(path);
    if (!res || res->status != 200)
        return false;
    auto &xml = res->body;
    if (!updateFlag(xml, "displayMaxTemperatureEnabled", max) ||
        !updateFlag(xml, "displayMinTemperatureEnabled", min))
        return false;
    updateFlag(xml, "enabled", true);
    updateFlag(xml, "streamOverlay", true);
    auto reply = cli.Put(path, xml, "application/x-www-form-urlencoded; charset=UTF-8");
    return reply && reply->status == 200;
}
