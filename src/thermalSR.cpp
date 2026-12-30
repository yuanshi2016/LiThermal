#include "thermalSR.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace thermal
{
namespace
{
constexpr int Count = Width * Height;
// Search one extra sample in every direction to detect a clipped estimate.
constexpr int Search = 5, Margin = Search + 3;
constexpr int Samples = (Width - 2 * Margin) * (Height - 2 * Margin) / 4;

inline float row(const float *p)
{
    return p[-2] + p[2] + 4 * (p[-1] + p[1]) + 6 * p[0];
}

// Binomial filtering is only for registration. Keep the native samples
// untouched for the finer grid. All readers leave a two-pixel filter border.
void lowPass(const Map &frame, float *plane)
{
    for (int y = 2; y < Height - 2; ++y)
        for (int x = 2; x < Width - 2; ++x)
        {
            const float *p = frame.values + y * Width + x;
            plane[y * Width + x] = (row(p - 2 * Width) + row(p + 2 * Width) +
                                    4 * (row(p - Width) + row(p + Width)) + 6 * row(p)) / 256;
        }
}

struct Offset
{
    int index;
    float fx, fy;
    Offset(float x, float y)
    {
        const int ix = int(std::floor(x)), iy = int(std::floor(y));
        index = iy * Width + ix;
        fx = x - ix;
        fy = y - iy;
    }

    // Intensity and derivatives of the same bilinear surface.
    float sample(const float *plane, float &gx, float &gy) const
    {
        const float *p = plane + index;
        const float a = p[1] - p[0], b = p[Width + 1] - p[Width];
        const float top = p[0] + fx * a;
        gx = a + fy * (b - a);
        gy = p[Width] + fx * b - top;
        return top + fy * gy;
    }
};

// Translation at integer resolution. A second minimum away from this
// neighborhood makes repeated traces and untextured scenes ambiguous.
SrStatus coarse(const float *ref, const float *src, float &dx, float &dy)
{
    constexpr int Side = 2 * Search + 1;
    float scores[Side][Side];
    float best = std::numeric_limits<float>::infinity();
    for (int v = -Search; v <= Search; ++v)
        for (int u = -Search; u <= Search; ++u)
        {
            float sse = 0;
            const int shift = v * Width + u;
            for (int y = Margin; y < Height - Margin; y += 2)
                for (int x = Margin; x < Width - Margin; x += 2)
                {
                    const int i = y * Width + x;
                    const float d = src[i] - ref[i + shift];
                    sse += d * d;
                }
            scores[v + Search][u + Search] = sse;
            if (sse < best)
            {
                dx = float(u);
                dy = float(v);
                best = sse;
            }
        }
    for (int v = -Search; v <= Search; ++v)
        for (int u = -Search; u <= Search; ++u)
            if ((std::abs(u - dx) > 1 || std::abs(v - dy) > 1) &&
                scores[v + Search][u + Search] <= 1.2f * best + Samples * 0.0001f)
                return SrStatus::LowDetail;
    return std::abs(dx) == Search || std::abs(dy) == Search ? SrStatus::Motion : SrStatus::Success;
}

// Symmetric Lucas-Kanade translation. Both samples move half the distance,
// avoiding a preference for an unfiltered integer reference over a smoother
// fractional second image. Center the fit to separate uniform thermal drift.
SrStatus align(const float *ref, const float *src, float &dx, float &dy, float &rms)
{
    const auto initial = coarse(ref, src, dx, dy);
    if (initial != SrStatus::Success)
        return initial;
    for (int step = 0; step < 6; ++step)
    {
        const Offset a(dx / 2, dy / 2), b(-dx / 2, -dy / 2);
        double sx = 0, sy = 0, sd = 0, xx = 0, yy = 0, xy = 0, xd = 0, yd = 0;
        for (int y = Margin; y < Height - Margin; y += 2)
            for (int x = Margin; x < Width - Margin; x += 2)
            {
                const int i = y * Width + x;
                float ax, ay, bx, by;
                const float d = b.sample(src + i, bx, by) - a.sample(ref + i, ax, ay);
                const float gx = (ax + bx) / 2, gy = (ay + by) / 2;
                sx += gx; sy += gy; sd += d;
                xx += gx * gx; yy += gy * gy; xy += gx * gy;
                xd += gx * d; yd += gy * d;
            }
        xx -= sx * sx / Samples;
        yy -= sy * sy / Samples;
        xy -= sx * sy / Samples;
        xd -= sx * sd / Samples;
        yd -= sy * sd / Samples;
        const double det = xx * yy - xy * xy, trace = xx + yy;
        // A single edge cannot constrain both axes. Also require a useful
        // absolute gradient in the weaker direction (units per RAW pixel).
        if (trace <= 0 || det <= trace * std::max(0.005 * trace, Samples * 0.025 * 0.025))
            return SrStatus::LowDetail;
        const float ux = float((yy * xd - xy * yd) / det);
        const float uy = float((xx * yd - xy * xd) / det);
        dx += ux;
        dy += uy;
        if (std::abs(dx) > 4 || std::abs(dy) > 4 || ux * ux + uy * uy > 1.0f)
            return SrStatus::Motion;
        if (ux * ux + uy * uy < 0.0001f)
            break;
        if (step == 5)
            return SrStatus::Motion;
    }

    // A small moving part or shutter correction can pass a whole-frame
    // similarity check. Reject local changes too, allowing for steeper edges.
    const Offset a(dx / 2, dy / 2), b(-dx / 2, -dy / 2);
    double sse = 0, gradient = 0, sum = 0;
    constexpr int Border = 5;
    constexpr int N = (Width - 2 * Border) * (Height - 2 * Border);
    for (int y = Border; y < Height - Border; ++y)
        for (int x = Border; x < Width - Border; ++x)
        {
            const int i = y * Width + x;
            float ax, ay, bx, by;
            const float d = b.sample(src + i, bx, by) - a.sample(ref + i, ax, ay);
            if (std::abs(d) > 0.25f + 0.125f * (std::abs(ax) + std::abs(ay) +
                                               std::abs(bx) + std::abs(by)))
                return SrStatus::Motion;
            gradient += ax * ax + ay * ay;
            sum += d;
            sse += d * d;
        }
    rms = float(std::sqrt(sse / N));
    if (std::abs(sum) > N * 0.12 || rms > 0.12f + 0.15f * std::sqrt(float(gradient / N)))
        return SrStatus::Motion;
    return SrStatus::Success;
}

float fractionalDistance(float x)
{
    return std::abs(x - std::round(x));
}

// Require distinct observations near all four half-pixel phases. Mere
// integer movement, duplicate reads and one-axis jitter do not suffice.
bool coverage(const SrReport &r, int (&source)[4])
{
    unsigned used = 0;
    for (int i = 0; i < 4; ++i)
    {
        const float x = fractionalDistance(r.dx[i]), y = fractionalDistance(r.dy[i]);
        if (std::abs(x - 0.25f) < 0.03f || std::abs(y - 0.25f) < 0.03f)
            return false;
        const int phase = int(x > 0.25f) + 2 * int(y > 0.25f);
        if (used & (1u << phase))
            return false;
        for (int j = 0; j < i; ++j)
        {
            const float u = fractionalDistance(r.dx[i] - r.dx[j]);
            const float v = fractionalDistance(r.dy[i] - r.dy[j]);
            if (u * u + v * v < 0.25f * 0.25f)
                return false;
        }
        source[phase] = i;
        used |= 1u << phase;
    }
    return true;
}

// Registration alone cannot see alternating-line noise: the binomial
// filter cancels it exactly. Compare the discarded detail in corresponding
// tiles before trusting native samples. Permit a factor of two for different
// sampling phases plus a 0.2-unit mean absolute noise allowance.
bool consistentDetail(const Map &ref, const Map &src, const float *a, const float *b,
                      float dx, float dy)
{
    constexpr int Tile = 8;
    static_assert((Width - 2 * Margin) % Tile == 0 && (Height - 2 * Margin) % Tile == 0,
                  "Detail guard requires whole tiles");
    const int shift = int(std::round(dy)) * Width + int(std::round(dx));
    for (int y = Margin; y < Height - Margin; y += Tile)
        for (int x = Margin; x < Width - Margin; x += Tile)
        {
            float u = 0, v = 0;
            for (int j = 0; j < Tile; ++j)
                for (int k = 0; k < Tile; ++k)
                {
                    const int i = (y + j) * Width + x + k;
                    u += std::abs(ref.values[i] - a[i]);
                    v += std::abs(src.values[i - shift] - b[i - shift]);
                }
            if (std::max(u, v) > 2 * std::min(u, v) + 0.2f * Tile * Tile)
                return false;
        }
    return true;
}

void merge(const Map (&frames)[4], const SrReport &r, const int (&source)[4], SrMap &out)
{
    // Invert each shift once per lattice phase. Fractional correction is a
    // convex interpolation, never a sharpening or extrapolation of heat.
    for (int phase = 0; phase < 4; ++phase)
    {
        const int px = phase % 2, py = phase / 2;
        const int index = source[phase];
        const Offset shift(0.5f * px - r.dx[index], 0.5f * py - r.dy[index]);
        for (int y = 0; y < Height; ++y)
            for (int x = 0; x < Width; ++x)
            {
                const int i = y * Width + x;
                float value = frames[0].values[i];
                if (phase != 0)
                {
                    // Outside the validated overlap, fall back to a clamped
                    // interpolation of frame 0, including the last row/column.
                    if (x < Margin || x >= Width - Margin || y < Margin || y >= Height - Margin)
                    {
                        const int u = x + px < Width ? px : 0;
                        const int v = y + py < Height ? py * Width : 0;
                        const float *p = frames[0].values + i;
                        value = (p[0] + p[u] + p[v] + p[u + v]) / 4;
                    }
                    else
                    {
                        float gx, gy;
                        value = shift.sample(frames[index].values + i, gx, gy);
                    }
                }
                out.values[(2 * y + py) * SrWidth + 2 * x + px] = value;
            }
    }
}

SrStatus estimate(const Map (&frames)[4], SrReport &r, SrMap &out)
{
    // The four smoothed planes fit exactly in the result. No heap, shared
    // state or large stack allocations in the capture worker.
    static_assert(SrWidth * SrHeight == 4 * Count, "Invalid burst workspace");
    for (int i = 0; i < 4; ++i)
    {
        Stats s;
        if (!measure(frames[i], {0, 0, Width, Height}, s))
            return SrStatus::Invalid;
        lowPass(frames[i], out.values + i * Count);
    }
    for (int i = 1; i < 4; ++i)
    {
        auto status = align(out.values, out.values + i * Count, r.dx[i], r.dy[i], r.rms[i]);
        if (status != SrStatus::Success)
            return status;
    }
    int source[4];
    if (!coverage(r, source))
        return SrStatus::NoShift;
    for (int i = 1; i < 4; ++i)
        if (!consistentDetail(frames[0], frames[i], out.values, out.values + i * Count,
                              r.dx[i], r.dy[i]))
            return SrStatus::Motion;
    merge(frames, r, source, out);
    return SrStatus::Success;
}
}

SrStatus reconstruct(const Map (&frames)[4], SrMap &out, SrReport *report)
{
    SrReport r;
    const auto status = estimate(frames, r, out);
    if (status != SrStatus::Success)
        std::fill_n(out.values, SrWidth * SrHeight, std::numeric_limits<float>::quiet_NaN());
    if (report)
        *report = r;
    return status;
}
}
