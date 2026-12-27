// Exercise the real HTTP client and both worker threads on loopback only.
#include "cameraConfig.h"
#include "cameraWorker.h"
#include "utils/thermalFiles.h"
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

static int acceptRequest(const char *path)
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
    settings.enableMaxValueDisplay = 1;
    worker.start();
    worker.update(1, true, settings, events);
    return acceptRequest("Palettes");
}

static void cancelControl(bool temperature)
{
    CameraWorker worker;
    int peer = begin(worker);
    if (temperature)
    {
        assert(transmit(peer, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"));
        close(peer);
        peer = acceptRequest("rulesTemperatureInfo");
    }
    assert(transmit(peer, "HTTP/1.1 200 OK\r\nX-Partial: "));
    const auto start = monotonicMs();
    assert(worker.stop());
    assert(monotonicMs() - start < 350);
    close(peer);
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
            assert(camera.readJpegWithExtra("CAP00008") == success);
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
    drainPhoto(true);
    drainPhoto(false);
    puts("PASS shutdown preserves a delayed RAW photo and bounds a stalled download");
    close(listener);
    assert(chdir("/") == 0 && rmdir(dir) == 0);
    return 0;
}
