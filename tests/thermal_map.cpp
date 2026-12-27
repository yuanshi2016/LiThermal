#include "thermalMap.h"
#include <algorithm>
#include <cassert>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>

using namespace thermal;

static_assert(Width == 160 && Height == 120 && RawBytes == 76800, "Unexpected RAW layout");
static_assert(sizeof(Map) == RawBytes, "A map must hold exactly one plane");
static Map map;
alignas(4) static unsigned char storage[RawBytes + 5];
static auto *const raw = storage + 1; // Exercise unaligned input on ARM.
constexpr Rect all{0, 0, Width, Height};

static void putBits(int index, std::uint32_t bits)
{
    for (int i = 0; i < 4; ++i)
        raw[index * 4 + i] = static_cast<unsigned char>(bits >> (8 * i));
}

static void put(int index, float value)
{
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    putBits(index, bits);
}

static void expectInvalid(Rect rect)
{
    Stats stats{};
    assert(!measure(map, rect, stats));
    assert(std::isnan(stats.min) && std::isnan(stats.max) && std::isnan(stats.mean));
    assert(stats.minX == -1 && stats.minY == -1 && stats.maxX == -1 && stats.maxY == -1);
}

static void reject(const void *bytes, std::size_t length)
{
    std::fill_n(map.values, Width * Height, 17.0f);
    assert(!decode(bytes, length, map));
    for (float value : map.values)
        assert(std::isnan(value));
    expectInvalid(all);
    expectInvalid({0, 0, 1, 1});
    expectInvalid({Width - 1, Height - 1, 1, 1});
}

static void decoding()
{
    // Independent byte fixture for 25, -12.5 and 1 degrees.
    const unsigned char values[] = {0, 0, 0xc8, 0x41, 0, 0, 0x48, 0xc1, 0, 0, 0x80, 0x3f};
    std::memcpy(raw, values, sizeof(values));
    assert(decode(raw, RawBytes, map));
    assert(map.values[0] == 25.0f && map.values[1] == -12.5f && map.values[2] == 1.0f);
    reject(nullptr, RawBytes);
    const std::size_t sizes[] = {0, 1, 3, RawBytes - 4, RawBytes - 1, RawBytes + 1, RawBytes + 4,
                                 std::numeric_limits<std::size_t>::max()};
    for (auto size : sizes)
        reject(raw, size);

    const float low = -273.15f, high = 3000.0f;
    const int last = Width * Height - 1;
    put(0, low);
    put(last, high);
    assert(decode(raw, RawBytes, map));
    Stats stats;
    assert(measure(map, all, stats) && stats.min == low && stats.max == high);
    for (int index : {0, Width * Height / 2, last})
    {
        // Signed infinities, quiet and signaling NaNs, and the first floats
        // immediately outside the accepted range.
        for (auto bits : {0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7f800001u, 0xffc00001u})
        {
            putBits(index, bits);
            reject(raw, RawBytes);
        }
        for (auto value : {std::nextafter(low, -1000.0f), std::nextafter(high, 4000.0f)})
        {
            put(index, value);
            reject(raw, RawBytes);
        }
        put(index, 0.0f);
    }
    assert(decode(raw, RawBytes, map));
    puts("PASS exact byte count, little endian, unaligned data, float limits and full invalidation");
}

static float ramp(int x, int y)
{
    // Strictly increasing in each direction with exactly representable steps.
    return -160.0f + 2.0f * y + x / 128.0f;
}

static void checkRamp(Rect rect)
{
    Stats s;
    assert(measure(map, rect, s));
    const int right = rect.x + rect.w - 1, bottom = rect.y + rect.h - 1;
    assert(s.minX == rect.x && s.minY == rect.y && s.maxX == right && s.maxY == bottom);
    assert(s.min == ramp(rect.x, rect.y) && s.max == ramp(right, bottom));
    assert(s.mean == (double(s.min) + s.max) / 2);
}

static void direction()
{
    for (int y = 0; y < Height; ++y)
        for (int x = 0; x < Width; ++x)
            put(y * Width + x, ramp(x, y));
    assert(decode(raw, RawBytes, map));
    for (int y = 0; y < Height; ++y)
    {
        checkRamp({0, y, Width, 1});
        for (int x = 0; x < Width; ++x)
            checkRamp({x, y, 1, 1});
    }
    for (int x = 0; x < Width; ++x)
        checkRamp({x, 0, 1, Height});
    checkRamp({11, 13, 23, 9});
    checkRamp({Width - 2, Height - 3, 2, 3});
    checkRamp(all);
    std::memcpy(map.values, raw, RawBytes);
    assert(decode(map.values, RawBytes, map));
    checkRamp(all);
    puts("PASS all 19200 point coordinates, rows, columns, edge rectangles and in-place decode");
}

static void statistics()
{
    const Rect box{40, 30, 4, 3};
    std::fill_n(map.values, Width * Height, -10.0f);
    Stats s;
    assert(measure(map, box, s));
    assert(s.min == -10 && s.max == -10 && s.mean == -10);
    assert(s.minX == 40 && s.minY == 30 && s.maxX == 40 && s.maxY == 30);

    map.values[30 * Width + 43] = map.values[31 * Width + 40] = -18.0f;
    map.values[31 * Width + 42] = map.values[32 * Width + 41] = -3.0f;
    map.values[30 * Width + 44] = 3000.0f; // Immediately outside the right edge.
    map.values[33 * Width + 40] = -200.0f;
    assert(measure(map, box, s));
    assert(s.min == -18 && s.minX == 43 && s.minY == 30);
    assert(s.max == -3 && s.maxX == 42 && s.maxY == 31);
    assert(s.mean == -122.0 / 12.0);

    for (float bad : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                      -274.0f, 3001.0f})
    {
        map.values[32 * Width + 43] = bad;
        expectInvalid(box);
    }

    // A float accumulator would lose the fractional part of this average.
    for (int i = 0; i < Width * Height; ++i)
        map.values[i] = 3000.0f - (i % 2) / 2048.0f;
    assert(measure(map, all, s));
    assert(s.mean == 3000.0 - 1.0 / 4096.0);
    puts("PASS negative temperatures, first tied extrema, global coordinates and double mean");
}

int main()
{
    decoding();
    direction();
    statistics();
    const Rect bad[] = {
        {-1, 0, 1, 1}, {0, -1, 1, 1}, {Width, 0, 1, 1}, {0, Height, 1, 1},
        {0, 0, 0, 1}, {0, 0, 1, 0}, {0, 0, -1, 1}, {0, 0, 1, -1},
        {1, 0, Width, 1}, {0, 1, 1, Height}, {Width - 1, Height - 1, 2, 2},
        {INT_MIN, 0, 1, 1}, {0, INT_MIN, 1, 1}, {INT_MAX, 0, 1, 1}, {0, INT_MAX, 1, 1},
        {1, 1, INT_MIN, 1}, {1, 1, 1, INT_MIN}, {1, 1, INT_MAX, 1}, {1, 1, 1, INT_MAX}
    };
    for (auto rect : bad)
        expectInvalid(rect);
    puts("PASS empty, negative, out-of-bounds and overflowing rectangles");
    return 0;
}
