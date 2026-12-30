#include "previewQuality.h"
#include "videoCodec.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <new>

#if defined(__arm__) && defined(__linux__) && defined(__ARM_FP) && defined(__GNUC__) && !defined(__clang__)
#include <arm_neon.h>
#include <asm/hwcap.h>
#include <sys/auxv.h>
#define PREVIEW_NEON 1
#endif

unsigned PreviewQuality::pack() const
{
    if (scale > 2 || spatial > 3 || temporal > 3 || sharpness > 3 || localContrast > 3 ||
        superResolution > 1)
        return 0;
    return scale | (spatial << 2) | (temporal << 4) | (sharpness << 6) |
           (localContrast << 8) | (superResolution << 10);
}

PreviewQuality PreviewQuality::unpack(unsigned code)
{
    return {code & 3, (code >> 2) & 3, (code >> 4) & 3, (code >> 6) & 3,
            (code >> 8) & 3, (code >> 10) & 1};
}

namespace
{
using Byte = uint8_t;
using Buffer = std::unique_ptr<Byte[]>;
constexpr int Stride = PreviewWidth * 4;

bool reserve(Buffer &ptr, int bytes)
{
    if (!ptr)
        ptr.reset(new (std::nothrow) Byte[bytes + AV_INPUT_BUFFER_PADDING_SIZE]);
    return bool(ptr);
}

bool convertBGRA(SwsContext *&ctx, const AVFrame &src, Byte *pixels,
                 int width, int height, int pitch, int flags)
{
    // The Tina ARM FFmpeg 4.4 fast path can return 0 rows for a complete
    // same-size YUV420/422 conversion. Keep accurate rounding on both paths.
    ctx = sws_getCachedContext(ctx, src.width, src.height, AVPixelFormat(src.format),
                               width, height, AV_PIX_FMT_BGRA, flags | SWS_ACCURATE_RND,
                               nullptr, nullptr, nullptr);
    if (!ctx)
        return false;
    Byte *dst[4] = {pixels};
    int stride[4] = {pitch};
    return sws_scale(ctx, src.data, src.linesize, 0, src.height, dst, stride) == height;
}

inline int distance(const Byte *a, const Byte *b)
{
    return std::max(std::abs(a[0] - b[0]), std::max(std::abs(a[1] - b[1]), std::abs(a[2] - b[2])));
}

inline int luma(const Byte *p) { return (p[0] + 2 * p[1] + p[2] + 2) >> 2; }
inline Byte clip(int value) { return Byte(std::min(std::max(value, 0), 255)); }

#ifdef PREVIEW_NEON
// The stock ARM compiler defaults to VFP. Keep NEON local to this function
// and retain a runtime scalar fallback for ARM targets without NEON.
__attribute__((target("fpu=neon")))
void temporalNeon(Byte *pixels, const Byte *previous, unsigned level, int limit)
{
    static_assert(PreviewBytes % 64 == 0, "NEON kernel covers whole rows");
    for (int i = 0; i < PreviewBytes; i += 64)
    {
        auto a = vld4q_u8(pixels + i);
        const auto b = vld4q_u8(previous + i);
        auto diff = vabdq_u8(a.val[0], b.val[0]);
        for (int c = 1; c < 3; ++c)
            diff = vmaxq_u8(diff, vabdq_u8(a.val[c], b.val[c]));
        const auto still = vcleq_u8(diff, vdupq_n_u8(limit));
        for (int c = 0; c < 3; ++c)
        {
            const auto x = a.val[c], y = b.val[c];
            const auto mixed = level == 2 ? vrhaddq_u8(x, y) :
                vrhaddq_u8(level == 1 ? x : y, vhaddq_u8(x, y));
            a.val[c] = vbslq_u8(still, mixed, x);
        }
        vst4q_u8(pixels + i, a);
    }
}
#endif

void temporal(Byte *pixels, const Byte *previous, unsigned level)
{
    const int limit = int(5 * level);
#ifdef PREVIEW_NEON
    if (getauxval(AT_HWCAP) & HWCAP_NEON)
    {
        temporalNeon(pixels, previous, level, limit);
        return;
    }
#endif
    // Any moving channel vetoes the entire pixel, including equal-luma
    // movement on false-color palettes. Never blend the alpha channel.
    for (int i = 0; i < PreviewBytes; i += 4)
    {
        if (distance(pixels + i, previous + i) <= limit)
            for (int c = 0; c < 3; ++c)
                pixels[i+c] = ((4 - level) * pixels[i+c] + level * previous[i+c] + 2) / 4;
    }
}

void enhance(Byte *pixels, Byte *scratch, const PreviewQuality &q)
{
    std::memcpy(scratch, pixels, PreviewBytes);
    const int range = 5 + 5 * int(q.spatial);
    const int sharpness = int(q.sharpness), local = int(q.localContrast);
    for (int y = 1; y < PreviewHeight - 1; ++y)
        for (int x = 1; x < PreviewWidth - 1; ++x)
        {
            const int i = y * Stride + x * 4;
            const auto *p = scratch + i;
            const bool smooth = q.spatial && distance(p, p-4) <= range && distance(p, p+4) <= range &&
                                distance(p, p-Stride) <= range && distance(p, p+Stride) <= range;
            // Direction-neutral luma masks at two radii. Bound the gain to
            // avoid false color fringes and strong ringing at hard edges.
            const int center = luma(p);
            int gain = 0;
            if (sharpness)
            {
                const int nearMean = (luma(p-4) + luma(p+4) + luma(p-Stride) + luma(p+Stride) + 2) / 4;
                const int detail = center - nearMean;
                if (std::abs(detail) > 2 && !smooth)
                    gain = std::max(-12, std::min(12, detail * sharpness / 4));
            }
            if (local && x >= 4 && x < PreviewWidth - 4 && y >= 4 && y < PreviewHeight - 4)
            {
                const int wideMean = (luma(p-16) + luma(p+16) + luma(p-4*Stride) + luma(p+4*Stride) + 2) / 4;
                gain += std::max(-9, std::min(9, (center - wideMean) * local / 8));
            }
            for (int c = 0; c < 3; ++c)
            {
                int value = p[c];
                if (smooth)
                {
                    const int sum = p[c-4] + p[c+4] + p[c-Stride] + p[c+Stride];
                    value += ((sum - 4 * value) * int(q.spatial)) / 16;
                }
                pixels[i+c] = clip(value + gain);
            }
        }
}

// Map pixel centers, clamping at the boundary instead of reading outside
// the decoded image. Offsets are byte positions along the relevant axis.
struct Axis
{
    int lo, hi, fraction;
};
void mapAxis(Axis *axis, int source, int out, int stride)
{
    for (int i = 0; i < out; ++i)
    {
        const int p = std::max(0, std::min((source-1)*256, ((2*i+1)*source*128 + out/2)/out - 128));
        const int lo = p >> 8;
        axis[i] = {lo * stride, std::min(lo+1, source-1)*stride, p & 255};
    }
}

void edgeScale(const Byte *src, Byte *out, const Axis *cols, const Axis *rows)
{
    for (int y = 0; y < PreviewHeight; ++y)
        for (int x = 0; x < PreviewWidth; ++x, out += 4)
        {
            const auto &a = cols[x], &b = rows[y];
            const Byte *p[] = {src + a.lo + b.lo, src + a.hi + b.lo,
                               src + a.lo + b.hi, src + a.hi + b.hi};
            const Byte *near = p[(a.fraction >= 128) + 2 * (b.fraction >= 128)];
            const int u = a.fraction, v = b.fraction;
            int weight[] = {(256-u)*(256-v), u*(256-v), (256-u)*v, u*v};
            // Truncate bilinear support at a palette edge. All channels
            // share the weights, and the nearest tap always contributes.
            int total = 0;
            for (int k = 0; k < 4; ++k)
            {
                if (distance(near, p[k]) > 32)
                    weight[k] = 0;
                total += weight[k];
            }
            for (int c = 0; c < 3; ++c)
            {
                const int sum = weight[0]*p[0][c] + weight[1]*p[1][c] + weight[2]*p[2][c] +
                                weight[3]*p[3][c] + total/2;
                out[c] = total == 65536 ? sum >> 16 : sum / total;
            }
            out[3] = near[3];
        }
}

// Test translations of -1, -1/2, 0, 1/2, 1 native pixel along each axis.
// Whole-pixel winners and near ties indicate no reliable extra phase.
struct Shift { int x, y; };
bool registerPair(const Byte *src, const Byte *previous, int pitch, int width, int height, Shift &shift)
{
    int error[25]{};
    int textured = 0, samples = 0;
    for (int y = 1; y < height-1; y += 4)
        for (int x = 1 + (y/4)%3; x < width-1; x += 4)
        {
            const int i = y*pitch + x*4;
            const Byte *p = src + i;
            const int ref = luma(previous + i);
            int grid[5][5];
            for (int k = 0; k <= 4; k += 2)
            {
                const auto *line = p + (k/2 - 1)*pitch;
                for (int j = 0; j <= 4; j += 2)
                    grid[k][j] = luma(line + (j/2-1)*4);
                grid[k][1] = (grid[k][0] + grid[k][2] + 1) / 2;
                grid[k][3] = (grid[k][2] + grid[k][4] + 1) / 2;
            }
            ++samples;
            if (std::abs(grid[2][0] - grid[2][4]) + std::abs(grid[0][2] - grid[4][2]) >= 12)
                ++textured;
            for (int j = 0; j <= 4; ++j)
            {
                grid[1][j] = (grid[0][j] + grid[2][j] + 1) / 2;
                grid[3][j] = (grid[2][j] + grid[4][j] + 1) / 2;
                for (int k = 0; k <= 4; ++k)
                    error[k*5+j] += std::abs(ref - grid[k][j]);
            }
        }
    if (textured < 12 || textured * 24 < samples)
        return false;

    const int best = int(std::min_element(error, error + 25) - error);
    shift = {best%5-2, best/5-2};
    if (best == 12 || std::abs(shift.x) == 2 || std::abs(shift.y) == 2)
        return false;
    // Require a meaningful reduction over zero shift, low absolute error,
    // and sufficient separation from the runner up.
    const int score = error[best];
    if (score > samples*6 || (error[12] - score)*2 < textured || score*4 > error[12]*3)
        return false;
    for (int k = 0; k < 25; ++k)
        if (k != best && (error[k]-score)*8 <= score + textured)
            return false;
    return true;
}

// Catmull-Rom at the half sample, with 4 extra precision bits. A cubic
// display has already restored some curvature: applying a bilinear residual
// on top would sharpen even a perfectly smooth signal twice.
inline int cubic16(const Byte *p, int step)
{
    return 9*(p[0] + p[step]) - p[-step] - p[2*step];
}

int prediction(const Byte *p, int pitch, Shift s, bool cubic)
{
    if (cubic)
    {
        if (s.x && s.y)
        {
            const int sum = 9*(cubic16(p, 4) + cubic16(p+pitch, 4)) -
                            cubic16(p-pitch, 4) - cubic16(p+2*pitch, 4);
            return clip((sum + 128)/256);
        }
        return clip((cubic16(p, s.x ? 4 : pitch) + 8)/16);
    }
    if (s.x && s.y)
        return (p[0] + p[4] + p[pitch] + p[pitch+4] + 2)/4;
    return (p[0] + p[s.x ? 4 : pitch] + 1)/2;
}

// Reuse the outgoing history buffer for signed residuals biased by 128.
// Measurements on a negative half-step are one sample ahead of the write,
// so advancing in raster order cannot clobber an unread measurement.
void residuals(const Byte *src, Byte *previous, int pitch, int width, int height, Shift s, bool cubic)
{
    const int shift = (s.x < 0 ? 4 : 0) + (s.y < 0 ? pitch : 0);
    for (int y = 0; y < height - bool(s.y); ++y)
        for (int x = 0; x < width - bool(s.x); ++x)
        {
            const int i = y*pitch + x*4;
            auto *out = previous + i;
            out[3] = 0;
            if (cubic && ((s.x && (x == 0 || x+2 >= width)) ||
                          (s.y && (y == 0 || y+2 >= height))))
                continue;
            bool valid = true;
            for (int c = 0; c < 3; ++c)
            {
                const int d = out[shift+c] - prediction(src+i+c, pitch, s, cubic);
                if (std::abs(d) > 24)
                {
                    valid = false; // motion or incompatible palette
                    break;
                }
                out[c] = Byte(128 + ((cubic && std::abs(d) <= 1) ? 0 : d));
            }
            out[3] = valid;
        }
}

// Distribute each measured residual to display points with a tent whose
// support ends at the current samples. Invalid taps veto the whole pixel.
bool merge(const Byte *residuals, Byte *out, const Axis *cols, const Axis *rows, Shift s)
{
    unsigned count = 0;
    for (int y = 0; y < PreviewHeight; ++y)
        for (int x = 0; x < PreviewWidth; ++x, out += 4)
        {
            const auto &a = cols[x], &b = rows[y];
            const int u = a.fraction, v = b.fraction;
            const int wx = s.x ? 2 * std::min(u, 256-u) : 256;
            const int wy = s.y ? 2 * std::min(v, 256-v) : 256;
            if (!wx || !wy)
                continue;
            const Byte *lo = residuals + a.lo + b.lo;
            const Byte *hi = residuals + (s.x ? a.lo : a.hi) + (s.y ? b.lo : b.hi);
            const int t = s.x ? v : u;
            if (!lo[3] || (t && !hi[3]))
                continue;
            for (int c = 0; c < 3; ++c)
            {
                int d = (lo[c]-128)*256;
                if (t)
                    d += t*(int(hi[c])-lo[c]);
                // Absolute d is bounded by 24 * 256. Even the maximum
                // Q16 tent gain and rounding bias fit in a signed int.
                const int v24 = d * wx * wy;
                const int correction = (v24 + (v24 < 0 ? -8388608 : 8388608)) / 16777216;
                const Byte value = clip(out[c] + correction);
                count += value != out[c];
                out[c] = value;
            }
        }
    return count > 0;
}
}

struct PreviewFilter::Work
{
    SwsContext *native = nullptr;
    int width, height, pitch, format;
    unsigned code = 0, epoch = 0;
    uint64_t received = 0;
    bool havePrior = false, haveTemporal = false;
    Buffer current, prior, history, scratch;
    Axis cols[PreviewWidth], rows[PreviewHeight];

    explicit Work(const AVFrame &f) : width(f.width), height(f.height),
        pitch((width*4+31) & ~31), format(f.format)
    {
        if (width <= PreviewWidth && height <= PreviewHeight)
        {
            mapAxis(cols, width, PreviewWidth, 4);
            mapAxis(rows, height, PreviewHeight, pitch);
        }
    }
    ~Work() { sws_freeContext(native); }
};

PreviewFilter::PreviewFilter() = default;
PreviewFilter::~PreviewFilter() { reset(); }

void PreviewFilter::reset()
{
    work.reset();
    sws_freeContext(scale);
    scale = nullptr;
    result = PreviewFusion::Off;
}

bool PreviewFilter::convert(const AVFrame &f, Byte *pixels, std::size_t capacity,
                            unsigned code, uint64_t frameMs, unsigned epoch, bool allowFusion)
{
    result = PreviewFusion::Off;
    if (!pixels || capacity < PreviewBytes || !f.data[0] ||
        f.width < 1 || f.height < 1 || f.width > 1920*1080/f.height ||
        f.format < 0 || f.format >= AV_PIX_FMT_NB)
        return false;

    const PreviewQuality q = PreviewQuality::unpack(code);
    const bool scaled = f.width != PreviewWidth || f.height != PreviewHeight;
    const bool smaller = scaled && f.width <= PreviewWidth && f.height <= PreviewHeight;
    const bool edge = smaller && q.scale == 2;
    const bool sr = q.superResolution && allowFusion && f.width < PreviewWidth &&
                    f.height < PreviewHeight && f.width >= 16 && f.height >= 16;
    if (q.superResolution)
        result = PreviewFusion::Skipped;
    const bool spatial = q.spatial || q.sharpness || q.localContrast;
    const bool needWork = spatial || q.temporal || edge || sr;
    if (work && (!code || work->width != f.width || work->height != f.height || work->format != f.format))
        work.reset();
    if (needWork && !work)
        work.reset(new (std::nothrow) Work(f));
    Work *w = work.get();
    if (w)
    {
        if (w->epoch != epoch || w->code != code || frameMs <= w->received || frameMs - w->received > 120)
            w->havePrior = w->haveTemporal = false;
        w->received = frameMs;
        w->epoch = epoch;
        w->code = code;
    }
    const bool native = w && (edge || sr) && reserve(w->current, w->pitch * f.height) &&
                        convertBGRA(w->native, f, w->current.get(), f.width, f.height, w->pitch, SWS_POINT);
    if (edge && native)
        edgeScale(w->current.get(), pixels, w->cols, w->rows);
    else
    {
        const bool cubic = scaled && (q.scale == 1 || (q.scale == 2 && !smaller));
        // Failure of an optional scaler must not tear down a working input.
        if (!(cubic && convertBGRA(scale, f, pixels, PreviewWidth, PreviewHeight, Stride, SWS_BICUBIC)) &&
            !convertBGRA(scale, f, pixels, PreviewWidth, PreviewHeight, Stride, SWS_POINT))
        {
            work.reset();
            return false;
        }
    }
    if (!w)
        return true;
    if (sr && native && reserve(w->prior, w->pitch * f.height))
    {
        result = PreviewFusion::Rejected;
        Shift shift{};
        if (w->havePrior && registerPair(w->current.get(), w->prior.get(), w->pitch, f.width, f.height, shift))
        {
            residuals(w->current.get(), w->prior.get(), w->pitch, f.width, f.height, shift, q.scale == 1);
            if (merge(w->prior.get(), pixels, w->cols, w->rows, shift))
                result = PreviewFusion::Merged;
        }
        w->current.swap(w->prior);
        w->havePrior = true;
    }
    else
        w->havePrior = false;
    if (q.temporal && result != PreviewFusion::Merged && reserve(w->history, PreviewBytes))
    {
        if (w->haveTemporal)
            temporal(pixels, w->history.get(), q.temporal);
        std::memcpy(w->history.get(), pixels, PreviewBytes);
        w->haveTemporal = true;
    }
    else
        w->haveTemporal = false;
    if (spatial && reserve(w->scratch, PreviewBytes))
        enhance(pixels, w->scratch.get(), q);
    return true;
}
