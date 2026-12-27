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
    for (int iteration = 0; iteration < 3; ++iteration)
    {
        memset(pixels, 0xa5, sizeof(pixels));
        assert(!codec.convert(pixels, PreviewBytes - 1));
        assert(codec.convert(pixels, PreviewBytes));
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
    printf("PASS %s 320x240, correct BGRA across all rows and intact guard bytes\n", name);
}

int main()
{
    av_log_set_level(AV_LOG_ERROR);
    check("yuv420.jpg", AV_PIX_FMT_YUVJ420P);
    check("yuv422.jpg", AV_PIX_FMT_YUVJ422P);
}
