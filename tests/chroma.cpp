// The Tina ARM fast path for 320x240 MJPEG used to report zero rows.
// Synthetic test images have red, green, blue and gray quadrants, in that order.
#include "videoCodec.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static void check(const char *name, int expectedFormat)
{
    std::atomic<bool> stop{false};
    VideoCodec codec(stop);
    const auto path = std::string(TEST_FIXTURES) + "/" + name;
    assert(codec.open(path.c_str()) && codec.readFrame());
    const auto first = codec.referenceFrame(true);
    assert(first.params && first.params->format == expectedFormat);
    assert(first.params->width == PreviewWidth && first.params->height == PreviewHeight);
    alignas(32) static uint8_t pixels[PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE];
    const int bgra[][4] = {{32,32,224,255}, {32,224,32,255}, {224,32,32,255}, {128,128,128,255}};
    // Exercise both the original path and the full filter chain with the
    // actual 4:2:0 and 4:2:2 media libraries, including native-size bypass.
    for (int iteration = 0; iteration < 6; ++iteration)
    {
        memset(pixels, 0xa5, sizeof(pixels));
        assert(!codec.convert(pixels, PreviewBytes - 1));
        const auto quality = iteration < 3 ? PreviewQuality{} : PreviewQuality{2,3,3,3,3,1};
        assert(codec.convert(pixels, PreviewBytes, quality.pack(), 1000 + iteration * 40));
        assert(codec.fusion() == (iteration < 3 ? PreviewFusion::Off : PreviewFusion::Skipped));
        for (int y = 0; y < PreviewHeight; ++y)
        {
            for (int x = 0; x < PreviewWidth; ++x)
            {
                const auto *p = pixels + (y * PreviewWidth + x) * 4;
                assert(p[3] == 255);
                // Ignore chroma interpolation and JPEG block edges.
                if (abs(x - 160) < 16 || abs(y - 120) < 16)
                    continue;
                const int id = (x >= 160) + 2 * (y >= 120);
                for (int c = 0; c < 3; ++c)
                    assert(abs(p[c] - bgra[id][c]) <= 10);
            }
        }
        for (size_t i = PreviewBytes; i < sizeof(pixels); ++i)
            assert(pixels[i] == 0xa5);
    }
    printf("PASS %s 320x240, neutral and enhanced BGRA with intact guard bytes\n", name);
}

int main()
{
    av_log_set_level(AV_LOG_ERROR);
    check("yuv420.jpg", AV_PIX_FMT_YUVJ420P);
    check("yuv422.jpg", AV_PIX_FMT_YUVJ422P);
}
