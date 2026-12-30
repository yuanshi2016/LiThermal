#include "videoCodec.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <climits>
#include <cstdio>
#include <cstring>
#include <vector>
#ifdef __arm__
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

using Byte = uint8_t;
using Pixels = std::vector<Byte>;

namespace
{
struct Frame
{
    AVFrame frame{};
    Pixels data;
    explicit Frame(int w = PreviewWidth, int h = PreviewHeight)
    {
        frame.format = AV_PIX_FMT_BGRA;
        frame.width = w;
        frame.height = h;
        frame.linesize[0] = (w*4 + 63) & ~31;
        data.resize(frame.linesize[0] * h + AV_INPUT_BUFFER_PADDING_SIZE, 0xc9);
        frame.data[0] = data.data();
    }
    Byte *at(int x, int y)
    {
        return frame.data[0] + y * frame.linesize[0] + 4*x;
    }
    void fill(Byte value)
    {
        for (int y = 0; y < frame.height; ++y)
            for (int x = 0; x < frame.width; ++x)
            {
                auto *p = at(x,y);
                p[0] = p[1] = p[2] = value;
                p[3] = 255;
            }
    }
};

Pixels run(PreviewFilter &filter, const Frame &source, PreviewQuality q = {},
           uint64_t ms = 1000, unsigned epoch = 0, bool allow = true)
{
    Pixels out(PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE, 0x6d);
    const Pixels before = source.data;
    assert(filter.convert(source.frame, out.data(), PreviewBytes, q.pack(), ms, epoch, allow));
    assert(before == source.data);
    for (size_t i = PreviewBytes; i < out.size(); ++i)
        assert(out[i] == 0x6d);
    out.resize(PreviewBytes);
    return out;
}

Pixels reference(const AVFrame &f, int mode)
{
    auto *ctx = sws_getContext(f.width, f.height, AVPixelFormat(f.format), PreviewWidth, PreviewHeight,
                               AV_PIX_FMT_BGRA, mode | SWS_ACCURATE_RND, nullptr, nullptr, nullptr);
    assert(ctx);
    Pixels pixels(PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE);
    Byte *dst[4] = {pixels.data()};
    int pitch[4] = {PreviewWidth * 4};
    assert(sws_scale(ctx, f.data, f.linesize, 0, f.height, dst, pitch) == PreviewHeight);
    sws_freeContext(ctx);
    pixels.resize(PreviewBytes);
    return pixels;
}

void validate()
{
    PreviewQuality q;
    assert(q.pack() == 0);
    for (unsigned bits = 0; bits < 2048; ++bits)
    {
        q = PreviewQuality::unpack(bits);
        assert(q.pack() == ((bits & 3) == 3 ? 0 : bits));
    }
    q = {};
    q.superResolution = UINT_MAX;
    assert(q.pack() == 0);
    PreviewFilter filter;
    Frame input;
    Pixels pixels(PreviewBytes);
    assert(!filter.convert(input.frame, nullptr, PreviewBytes, 0, 0, 0, false));
    assert(!filter.convert(input.frame, pixels.data(), PreviewBytes - 1, 0, 0, 0, false));
    input.frame.height = 0;
    assert(!filter.convert(input.frame, pixels.data(), PreviewBytes, 0, 0, 0, false));
    input.frame.height = INT_MAX;
    assert(!filter.convert(input.frame, pixels.data(), PreviewBytes, 0, 0, 0, false));
    input.frame.height = PreviewHeight;
    input.frame.format = AV_PIX_FMT_NB;
    assert(!filter.convert(input.frame, pixels.data(), PreviewBytes, 0, 0, 0, false));
    puts("PASS settings snapshot, undersized buffers and invalid dimensions");
}

void scaling()
{
    PreviewFilter filter;
    for (const int width : {160, 155, 320, 640})
    {
        Frame source(width, width * 3/4);
        for (int y = 0; y < source.frame.height; ++y)
            for (int x = 0; x < width; ++x)
            {
                auto *p = source.at(x,y);
                p[0] = x < width/2 ? 32 : 224;
                p[1] = y % 32 * 6;
                p[2] = 255 - p[0];
                p[3] = 255;
            }
        const auto original = run(filter, source);
        assert(original == reference(source.frame, SWS_POINT));
        const auto cubic = run(filter, source, {1});
        assert(cubic == (width == PreviewWidth ? original : reference(source.frame, SWS_BICUBIC)));
        const auto edge = run(filter, source, {2});
        if (width < PreviewWidth)
        {
            assert(edge != original && edge != cubic);
            for (int i = 0; i < PreviewBytes; i += 4)
            {
                assert(edge[i] == 32 || edge[i] == 224);
                assert(edge[i+2] == 255 - edge[i] && edge[i+3] == 255);
            }
        }
        else
        {
            assert(edge == cubic);
            assert(run(filter, source, {0,0,0,0,0,1}) == original);
            assert(filter.fusion() == PreviewFusion::Skipped);
        }
    }
    puts("PASS point bypass, bicubic and edge-aware scaling, odd strides and full-size SR skip");
}

void spatial()
{
    PreviewFilter filter;
    Frame source;
    source.fill(110);
    assert(run(filter, source) == run(filter, source, {2,3,3,3,3,1}));
    for (int y = 0; y < PreviewHeight; ++y)
        for (int x = 0; x < PreviewWidth; ++x)
        {
            auto *p = source.at(x,y);
            p[0] = p[1] = p[2] = 100 + 4*((x+y)%2) + (x >= 160 ? 90 : 0);
            p[3] = (x + 3*y) & 255;
        }
    const auto raw = run(filter, source);
    const auto smooth = run(filter, source, {0,2});
    const auto sharp = run(filter, source, {0,0,0,2});
    const auto local = run(filter, source, {0,0,0,0,3});
    const int i = (120*PreviewWidth + 100)*4;
    const int edge = (120*PreviewWidth + 159)*4;
    assert(smooth[i] == 102 && smooth[i+4] == 102);
    assert(smooth[edge] == raw[edge] && smooth[edge+4] == raw[edge+4]);
    assert(sharp[edge] < raw[edge] && sharp[edge+4] > raw[edge+4]);
    assert(local[edge-8] < raw[edge-8] && local[edge+12] > raw[edge+12]);
    for (int k = 0; k < PreviewBytes; ++k)
    {
        assert(std::abs(local[k] - raw[k]) <= 9 && std::abs(sharp[k] - raw[k]) <= 12);
        if (k%4 == 3)
            assert(smooth[k] == raw[k] && local[k] == raw[k] && sharp[k] == raw[k]);
    }
    assert(run(filter, source) == raw);
    puts("PASS flat fields, preserved edges and alpha, noise smoothing and bounded detail changes");
}

void temporal()
{
    Frame a, b;
    for (int y = 0; y < PreviewHeight; ++y)
        for (int x = 0; x < PreviewWidth; ++x)
            for (int c = 0; c < 4; ++c)
            {
                const int v = (x + 17*y + 23*c) & 255;
                a.at(x,y)[c] = v;
                b.at(x,y)[c] = (v + ((x + 3*y + c)%37) - 18) & 255;
            }
    const auto prior = reference(a.frame, SWS_POINT);
    const auto current = reference(b.frame, SWS_POINT);
    PreviewFilter filter;
    for (unsigned level = 1; level <= 3; ++level)
    {
        PreviewQuality quality{0,0,level};
        assert(run(filter, a, quality) == prior);
        auto expected = current;
        for (int i = 0; i < PreviewBytes; i += 4)
        {
            bool still = true;
            for (int c = 0; c < 3; ++c)
                if (std::abs(current[i+c] - prior[i+c]) > 5*int(level))
                    still = false;
            if (still)
                for (int c = 0; c < 3; ++c)
                    expected[i+c] = ((4-level)*current[i+c] + level*prior[i+c] + 2)/4;
        }
        assert(expected != current && run(filter, b, quality, 1040) == expected);
        assert(run(filter, a, quality, 1080, 2) == prior);
        assert(run(filter, b, quality, 1400, 2) == current);
        filter.reset();
        assert(run(filter, a, quality, 1440, 2) == prior);
    }
#ifdef __arm__
    printf("ARM NEON available: %s\n", getauxval(AT_HWCAP) & HWCAP_NEON ? "yes" : "no");
#endif
    puts("PASS all temporal strengths against scalar reference, motion veto, epoch, stall and reconnect");
}

// Analytic scene with two-dimensional texture and a narrow thermal feature.
// Frames are independently sampled at the indicated subpixel offsets.
double scene(double x, double y)
{
    const double gx = x - 80.5, gy = y - 60.0;
    return 110 + 39*std::sin(.47*x) + 33*std::cos(.6*y) + 19*std::sin(.89*x+.26*y) +
           10*std::cos(.37*x-.71*y) + 32*std::exp(-(gx*gx+gy*gy)*1.2);
}

void sample(Frame &f, double dx, double dy)
{
    for (int y = 0; y < f.frame.height; ++y)
        for (int x = 0; x < f.frame.width; ++x)
        {
            auto *p = f.at(x,y);
            const int s = int(scene(x + dx, y + dy) + 0.5);
            assert(s >= 0 && s <= 255);
            p[0] = p[1] = p[2] = s;
            p[3] = 255;
        }
}

double mse(const Pixels &data)
{
    double sum = 0;
    for (int y = 2; y < PreviewHeight-2; ++y)
        for (int x = 2; x < PreviewWidth-2; ++x)
        {
            const double error = scene((x-0.5)/2, (y-0.5)/2) - data[(y*PreviewWidth+x)*4];
            sum += error*error;
        }
    return sum / ((PreviewHeight-4)*(PreviewWidth-4));
}

void smallYuv()
{
    PreviewFilter filter;
    for (auto format : {AV_PIX_FMT_YUVJ420P, AV_PIX_FMT_YUVJ422P})
    {
        Frame source(160,120);
        // Reuse the oversized RGB allocation for three padded YUV planes.
        auto &f = source.frame;
        f.format = format;
        f.linesize[0] = 192;
        f.linesize[1] = f.linesize[2] = 96;
        f.data[1] = f.data[0] + 192*f.height;
        f.data[2] = f.data[1] + 96*f.height;
        std::fill(source.data.begin(), source.data.end(), 128);
        const auto fillLuma = [&](double dx) {
            for (int y = 0; y < f.height; ++y)
                for (int x = 0; x < f.width; ++x)
                    f.data[0][y*f.linesize[0]+x] = Byte(scene(x + dx, y) + .5);
        };
        fillLuma(0);
        const auto raw = run(filter, source);
        assert(raw == reference(f, SWS_POINT));
        const auto base = run(filter, source, {2});
        const PreviewQuality q{2,0,0,0,0,1};
        fillLuma(.5);
        run(filter, source, q);
        fillLuma(0);
        const auto merged = run(filter, source, q, 1040);
        assert(filter.fusion() == PreviewFusion::Merged && merged != base);
        assert(mse(merged) < mse(base));
        assert(run(filter, source) == raw);
    }
    puts("PASS 160x120 YUV420 and YUV422 phase reconstruction and exact original bypass");
}

void fusion()
{
    PreviewFilter filter;
    Frame a(160,120), b(160,120);
    sample(b, 0, 0);
    const PreviewQuality q{2,0,0,0,0,1};
    const auto plain = run(filter, b, {2});
    const double singleError = mse(plain);
    // Test the non-edge scalers too. A bicubic predictor must not boost
    // smooth curvature a second time when estimating the phase residual.
    for (unsigned mode : {0u, 1u})
    {
        const PreviewQuality autoQuality{mode,0,0,0,0,1};
        sample(a, .5, 0);
        const auto single = run(filter, b, {mode});
        run(filter, a, autoQuality, 1020);
        const auto fused = run(filter, b, autoQuality, 1060);
        assert(filter.fusion() == PreviewFusion::Merged);
        assert(mse(fused) <= mse(single) + .01);
    }
    for (int dy : {-1,0,1})
        for (int dx : {-1,0,1})
        {
            if (!dx && !dy)
                continue;
            sample(a, dx*0.5, dy*0.5);
            filter.reset();
            run(filter, a, q);
            assert(filter.fusion() == PreviewFusion::Rejected);
            const auto merged = run(filter, b, q, 1040);
            assert(merged != plain && filter.fusion() == PreviewFusion::Merged);
            const auto error = mse(merged);
            printf("Half-step (%d, %d), analytic MSE %.3f -> %.3f\n", dx, dy, singleError, error);
            assert(error < singleError);
            for (int i = 0; i < PreviewBytes; i += 4)
            {
                assert(std::abs(merged[i] - plain[i]) <= 12);
                assert(merged[i+3] == 255);
            }
            // Repeating the latest observation contributes no new samples.
            assert(run(filter, b, q, 1080) == plain && filter.fusion() == PreviewFusion::Rejected);
        }

    sample(a, 1, 0);
    run(filter, a, q);
    assert(run(filter, b, q, 1040) == plain && filter.fusion() == PreviewFusion::Rejected);
    a.fill(213);
    run(filter, a, q);
    assert(run(filter, b, q, 1040) == plain && filter.fusion() == PreviewFusion::Rejected);
    sample(a, .5, 0);
    run(filter, a, q);
    assert(run(filter, b, q, 1040, 2) == plain && filter.fusion() == PreviewFusion::Rejected);
    run(filter, a, q);
    assert(run(filter, b, q, 1200) == plain && filter.fusion() == PreviewFusion::Rejected);

    // Disagreement in a small part of an otherwise usable frame must veto
    // that area locally. The unmodified background still receives samples.
    for (int y = 49; y < 55; ++y)
        for (int x = 50; x < 56; ++x)
            a.at(x,y)[1] = 255;
    run(filter, a, q);
    const auto masked = run(filter, b, q, 1040);
    assert(filter.fusion() == PreviewFusion::Merged && masked != plain);
    for (int y = 101; y < 108; ++y)
        for (int x = 102; x < 109; ++x)
        {
            const int i = (y * PreviewWidth + x) * 4;
            assert(!std::memcmp(&plain[i], &masked[i], 4));
        }

    Frame odd(155,113);
    sample(odd, 0, 0);
    run(filter, odd, q, 1080);
    assert(filter.fusion() == PreviewFusion::Rejected);
    sample(odd, -.5, .5);
    run(filter, odd, q, 1120);
    assert(filter.fusion() == PreviewFusion::Merged);
    sample(odd, 0, 0);
    run(filter, odd, {1,0,0,0,0,1}, 1160);
    assert(filter.fusion() == PreviewFusion::Rejected);
    sample(odd, .5, -.5);
    run(filter, odd, {1,0,0,0,0,1}, 1200);
    assert(filter.fusion() == PreviewFusion::Merged);
    puts("PASS complementary half phases, motion/duplicate rejection, local veto and dimension change");

    PreviewBudget budget;
    assert(budget.allow(1000, 0));
    budget.account(1000, 19999, PreviewFusion::Merged);
    assert(budget.allow(1040, 0));
    budget.account(1040, 20000, PreviewFusion::Merged);
    assert(!budget.allow(1080, 0));
    sample(a, .5, 0);
    run(filter, a, q, 1040);
    assert(run(filter, b, q, 1080, 0, budget.allow(1080, 0)) == plain);
    assert(filter.fusion() == PreviewFusion::Skipped);
    assert(run(filter, a, q, 1120, 0, false) != plain);
    assert(run(filter, b, q, 1160) == plain && filter.fusion() == PreviewFusion::Rejected);
    assert(!budget.allow(2539, 0) && budget.allow(2540, 0));
    budget.account(2540, 26000, PreviewFusion::Rejected);
    assert(!budget.allow(2600, 0) && budget.allow(2600, 2));
    puts("PASS conversion budget, cooling, history reset and early retry after a view change");
}
}

int main()
{
    av_log_set_level(AV_LOG_ERROR);
    validate();
    scaling();
    spatial();
    temporal();
    smallYuv();
    fusion();
}
