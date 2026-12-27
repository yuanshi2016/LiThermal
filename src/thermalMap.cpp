#include "thermalMap.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace thermal
{
static_assert(CHAR_BIT == 8 && sizeof(float) == 4 && std::numeric_limits<float>::is_iec559,
              "Thermal RAW requires IEEE 754 binary32");

static bool valid(float value)
{
    // Match the HTTP sanity checks at the precision of the stored samples.
    return std::isfinite(value) && value >= -273.15f && value <= 3000.0f;
}

static bool invalidate(Map &out)
{
    std::fill_n(out.values, Width * Height, std::numeric_limits<float>::quiet_NaN());
    return false;
}

bool decode(const void *bytes, std::size_t length, Map &out)
{
    if (!bytes || length != RawBytes)
        return invalidate(out);
    const auto *p = static_cast<const unsigned char *>(bytes);
    for (float &value : out.values)
    {
        // The source can be unaligned, or the caller may reuse the map's storage.
        const std::uint32_t bits = std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) |
                                   (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
        std::memcpy(&value, &bits, sizeof(value));
        if (!valid(value))
            return invalidate(out);
        p += 4;
    }
    return true;
}

bool measure(const Map &map, Rect rect, Stats &out)
{
    const float invalid = std::numeric_limits<float>::quiet_NaN();
    out = {invalid, invalid, invalid, -1, -1, -1, -1};
    // Validate the origin before subtraction. No unchecked x+w or y+h.
    if (rect.x < 0 || rect.x >= Width || rect.y < 0 || rect.y >= Height ||
        rect.w <= 0 || rect.w > Width - rect.x || rect.h <= 0 || rect.h > Height - rect.y)
        return false;

    const float first = map.values[rect.y * Width + rect.x];
    Stats stats{first, first, 0.0, rect.x, rect.y, rect.x, rect.y};
    for (int y = rect.y; y < rect.y + rect.h; ++y)
    {
        for (int x = rect.x; x < rect.x + rect.w; ++x)
        {
            const float value = map.values[y * Width + x];
            if (!valid(value))
                return false;
            if (value < stats.min)
            {
                stats.min = value;
                stats.minX = x;
                stats.minY = y;
            }
            if (value > stats.max)
            {
                stats.max = value;
                stats.maxX = x;
                stats.maxY = y;
            }
            stats.mean += value;
        }
    }
    stats.mean /= rect.w * rect.h;
    out = stats;
    return true;
}
}
