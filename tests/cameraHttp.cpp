// Exercise the real HTTP clients and all three worker threads on loopback only.
#include "cameraConfig.h"
#include "cameraWorker.h"
#include "utils/srPhoto.h"
#include "utils/thermalFiles.h"
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <cassert>
#include <cstdio>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int listener;
static uint16_t port;
const CameraConfig &cameraConfig()
{
    static const CameraConfig config{"mock", "test-only", "127.0.0.1", ""};
    return config;
}
std::string CameraConfig::httpUrl() const { return "http://127.0.0.1:" + std::to_string(port); }
bool settings_write(const settingsStorage_t &) { return true; }

static void listenLocally()
{
    listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    assert(bind(listener, reinterpret_cast<sockaddr *>(&address), length) == 0);
    assert(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0);
    assert(listen(listener, 4) == 0);
    port = ntohs(address.sin_port);
}

static int acceptRequest(const char *path, std::string *received = nullptr)
{
    pollfd ready{listener, POLLIN, 0};
    assert(poll(&ready, 1, 3000) == 1);
    const int peer = accept(listener, nullptr, nullptr);
    assert(peer >= 0);
    std::string request;
    for (;;)
    {
        char data[2048];
        const auto n = recv(peer, data, sizeof(data), 0);
        assert(n > 0);
        request.append(data, n);
        const auto end = request.find("\r\n\r\n");
        if (end == std::string::npos)
            continue;
        const auto field = request.find("Content-Length: ");
        if (field == std::string::npos ||
            request.size() >= end + 4 + std::stoul(request.substr(field + 16)))
            break;
    }
    assert(request.find(path) != std::string::npos);
    assert(request.find("Authorization: Basic bW9jazp0ZXN0LW9ubHk=\r\n") != std::string::npos);
    if (received)
        *received = request;
    return peer;
}

static bool transmit(int peer, const std::string &bytes)
{
    size_t pos = 0;
    while (pos < bytes.size())
    {
        auto n = send(peer, bytes.data() + pos, bytes.size() - pos, MSG_NOSIGNAL);
        if (n <= 0)
            return false;
        pos += n;
    }
    return true;
}

static void trickle(int peer, const std::atomic<bool> &done)
{
    const auto start = monotonicMs();
    while (!done && transmit(peer, "x"))
    {
        assert(monotonicMs() - start < 5000);
        usleep(60000); // Shorter than the per-read timeout.
    }
}

static int begin(CameraWorker &worker)
{
    CameraEvents events;
    settingsStorage_t settings{};
    worker.start();
    worker.update(1, true, settings, events);
    assert(events.control == CameraControlState::Pending);
    return acceptRequest("Palettes");
}

static void cancelControl(bool temperature)
{
    CameraWorker worker;
    const int control = begin(worker);
    assert(transmit(control, "HTTP/1.1 200 OK\r\nX-Partial: "));
    int sample = -1;
    if (temperature)
    {
        CameraEvents events;
        settingsStorage_t settings{};
        settings.enableMaxValueDisplay = 1;
        worker.update(1, true, settings, events);
        sample = acceptRequest("rulesTemperatureInfo");
        assert(transmit(sample, "HTTP/1.1 200 OK\r\nX-Partial: "));
    }
    const auto start = monotonicMs();
    assert(worker.stop());
    assert(monotonicMs() - start < 350);
    close(control);
    if (sample >= 0)
        close(sample);
}

static void reply(int fd, const std::string &body = {}, bool success = true)
{
    const std::string status = success ? "200 OK" : "400 Bad Request";
    assert(transmit(fd, "HTTP/1.1 " + status + "\r\nContent-Length: " +
                        std::to_string(body.size()) + "\r\n\r\n" + body));
    close(fd);
}

static void independentRequests()
{
    CameraWorker worker;
    CameraEvents events;
    settingsStorage_t settings{};
    settings.enableMaxValueDisplay = 1;
    reply(begin(worker));
    const int center = acceptRequest("GET /ISAPI/Thermal/channels/1/temperatureCorrect");
    worker.update(1, true, settings, events, true);
    const int sample = acceptRequest("rulesTemperatureInfo");
    // Both responses use cJSON on different owners. The control PUT must
    // never hold up the next GET, even if the module doesn't acknowledge it.
    reply(center, R"({"TemperatureCorrect":{"streamOverlay":true}})");
    reply(sample, R"({"ThermometryRulesTemperatureInfoList":{
        "ThermometryRulesTemperatureInfo":[{"isFreezedata":true}]}})");
    std::string request, other;
    int put = acceptRequest("", &request);
    int next = acceptRequest("", &other);
    if (request.find("rulesTemperatureInfo") != std::string::npos)
    {
        std::swap(put, next);
        request.swap(other);
    }
    assert(request.find("PUT /ISAPI/Thermal/channels/1/temperatureCorrect") == 0);
    assert(request.find("\"streamOverlay\":false") != std::string::npos);
    assert(other.find("rulesTemperatureInfo") != std::string::npos);
    auto frozen = worker.update(1, true, settings, events, true);
    assert(frozen.state == TemperatureState::Frozen && frozen.sequence);
    assert(events.recordingSample.sequence == frozen.sequence && events.control == CameraControlState::Pending);
    reply(next, R"({"ThermometryRulesTemperatureInfoList":{"ThermometryRulesTemperatureInfo":[{
        "maxTemperature":45,"minTemperature":-5,"averageTemperature":20,"isFreezedata":false,
        "MaxTemperaturePoint":{"positionX":1,"positionY":0},"MinTemperaturePoint":{"positionX":0,"positionY":1}}]}})");
    const int pending = acceptRequest("rulesTemperatureInfo");
    const auto live = worker.update(1, true, settings, events, true);
    assert(live.state == TemperatureState::Valid && live.value.minTemperature == -5);
    assert(events.recordingSample.sequence == live.sequence && live.sequence != frozen.sequence);
    assert(worker.capture("obsolete", {}));
    const int photo = acceptRequest("jpegPicWithAppendData");

    // Dropping the session cancels all three requests. A new session that
    // happens to reuse the ID must start from scratch.
    const auto start = monotonicMs();
    worker.update(0, false, settings, events);
    assert(events.control == CameraControlState::Idle && !events.recordingSample.sequence);
    for (int peer : {put, pending, photo})
    {
        pollfd p{peer, POLLIN, 0};
        assert(poll(&p, 1, 350) == 1);
        char byte;
        assert(recv(peer, &byte, 1, MSG_DONTWAIT) == 0);
        close(peer);
    }
    while (worker.capturePending())
    {
        assert(monotonicMs() - start < 450);
        usleep(1000);
    }
    worker.update(1, false, settings, events);
    assert(events.control == CameraControlState::Pending && events.photoFailed);
    assert(events.photoError == StorageError::IO && access("obsolete.raw", F_OK) != 0);
    const int restarted = acceptRequest("Palettes");
    assert(worker.stop());
    close(restarted);
}

static void imageControls()
{
    std::thread client([] {
        CameraUtils camera;
        assert(!camera.setDigitalNoiceReduce(IR_DNR_MODE_GENERAL, 15, 0));
        assert(!camera.setDigitalDetailEnhancement(true, 15));
        camera.initHTTPClient();
        assert(!camera.setDigitalNoiceReduce(9, 0, 0));
        assert(!camera.setDigitalNoiceReduce(IR_DNR_MODE_GENERAL, -1, 0));
        assert(!camera.setDigitalNoiceReduce(IR_DNR_MODE_ADVANCED, 17, 101));
        assert(!camera.setDigitalDetailEnhancement(true, -1));
        assert(camera.setDigitalNoiceReduce(IR_DNR_MODE_GENERAL, 37, 0));
        assert(camera.setDigitalNoiceReduce(IR_DNR_MODE_ADVANCED, 0, 100));
        assert(!camera.setDigitalNoiceReduce(IR_DNR_MODE_CLOSE, 0, 0));
        assert(camera.setDigitalDetailEnhancement(true, 64));
        assert(!camera.setDigitalDetailEnhancement(false, 0));
    });
    auto expect = [](const std::string &path, const std::string &body, bool success) {
        std::string request;
        const int fd = acceptRequest(("PUT /ISAPI/Image/channels/1/" + path).c_str(), &request);
        assert(request.find("Content-Type: application/xml\r\n") != std::string::npos);
        assert(request.substr(request.find("\r\n\r\n") + 4) ==
               "<?xml version=\"1.0\" encoding=\"UTF-8\"?>" + body);
        reply(fd, {}, success);
    };
    expect("noiseReduce", "<NoiseReduce><mode>general</mode><GeneralMode><generalLevel>37</generalLevel>"
                          "</GeneralMode></NoiseReduce>", true);
    expect("noiseReduce", "<NoiseReduce><mode>advanced</mode><AdvancedMode>"
                          "<FrameNoiseReduceLevel>0</FrameNoiseReduceLevel>"
                          "<InterFrameNoiseReduceLevel>100</InterFrameNoiseReduceLevel>"
                          "</AdvancedMode></NoiseReduce>", true);
    expect("noiseReduce", "<NoiseReduce><mode>close</mode></NoiseReduce>", false);
    expect("DDE", "<DDE><mode>on</mode><GeneralMode><enhanceLevel>64</enhanceLevel></GeneralMode></DDE>", true);
    expect("DDE", "<DDE><mode>close</mode></DDE>", false);
    client.join();
}

static void scheduledImageControls()
{
    CameraWorker worker;
    CameraEvents events;
    settingsStorage_t settings{};
    const auto awaitState = [&](CameraControlState expected) {
        const auto start = monotonicMs();
        do
        {
            worker.update(1, true, settings, events);
            if (events.control == expected)
                return;
            usleep(1000);
        } while (monotonicMs() - start < 1200);
        assert(false);
    };
    reply(begin(worker));
    reply(acceptRequest("GET /ISAPI/Thermal/channels/1/temperatureCorrect"),
          R"({"TemperatureCorrect":{"streamOverlay":false}})");
    reply(acceptRequest("PUT /ISAPI/Thermal/channels/1/temperatureCorrect"));
    reply(acceptRequest("GET /ISAPI/Thermal/channels/1/thermometry/basicParam"),
          "<Thermometry><displayMaxTemperatureEnabled>false</displayMaxTemperatureEnabled>"
          "<displayMinTemperatureEnabled>false</displayMinTemperatureEnabled></Thermometry>");
    reply(acceptRequest("PUT /ISAPI/Thermal/channels/1/thermometry/basicParam"));
    settings.noiseSpatial = 31;
    settings.detailStrength = 77;
    awaitState(CameraControlState::Submitted);
    pollfd ready{listener, POLLIN, 0};
    assert(poll(&ready, 1, 100) == 0);
    settings.noiseMode = settings.detailMode = 2;
    awaitState(CameraControlState::Pending);
    std::string request;
    int peer = acceptRequest("PUT /ISAPI/Image/channels/1/noiseReduce", &request);
    assert(request.find("<generalLevel>31</generalLevel>") != std::string::npos);
    reply(peer, {}, false);
    peer = acceptRequest("PUT /ISAPI/Image/channels/1/DDE", &request);
    assert(request.find("<enhanceLevel>77</enhanceLevel>") != std::string::npos);
    reply(peer);
    awaitState(CameraControlState::Failed);
    settings.noiseMode = settings.detailMode = 0;
    awaitState(CameraControlState::Submitted);
    assert(poll(&ready, 1, 150) == 0);
    assert(worker.stop());
}

static void deadline(bool temperature)
{
    std::atomic<bool> done{false};
    std::thread client([&] {
        CameraUtils camera;
        camera.initHTTPClient();
        if (temperature)
            assert(camera.getTemperature().state == TemperatureState::Stale);
        else
            assert(!camera.calibrateManually());
        done = true;
    });
    const int peer = acceptRequest(temperature ? "rulesTemperatureInfo" : "ManualShutterCorrect");
    const auto start = monotonicMs();
    assert(transmit(peer, temperature ? "HTTP/1.1 200 OK\r\nX-Partial: " :
                                        "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n"));
    trickle(peer, done);
    client.join();
    const auto elapsed = monotonicMs() - start;
    const unsigned budget = temperature ? 500 : 1500;
    assert(elapsed + 150 >= budget && elapsed < budget + 400);
    close(peer);
}

static void tooLarge(const std::string &response)
{
    std::thread client([] {
        CameraUtils camera;
        camera.initHTTPClient();
        assert(!camera.calibrateManually());
    });
    const int peer = acceptRequest("ManualShutterCorrect");
    const auto start = monotonicMs();
    transmit(peer, response); // Early rejection may close the socket mid-send.
    client.join();
    assert(monotonicMs() - start < 700);
    close(peer);
}

static std::string readFile(const char *path)
{
    std::ifstream file(path, std::ios::binary);
    assert(file);
    return {std::istreambuf_iterator<char>(file), {}};
}

static void burstCapture()
{
    const auto jpeg = readFile(TEST_FIXTURES "/yuv420.jpg");
    std::string raw[4];
    static_assert(sizeof(float) == 4, "IEEE binary32 required");
    for (int frame = 0; frame < 4; ++frame)
    {
        raw[frame].resize(thermal::RawBytes);
        for (int i = 0; i < thermal::Width * thermal::Height; ++i)
        {
            const double x = i % thermal::Width + (frame & 1) * .5;
            const double y = i / thermal::Width + (frame >> 1) * .5;
            const float point = 31 + 2 * std::sin(.36 * x) + 1.3 * std::cos(.47 * y) +
                                std::sin(.27 * x + .14 * y) + std::cos(.13 * x - .19 * y);
            uint32_t bits;
            std::memcpy(&bits, &point, sizeof(bits));
            for (int b = 0; b < 4; ++b)
                raw[frame][4 * i + b] = char(bits >> (8 * b));
        }
    }
    enum Scenario { Good, Repeated, Cancel, Timeout, Replaced, Occupied };
    for (Scenario scenario : {Good, Repeated, Cancel, Timeout, Replaced, Occupied})
    {
        std::atomic<bool> active{true};
        PhotoBurst burst{active};
        std::thread client([&] {
            CameraUtils camera;
            camera.initHTTPClient();
            StorageError error = StorageError::IO;
            assert(camera.readJpegWithExtra("CAP00012", &error, &burst));
            assert(error == StorageError::None);
        });
        int stalled = -1;
        uint64_t stopped = 0;
        for (int frame = 0; frame < 4; ++frame)
        {
            const int peer = acceptRequest("jpegPicWithAppendData");
            if (frame == 1)
            {
                assert(readFile("CAP00012.jpeg") == jpeg && readFile("CAP00012.raw") == raw[0]);
                if (scenario == Cancel || scenario == Timeout)
                {
                    stopped = monotonicMs();
                    stalled = peer;
                    if (scenario == Cancel)
                        active = false;
                    break;
                }
                if (scenario == Replaced)
                {
                    std::ofstream("replacement", std::ios::binary) << raw[1];
                    assert(rename("replacement", "CAP00012.raw") == 0);
                }
                if (scenario == Occupied)
                    assert(symlink("CAP00012.raw", "CAP00012.sr.jpg") == 0);
            }
            std::string body;
            for (const auto &part : {std::string("{}"), jpeg, raw[scenario == Repeated ? 0 : frame]})
                body += "--Burst\r\nContent-Length: " + std::to_string(part.size()) + "\r\n\r\n" + part + "\r\n";
            body += "--Burst--\r\n";
            assert(transmit(peer, "HTTP/1.1 200 OK\r\nContent-Type: multipart/mixed; boundary=Burst\r\n"
                                  "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
            close(peer);
        }
        client.join();
        if (stalled >= 0)
        {
            assert(monotonicMs() - stopped < (scenario == Cancel ? 450 : 950));
            close(stalled);
        }
        assert(readFile("CAP00012.jpeg") == jpeg);
        assert(readFile("CAP00012.raw") == raw[scenario == Replaced ? 1 : 0]);
        if (scenario == Good)
        {
            assert(burst.result == PhotoDetail::Enhanced);
            GalleryCapture source;
            int fd = openGalleryMedia(".", 12, true, source);
            assert(fd >= 0 && close(fd) == 0);
            fd = verifiedSuperPhoto(".", source);
            assert(fd >= 0 && close(fd) == 0);
            assert(unlink("CAP00012.sr.jpg") == 0);
        }
        else if (scenario == Occupied)
        {
            assert(burst.result == PhotoDetail::WriteFailed);
            struct stat file{};
            assert(lstat("CAP00012.sr.jpg", &file) == 0 && S_ISLNK(file.st_mode));
            assert(unlink("CAP00012.sr.jpg") == 0);
        }
        else
        {
            assert(burst.result == (scenario == Repeated ? PhotoDetail::NoShift :
                                    scenario == Replaced ? PhotoDetail::WriteFailed : PhotoDetail::Unavailable));
            assert(access("CAP00012.sr.jpg", F_OK) != 0);
        }
        assert(unlink("CAP00012.raw") == 0 && unlink("CAP00012.jpeg") == 0);
    }
    puts("PASS RAW burst, repeated frames, cancellation, timeout, source replacement and occupied output");
}

static void syntheticCapture()
{
    const std::string jpeg = readFile(TEST_FIXTURES "/yuv420.jpg");
    std::string raw(thermal::RawBytes, '\0');
    const auto setPoint = [&](int x, int y, float temp) {
        uint32_t bits;
        memcpy(&bits, &temp, sizeof(bits));
        const size_t pos = (y * thermal::Width + x) * 4;
        for (size_t i = 0; i < 4; ++i)
            raw[pos + i] = char((bits >> (i * 8)) & 255);
    };
    setPoint(0, 0, -12.5f);
    setPoint(158, 119, 10.25f);
    setPoint(159, 119, 42.25f);
    // The USB reader reuses the same multipart parser, writes no photo
    // and accepts exactly the real, finite 160x120 samples.
    for (int kind = 0; kind < 4; ++kind)
    {
        auto plane = raw;
        if (kind == 1)
            plane.resize(plane.size()+4);
        if (kind == 2)
            plane.replace(plane.size()-4, 4, "\x00\x00\xc0\x7f", 4);
        std::atomic<bool> enabled{true};
        std::thread client([&] {
            CameraUtils camera;
            camera.initHTTPClient();
            std::string received = "old";
            assert(camera.readPlane(received, enabled) == (kind == 0));
            assert(received == (kind ? std::string() : raw));
        });
        int peer = acceptRequest("jpegPicWithAppendData");
        if (kind == 3)
            enabled = false;
        else
        {
            std::string body;
            for (const auto &part : {std::string("{}"), jpeg, plane})
                body += "--Raw\r\nContent-Length: " + std::to_string(part.size()) + "\r\n\r\n" + part + "\r\n";
            body += "--Raw--\r\n";
            assert(transmit(peer, "HTTP/1.1 200 OK\r\nContent-Type: multipart/mixed; boundary=Raw\r\n"
                                  "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
        }
        client.join();
        close(peer);
    }
    puts("PASS USB RAW preserves actual measurements and rejects bad, cancelled or overlong replies");
    auto capture = [&](const std::string &bytes, const std::string &lengthHeader,
                       const std::string &end, bool success) {
        std::string body;
        for (const auto &part : {std::string("{}"), jpeg})
            body += "--Test123\r\nContent-Length: " + std::to_string(part.size()) + "\r\n\r\n" + part + "\r\n";
        body += "--Test123\r\nContent-Type: application/octet-stream\r\n" + lengthHeader +
                "\r\nContent-Disposition: attachment\r\n\r\n" + bytes + "\r\n--Test123" + end;
        std::thread client([=] {
            CameraUtils camera;
            camera.initHTTPClient();
            StorageError error = StorageError::Changed;
            assert(camera.readJpegWithExtra("CAP00008", &error) == success);
            assert(error == (success ? StorageError::None : StorageError::IO));
        });
        const int peer = acceptRequest("jpegPicWithAppendData");
        assert(transmit(peer, "HTTP/1.1 200 OK\r\nContent-Type: multipart/mixed; Boundary=\"Test123\"\r\n"
                              "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body));
        close(peer);
        client.join();
        if (!success)
        {
            assert(access("CAP00008.jpeg", F_OK) != 0 && access("CAP00008.raw", F_OK) != 0);
            return;
        }

        assert(readFile("CAP00008.jpeg") == jpeg && readFile("CAP00008.raw") == bytes);
        GalleryCapture source;
        const int file = openGalleryMedia(".", 8, true, source);
        assert(file >= 0 && close(file) == 0);
        std::unique_ptr<thermal::Map> map(new thermal::Map);
        if (bytes.size() == thermal::RawBytes)
        {
            assert(thermal::loadMap(".", source, *map));
            thermal::Stats stats;
            assert(thermal::measure(*map, {0, 0, thermal::Width, thermal::Height}, stats));
            assert(stats.min == -12.5f && stats.minX == 0 && stats.minY == 0);
            assert(stats.max == 42.25f && stats.maxX == 159 && stats.maxY == 119);
            assert(thermal::measure(*map, {158, 119, 2, 1}, stats) && stats.mean == 26.25);
            std::string csv;
            assert(thermal::exportCsv(".", source, *map, {158, 119, 2, 1}, nullptr, nullptr, csv));
            assert(readFile(csv.c_str()).find("CAP00008,,158,119,10.25,,\r\nCAP00008,,159,119,42.25,,\r\n")
                   != std::string::npos);
            assert(unlink(csv.c_str()) == 0 && rmdir("ThermalCSV") == 0);
        }
        else
            assert(!thermal::loadMap(".", source, *map));
        assert(unlink("CAP00008.jpeg") == 0 && unlink("CAP00008.raw") == 0);
    };
    const std::string field = "Content-Length: 76800";
    capture(raw, "cOntent-Length:\t76800 \t", "--\r\n", true);
    // Archive an unknown, longer plane intact, but never present a measurement.
    capture(raw + "--Test123", "Content-Length: 76809", "--", true);
    capture(raw, "X-" + field, "--", false);
    capture(raw, field + "\r\n" + field, "--", false);
    capture(raw, field + " extra", "--", false);
    capture(raw, field, "-incomplete", false);
    capture(raw.substr(0, raw.size() - 1), "Content-Length: 76799", "--", false);
    capture(raw, "Content-Length: 76804", "--", false);
    puts("PASS synthetic HTTP -> JPEG/RAW -> coordinates, ROI, CSV and malformed length rejection");
}

static void drainPhoto(bool successful)
{
    CameraWorker worker;
    const int control = begin(worker); // Leave this request blocked across stop().
    assert(worker.capture("photo", {}));
    const int photo = acceptRequest("jpegPicWithAppendData");
    std::atomic<bool> done{false};
    const auto start = monotonicMs();
    std::thread closer([&] {
        assert(worker.stop() == successful);
        done = true;
    });
    if (successful)
    {
        usleep(120000);
        assert(!done);
        std::string parts;
        for (const auto &part : {std::string("{}"), std::string("\xff\xd8xx\xff\xd9"), std::string(76800, 'x')})
            parts += "--boundary\r\nContent-Length: " + std::to_string(part.size()) + "\r\n\r\n" + part + "\r\n";
        parts += "--boundary--\r\n";
        assert(transmit(photo, "HTTP/1.1 200 OK\r\nContent-Type: multipart/mixed; boundary=boundary\r\n"
                               "Content-Length: " + std::to_string(parts.size()) + "\r\n\r\n" + parts));
    }
    else
    {
        assert(transmit(photo, "HTTP/1.1 200 OK\r\nContent-Length: 100000\r\n\r\n"));
        trickle(photo, done);
    }
    closer.join();
    const auto elapsed = monotonicMs() - start;
    close(control);
    close(photo);
    if (successful)
    {
        struct stat file{};
        assert(stat("photo.raw", &file) == 0 && file.st_size == 76800);
        assert(stat("photo.jpeg", &file) == 0 && file.st_size == 6);
        assert(unlink("photo.jpeg") == 0 && unlink("photo.raw") == 0);
    }
    else
    {
        assert(elapsed >= 2800 && elapsed < 3500);
        assert(access("photo.raw", F_OK) != 0 && access("photo.jpeg", F_OK) != 0);
    }
}

int main()
{
    char dir[] = "/tmp/lithermal-http-XXXXXX";
    assert(mkdtemp(dir) && chdir(dir) == 0);
    listenLocally();
    cancelControl(false);
    cancelControl(true);
    puts("PASS shutdown cancels stalled configuration and temperature reads");
    independentRequests();
    puts("PASS simultaneous control, temperature and RAW requests, freeze and session cancellation");
    imageControls();
    puts("PASS DNR and DDE XML, range checks and rejected HTTP submissions");
    scheduledImageControls();
    puts("PASS worker leaves optional image controls untouched by default and surfaces HTTP failures");
    deadline(true);
    deadline(false);
    puts("PASS request deadlines cover trickled response headers and bodies");
    tooLarge("HTTP/1.1 200 OK\r\nContent-Length: 65537\r\n\r\n");
    tooLarge("HTTP/1.1 200 " + std::string(8192, 'x') + "\r\nContent-Length: 0\r\n\r\n");
    tooLarge("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 " +
             std::string(8192, 'x') + "\r\nContent-Length: 0\r\n\r\n");
    tooLarge("HTTP/1.1 200 OK\r\nX-Long: " + std::string(17000, 'x'));
    tooLarge("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n10001\r\n" +
             std::string(65537, 'x') + "\r\n0\r\n\r\n");
    tooLarge("HTTP/1.1 200 OK\r\n\r\n" + std::string(65537, 'x'));
    puts("PASS oversized headers, fixed, chunked and close-delimited bodies rejected");
    syntheticCapture();
    burstCapture();
    drainPhoto(true);
    drainPhoto(false);
    puts("PASS shutdown preserves a delayed RAW photo and bounds a stalled download");
    close(listener);
    assert(chdir("/") == 0 && rmdir(dir) == 0);
    return 0;
}
