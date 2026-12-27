// Fifty independent recordings on one worker and one continuous FFmpeg input.
// All test files are private. An explicit LITHERMAL_DEMO_DIR can retain clip 50.
#include "videoRecorder.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <unistd.h>
#include <vector>
#define TJE_IMPLEMENTATION
#include "utils/tiny_jpeg.h"

namespace
{
constexpr int clips = 50, cycle = 48;
constexpr uint32_t session = 17;
struct Frame
{
    std::string jpeg;
    temperature_point_t values{};
};
std::array<Frame, cycle> scene;

int count(int clip) { return clip == clips ? cycle : 2 + clip % 5; }
int interval(int frame) { return frame % 2 ? 110 : 90; }
bool frozen(int clip, int frame) { return clip == clips && frame >= 20 && frame < 25; }
const Frame &source(int clip, int frame) { return scene[(clip == clips ? frame : clip * 7 + frame) % cycle]; }

std::string base(const char *directory, int clip)
{
    char name[16];
    snprintf(name, sizeof(name), "/CAP%05d", clip);
    return directory + std::string(name);
}

std::string contents(const std::string &path)
{
    std::ifstream input(path, std::ios::binary);
    assert(input);
    return {std::istreambuf_iterator<char>(input), {}};
}

// A synthetic heated rail. Derive measurements from the same temperature
// field as the image, before adding the DEMO label and false-color scale.
void generate(int index)
{
    constexpr int w = PreviewWidth, h = PreviewHeight;
    constexpr int palette[][3] = {{9, 7, 33}, {31, 19, 78}, {81, 28, 125}, {159, 31, 109},
                                  {223, 62, 58}, {252, 131, 36}, {255, 206, 67}, {255, 249, 208}};
    const double phase = 6.283185307179586 * index / cycle;
    const int cx = 153 + int(90 * std::sin(phase)), cy = 119 + int(10 * std::sin(phase * 2));
    const int power = 310 + int(165 * std::cos(phase));
    std::vector<uint8_t> bgr(w * h * 3);
    auto &frame = scene[index];
    auto &v = frame.values;
    int low = 10000, high = 0, sum = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            const int dy = std::abs(y - 120);
            const int dx = std::abs(x - 153);
            int temp = 165 + y / 22 + (x + y) % 3;
            if (dx < 134 && dy < 75)
                temp += 38 + (x % 14 < 8 ? 24 : 4);
            if (dx < 144 && dy < 30)
                temp = 326 - dy * dy / 10;
            if (dx > 107 && dx < 123 && dy < 53)
                temp = 235 + ((dx - 107) % 13) * 4;
            const int radius = (cx - x) * (cx - x) + (cy - y) * (cy - y);
            temp += power * 690 / (690 + radius);
            sum += temp;
            if (temp < low)
            {
                low = temp;
                v.MinTemperaturePoint = {float(x) / (w - 1), float(y) / (h - 1)};
            }
            if (temp > high)
            {
                high = temp;
                v.MaxTemperaturePoint = {float(x) / (w - 1), float(y) / (h - 1)};
            }
            if (x >= w - 12 && x < w - 6 && y >= 30 && y < h - 30)
                temp = 810 - (y - 30) * 650 / (h - 60);
            const int level = std::max(0, std::min(7 * 256 - 1, (temp - 160) * 7 * 256 / 650));
            const int a = level / 256, mix = level % 256;
            auto *pixel = &bgr[3 * (y * w + x)];
            // The project's tiny_jpeg reads BGR, like a camera preview.
            for (int c = 0; c < 3; ++c)
                pixel[2 - c] = (palette[a][c] * (256 - mix) + palette[a + 1][c] * mix) / 256;
        }
    v.minTemperature = low / 10.f;
    v.maxTemperature = high / 10.f;
    v.averageTemperature = sum / (10.f * w * h);
    const char *mark[] = {"###  #### #   #  ## ", "#  # #    ## ## #  #", "#  # ###  # # # #  #",
                          "#  # #    #   # #  #", "###  #### #   #  ## "};
    for (int y = 0; y < 10; ++y)
        for (int x = 0; x < 40; ++x)
            if (mark[y / 2][x / 2] == '#')
                memset(&bgr[3 * ((y + 10) * w + x + 10)], 245, 3);
    auto append = [](void *out, void *data, int n) {
        static_cast<std::string *>(out)->append(static_cast<char *>(data), n);
    };
    assert(tje_encode_with_func(append, &frame.jpeg, 2, w, h, 3, bgr.data()));
}

int descriptors()
{
    DIR *list = opendir("/proc/self/fd");
    assert(list);
    int result = 0;
    while (readdir(list))
        ++result;
    assert(closedir(list) == 0);
    return result;
}

void record(VideoRecorder &writer, VideoCodec &input, const std::string &name, int clip, uint64_t &clock)
{
    const bool logging = clip % 2 == 0;
    assert(writer.requestStart(name, logging ? session : 0));
    assert(!writer.requestStart(name));
    const uint64_t deadline = monotonicMs() + 10000;
    off_t sent = 0;
    for (int i = 0; i < count(clip); ++i)
    {
        const auto &frame = source(clip, i);
        assert(input.readFrame() && input.packetBytes() == frame.jpeg.size());
        TemperatureSample sample;
        sample.session = session;
        sample.sequence = 100 * clip + i;
        sample.receivedMs = clock - 7;
        sample.state = frozen(clip, i) ? TemperatureState::Frozen : TemperatureState::Valid;
        sample.value = frame.values;
        writer.setTemperature(sample);
        writer.submit(input, clock);
        clock += interval(i);
        sent += frame.jpeg.size();
        // Synthetic input can be much faster than a camera. Bound the demo
        // burst without sleeping for a real-time replay or bypassing the queue.
        if ((i + 1) % 8 == 0 && i + 1 < count(clip))
        {
            struct stat st;
            while (stat((name + ".mjpeg").c_str(), &st) || st.st_size < sent)
            {
                assert(monotonicMs() < deadline);
                usleep(1000);
            }
        }
    }
    writer.requestStop();
    while (true)
    {
        bool logError = false;
        const auto state = writer.poll(nullptr, nullptr, &logError);
        assert(!logError);
        if (state == RecordState::Saved)
            break;
        assert(state == RecordState::Stopping && monotonicMs() < deadline);
        usleep(1000);
    }
}

void compare(const temperature_point_t &a, const temperature_point_t &b)
{
    const auto near = [](float x, float y) { return std::abs(x - y) <= 0.00001f; };
    assert(near(a.maxTemperature, b.maxTemperature) && near(a.minTemperature, b.minTemperature) &&
           near(a.averageTemperature, b.averageTemperature) &&
           near(a.MaxTemperaturePoint.positionX, b.MaxTemperaturePoint.positionX) &&
           near(a.MaxTemperaturePoint.positionY, b.MaxTemperaturePoint.positionY) &&
           near(a.MinTemperaturePoint.positionX, b.MinTemperaturePoint.positionX) &&
           near(a.MinTemperaturePoint.positionY, b.MinTemperaturePoint.positionY));
}

void replay(const std::string &name, int clip)
{
    const auto video = name + ".mjpeg", csv = name + RecordingTimelineSuffix;
    assert(contents(name + ".jpeg") == source(clip, 0).jpeg);
    std::atomic<bool> stop{false};
    VideoCodec decoder(stop);
    assert(decoder.open(video.c_str()));
    timeline::Reader reader;
    if (clip % 2 == 0)
    {
        struct stat st;
        assert(stat(video.c_str(), &st) == 0 && reader.open(open(csv.c_str(), O_RDONLY), st.st_size));
    }
    else
        assert(access(csv.c_str(), F_OK) < 0 && errno == ENOENT);
    for (int i = 0; i < count(clip); ++i)
    {
        assert(decoder.readFrame());
        const auto &expected = source(clip, i);
        const auto encoded = decoder.referenceFrame(false);
        const auto *p = encoded.packet.get();
        assert(p && size_t(p->size) == expected.jpeg.size() &&
               !memcmp(p->data, expected.jpeg.data(), expected.jpeg.size()));
        if (clip % 2 == 0)
        {
            timeline::Playback row;
            assert(reader.next(p->data, p->size, row));
            assert(row.delayMs == unsigned(interval(i + 1 == count(clip) ? i - 1 : i)));
            assert(row.valid == !frozen(clip, i));
            if (row.valid)
                compare(row.value, expected.values);
        }
    }
    assert(!decoder.readFrame() && !reader.active());
}

bool emptyDirectory(int fd)
{
    const int duplicate = openat(fd, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (duplicate < 0)
        return false;
    DIR *dir = fdopendir(duplicate);
    if (!dir)
    {
        close(duplicate);
        return false;
    }
    bool empty = true;
    errno = 0;
    while (const auto *entry = readdir(dir))
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
        {
            empty = false;
            break;
        }
    const bool ok = empty && !errno;
    return closedir(dir) == 0 && ok;
}

bool exportDemo(const CaptureTarget &out, const std::string &original)
{
    const int fd = out.directoryFd();
    if (!out.current() || !emptyDirectory(fd))
        return false;
    struct Part
    {
        std::string name, bytes;
        MediaIdentity file;
    };
    Part parts[3];
    int i = 0;
    for (auto *suffix : {".mjpeg", RecordingTimelineSuffix, ".jpeg"})
    {
        parts[i].name = out.leaf(suffix);
        parts[i++].bytes = contents(original + suffix);
    }
    StorageError error;
    bool ok = true;
    for (auto &p : parts)
        ok = ok && out.current() && writeMediaPart(fd, p.name, p.bytes.data(), p.bytes.size(), p.file, error);
    ok = ok && syncStorage(fd, error, true) && out.current();
    for (auto &p : parts)
        ok = ok && p.file.verify(fd, p.name, p.bytes.data(), p.bytes.size());
    if (!ok)
        for (auto &p : parts)
            p.file.rollback(fd, p.name, p.bytes.data(), p.bytes.size());
    return ok;
}
} // namespace

int main()
{
    av_log_set_level(AV_LOG_ERROR);
    CaptureTarget demo;
    if (const char *dir = getenv("LITHERMAL_DEMO_DIR"))
    {
        demo = CaptureTarget(base(dir, clips));
        if (!demo.pin(openStorageDirectory(dir)) || !demo.current() || !emptyDirectory(demo.directoryFd()))
        {
            fputs("LITHERMAL_DEMO_DIR must name an existing empty directory.\n", stderr);
            return 2;
        }
    }
    char root[] = "/tmp/lithermal-loop-XXXXXX";
    assert(mkdtemp(root));
    const int before = descriptors();
    for (int i = 0; i < cycle; ++i)
        generate(i);
    const auto inputPath = std::string(root) + "/input.mjpeg";
    int frames = 0;
    {
        std::ofstream stream(inputPath, std::ios::binary);
        for (int clip = 1; clip <= clips; ++clip)
            for (int i = 0; i < count(clip); ++i)
            {
                stream << source(clip, i).jpeg;
                ++frames;
            }
        stream.close();
        assert(stream.good());
    }

    std::atomic<bool> stop{false};
    VideoCodec input(stop);
    assert(input.open(inputPath.c_str()));
    VideoRecorder writer;
    writer.start();
    const int active = descriptors();
    uint64_t clock = 1000;
    for (int clip = 1; clip <= clips; ++clip)
    {
        record(writer, input, base(root, clip), clip, clock);
        assert(descriptors() == active);
    }
    assert(!input.readFrame() && writer.shutdown());
    input.closeInput();
    assert(unlink(inputPath.c_str()) == 0 && descriptors() == before);

    bool exported = true;
    for (int clip = 1; clip <= clips; ++clip)
    {
        const auto name = base(root, clip);
        replay(name, clip);
        if (demo && clip == clips)
            exported = exportDemo(demo, name);
        assert(descriptors() == before);
        assert(unlink((name + ".jpeg").c_str()) == 0 && unlink((name + ".mjpeg").c_str()) == 0);
        if (clip % 2 == 0)
            assert(unlink((name + RecordingTimelineSuffix).c_str()) == 0);
    }
    assert(rmdir(root) == 0);
    if (!exported)
    {
        fputs("Demo destination changed or the export failed.\n", stderr);
        return 2;
    }
    printf("PASS %d start/stop cycles, %d decoded frames, 25 logs, 5 frozen frames and stable descriptors\n",
           clips, frames);
    if (demo)
        printf("PASS saved demo %s.mjpeg, .jpeg and .t.csv\n", demo.base.c_str());
}
