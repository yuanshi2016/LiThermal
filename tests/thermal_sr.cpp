#include "thermalSR.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

using namespace thermal;
namespace
{
Map burst[4], unchanged[4];
SrMap result;
SrReport estimates;

struct Shift { double x, y; };
const Shift exact[] = {{0, 0}, {0.5, 0}, {0, 0.5}, {0.5, 0.5}};
const Shift jitter[] = {{0, 0}, {1.06, -0.55}, {-0.53, 1.04}, {-1.58, -1.46}};

// Continuous synthetic target with a pair of nearby small hot components.
// Evaluate at the shifted coordinates, without warping an existing image.
double scene(double x, double y)
{
    const auto spot = [=](double cx, double cy, double width) {
        const double dx = (x - cx) / width, dy = (y - cy) / width;
        return std::exp(-0.5 * (dx * dx + dy * dy));
    };
    return 31 + 2 * std::sin(x * 0.36) + 1.3 * std::cos(y * 0.47) + std::sin(x * 0.27 + y * 0.14) +
           7 * spot(26, 22, 1.3) + 11 * spot(140, 51, 1.6) + 14 * spot(93, 94, 2.5) +
           24 * (spot(79.5, 60, 0.62) + spot(81.5, 60, 0.62));
}

void generate(const Shift (&shifts)[4] = exact, double noise = 0)
{
    unsigned seed = 27814117;
    for (int i = 0; i < 4; ++i)
        for (int y = 0; y < Height; ++y)
            for (int x = 0; x < Width; ++x)
            {
                seed = seed * 1664525u + 1013904223u;
                const double disturbance = (double(seed >> 16) / 32768 - 1) * noise;
                burst[i].values[y * Width + x] =
                    float(scene(x + shifts[i].x, y + shifts[i].y) + disturbance);
            }
}

SrStatus run()
{
    std::memcpy(unchanged, burst, sizeof(burst));
    const auto s = reconstruct(burst, result, &estimates);
    assert(std::memcmp(unchanged, burst, sizeof(burst)) == 0);
    return s;
}

float bilinear(int x, int y)
{
    const int a = x / 2, b = y / 2;
    const int c = std::min(a + x % 2, Width - 1), d = std::min(b + y % 2, Height - 1);
    const float *v = burst[0].values;
    return (v[b * Width + a] + v[b * Width + c] + v[d * Width + a] + v[d * Width + c]) / 4;
}

void improve(const Shift (&shifts)[4], double noise, double ratio)
{
    generate(shifts, noise);
    const auto status = run();
    std::printf("status %d  shifts", int(status));
    for (int i = 0; i < 4; ++i)
        std::printf(" (%+.3f,%+.3f / %.3f)", double(estimates.dx[i]), double(estimates.dy[i]),
                    double(estimates.rms[i]));
    std::puts("");
    assert(status == SrStatus::Success);
    float low = 3000, high = -273.15f;
    for (int i = 0; i < 4; ++i)
    {
        assert(std::abs(estimates.dx[i] - shifts[i].x) < 0.05);
        assert(std::abs(estimates.dy[i] - shifts[i].y) < 0.05);
        for (float t : burst[i].values)
        {
            low = std::min(low, t);
            high = std::max(high, t);
        }
    }
    double before = 0, after = 0;
    for (int y = 0; y < SrHeight; ++y)
        for (int x = 0; x < SrWidth; ++x)
        {
            const float v = result.values[y * SrWidth + x];
            assert(v >= low && v <= high);
            if (x % 2 == 0 && y % 2 == 0)
                assert(v == burst[0].values[(y / 2) * Width + x / 2]);
            if (x < 8 || x >= SrWidth - 8 || y < 8 || y >= SrHeight - 8)
                assert(v == bilinear(x, y));
            const double target = scene(x / 2.0, y / 2.0);
            const double db = bilinear(x, y) - target, da = v - target;
            before += db * db;
            after += da * da;
        }
    std::printf("RMS error, whole synthetic image: bilinear %.5f recovered %.5f\n",
                std::sqrt(before / (SrWidth * SrHeight)), std::sqrt(after / (SrWidth * SrHeight)));
    assert(std::sqrt(after / before) < ratio);
}

void reject(SrStatus expected)
{
    std::fill_n(result.values, SrWidth * SrHeight, -10.0f);
    const auto status = run();
    if (status != expected)
        std::printf("expected %d but got %d\n", int(expected), int(status));
    assert(status == expected);
    for (float v : result.values)
        assert(std::isnan(v));
}
}

int main()
{
    static_assert(SrWidth == 320 && SrHeight == 240, "Invalid 2x grid");
    std::setbuf(stdout, nullptr);
    improve(exact, 0, 0.75);
    const auto *line = result.values + 120 * SrWidth;
    const float valley = line[161], minimumPeak = std::min(line[159], line[163]);
    assert(minimumPeak - valley > 4);
    assert(std::min(bilinear(159, 120), bilinear(163, 120)) - bilinear(161, 120) < 1);
    improve(jitter, 0.055, 0.8);
    const Shift reversed[] = {{0, 0}, {-1.5, 1.5}, {0, -2.5}, {2.5, 0}};
    improve(reversed, 0.04, 0.8);
    const Shift wide[] = {{0, 0}, {-3.36, 3.90}, {3.93, -3.43}, {3.61, -2.58}};
    improve(wide, 0.05, 0.8);
    std::puts("PASS unknown shifts, true 2D detail, RAW preservation and borders");

    generate();
    burst[2] = burst[1];
    reject(SrStatus::NoShift);
    generate({{0, 0}, {0, 0}, {0, 0}, {0, 0}});
    reject(SrStatus::NoShift);
    generate({{0, 0}, {-1, 1}, {1, 0}, {1, 1}}, 0.03);
    reject(SrStatus::NoShift);
    // Neighbors on opposite sides of the quarter-pixel boundary can
    // occupy different phase cells yet convey nearly the same observation.
    generate({{0, 0}, {0.42, 0.20}, {0, 0.5}, {0.42, 0.31}});
    reject(SrStatus::NoShift);
    generate({{0, 0}, {0.5, 0}, {1, 0}, {1.5, 0}});
    reject(SrStatus::NoShift);
    for (auto &frame : burst)
        std::fill_n(frame.values, Width * Height, 30.0f);
    reject(SrStatus::LowDetail);
    for (auto &frame : burst)
        for (int i = 0; i < Width * Height; ++i)
            frame.values[i] = float(i % Width);
    reject(SrStatus::LowDetail);
    for (auto &frame : burst)
        for (int i = 0; i < Width * Height; ++i)
            frame.values[i] = float(i % Width % 5 + i / Width % 5);
    reject(SrStatus::LowDetail);
    std::puts("PASS duplicate, integral and one-axis motion, flat, single-axis and periodic targets");

    generate({{0, 0}, {0.5, 0}, {0, 0.5}, {6.5, 0.5}});
    reject(SrStatus::Motion);
    generate();
    for (auto &v : burst[1].values)
        v += 0.6f;
    reject(SrStatus::Motion);
    generate();
    for (int y = 57; y <= 63; ++y)
        for (int x = 76; x < 86; ++x)
            burst[3].values[y * Width + x] = float(scene(x - 1.5, y + 0.5));
    reject(SrStatus::Motion);
    generate();
    burst[2].values[60 * Width + 28] += 30;
    reject(SrStatus::Motion);
    // Both reference and new frames need native-resolution checks because
    // binomial filtering suppresses a period-two signal.
    for (int n : {0, 3})
    {
        generate();
        for (int i = 0; i < Width * Height; ++i)
            burst[n].values[i] += i / Width % 2 ? -2.0f : 2.0f;
        reject(SrStatus::Motion);
    }
    std::puts("PASS excessive movement, drift, independent motion, outlier and alternating lines");

    for (float v : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                    -274.0f, 3000.1f})
    {
        generate();
        burst[3].values[Width * Height - 1] = v;
        reject(SrStatus::Invalid);
    }
    generate();
    assert(reconstruct(burst, result) == SrStatus::Success);
    std::puts("PASS invalid samples, stale output rejection and recovery");
    return 0;
}
