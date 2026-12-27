#pragma once
#include <cstddef>

namespace thermal
{
constexpr int Width = 160;
constexpr int Height = 120;
constexpr std::size_t RawBytes = Width * Height * 4;

// 76,800 bytes. Keep maps off the embedded worker stack.
struct Map
{
    float values[Width * Height];
};

// Zero-based top-left corner. Width and height count included pixels.
struct Rect
{
    int x, y, w, h;
};

struct Stats
{
    float min, max;
    double mean;
    int minX, minY, maxX, maxY;
};

// Exactly one row-major little-endian binary32 plane. Failure invalidates
// the entire destination, so no part of the previous photo can be measured.
bool decode(const void *bytes, std::size_t length, Map &out);

// Global coordinates. Ties keep the first point in row-major order.
// Failure returns NaN temperatures and -1 coordinates.
bool measure(const Map &map, Rect rect, Stats &out);
}
