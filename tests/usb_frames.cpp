#include "usbFrames.h"
#include "utils/tiny_jpeg.h"
extern "C" {
#include <libavutil/log.h>
}
#include <algorithm>
#include <cassert>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

namespace
{
using Bytes = std::vector<uint8_t>;
constexpr int W = 320, H = 240;

Bytes fixture(const char *name)
{
    std::ifstream file(std::string(TEST_FIXTURES) + "/" + name, std::ios::binary);
    assert(file);
    return {std::istreambuf_iterator<char>(file), {}};
}

Bytes quadrants(int width, int height)
{
    const uint8_t colors[][4] = {{32,32,224,0}, {32,224,32,127}, {224,32,32,255}, {128,128,128,0}};
    Bytes pixels(width * height * 4);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            memcpy(pixels.data() + (y * width + x) * 4, colors[(x >= width/2) + 2*(y >= height/2)], 4);
    return pixels;
}

Bytes jpeg(const Bytes &pixels, int width, int height)
{
    Bytes result;
    auto append = [](void *out, void *data, int n) {
        auto &b = *static_cast<Bytes *>(out);
        const auto *p = static_cast<const uint8_t *>(data);
        b.insert(b.end(), p, p + n);
    };
    assert(tje_encode_with_func(append, &result, 2, width, height, 4, pixels.data()));
    return result;
}

size_t marker(const Bytes &packet, uint8_t id)
{
    const uint8_t key[] = {0xff, id};
    const auto p = std::search(packet.begin(), packet.end(), key, key + 2);
    assert(p != packet.end());
    return size_t(p - packet.begin());
}

void checkJpeg(const Bytes &packet)
{
    assert(packet.size() > 64 && packet.size() <= 131072);
    assert(packet[0] == 0xff && packet[1] == 0xd8);
    assert(packet[packet.size()-2] == 0xff && packet.back() == 0xd9);
    const auto sof = marker(packet, 0xc0);
    assert(sof + 10 < packet.size() && packet[sof+4] == 8);
    assert(packet[sof+5] * 256 + packet[sof+6] == H);
    assert(packet[sof+7] * 256 + packet[sof+8] == W);
}

void checkColors(const Bytes &yuyv)
{
    // BT.601 limited range, in wire order Y0 U Y1 V.
    const int samples[][4] = {{93,100,93,212}, {141,72,141,58}, {63,212,63,114}, {126,128,126,128}};
    assert(yuyv.size() == 153600);
    for (int y = 0; y < H; ++y)
    {
        if (std::abs(y - H/2) < 16)
            continue;
        for (int x = 0; x < W; x += 2)
        {
            if (std::abs(x - W/2) < 16)
                continue;
            const auto *expected = samples[(x >= W/2) + 2*(y >= H/2)];
            for (int c = 0; c < 4; ++c)
                assert(std::abs(yuyv[2 * (y*W + x) + c] - expected[c]) <= 7);
        }
    }
}

void colors(usb::Frames &frames)
{
    Bytes packed, encoded;
    for (const auto *name : {"yuv420.jpg", "yuv422.jpg"})
    {
        const auto packet = fixture(name);
        assert(frames.render(packet.data(), packet.size(), true, true, 0, encoded));
        assert(encoded == packet);
        assert(frames.render(packet.data(), packet.size(), true, false, 0, packed));
        checkColors(packed);
        const int gray = packed[2 * (180 * W + 240)];
        for (int brightness : {-64, 64})
        {
            assert(frames.render(packet.data(), packet.size(), true, true, brightness, encoded));
            checkJpeg(encoded);
            assert(encoded != packet);
            const auto first = encoded;
            assert(frames.render(packet.data(), packet.size(), true, true, brightness, encoded));
            assert(first == encoded); // Adjustments never accumulate on a reused decoded frame.
            assert(frames.render(encoded.data(), encoded.size(), true, false, 0, encoded));
            const int delta = encoded[2 * (180 * W + 240)] - gray;
            assert(std::abs(delta - (brightness > 0 ? 55 : -55)) <= 4);
        }
        assert(frames.render(packet.data(), packet.size(), true, true, 0, encoded));
        assert(encoded == packet && packet == fixture(name));
    }
    for (const int width : {160, 161, 256, 320})
    {
        const int height = width * 3 / 4;
        const auto pixels = quadrants(width, height);
        const auto packet = jpeg(pixels, width, height);
        assert(frames.render(packet.data(), packet.size(), true, false, 0, packed));
        checkColors(packed);
        assert(frames.render(packet.data(), packet.size(), true, true, 0, encoded));
        checkJpeg(encoded);
        assert((packet == encoded) == (width == W));
        assert(frames.render(encoded.data(), encoded.size(), true, false, 0, packed));
        checkColors(packed);
    }

    auto bgra = quadrants(W, H);
    const auto original = bgra;
    assert(frames.render(bgra.data(), bgra.size(), false, false, 0, packed));
    checkColors(packed);
    assert(frames.render(bgra.data(), bgra.size(), false, true, 0, encoded));
    checkJpeg(encoded);
    assert(frames.render(encoded.data(), encoded.size(), true, false, 0, packed));
    checkColors(packed);
    assert(frames.render(bgra.data(), bgra.size(), false, false, 64, packed));
    assert(packed[2 * (180 * W + 240)] == 181);
    assert(frames.render(bgra.data(), bgra.size(), false, false, -64, packed));
    assert(packed[2 * (180 * W + 240)] == 71 && bgra == original);
    const uint8_t pair[] = {0,0,255,0, 255,0,0,255};
    memcpy(bgra.data(), pair, sizeof(pair));
    assert(frames.render(bgra.data(), bgra.size(), false, false, 0, bgra));
    assert(bgra[0] == 82 && bgra[1] == 165 && bgra[2] == 41 && bgra[3] == 175);
    puts("PASS 420/422 passthrough, small MJPEG scaling, BGRA, YUYV order, brightness and source isolation");
}

void fallback(usb::Frames &frames)
{
    Bytes black, packed, encoded;
    assert(frames.render(nullptr, 0, true, true, 64, black));
    checkJpeg(black);
    Bytes pixels(W * H * 4);
    uint32_t state = 3325;
    for (auto &p : pixels)
    {
        state = state * 1664525u + 1013904223u;
        p = uint8_t(state >> 24);
    }
    const auto noisy = jpeg(pixels, W, H);
    assert(noisy.size() > 131072 && noisy.size() <= 262144);
    assert(frames.render(pixels.data(), pixels.size(), false, true, 0, encoded));
    checkJpeg(encoded);
    assert(frames.render(encoded.data(), encoded.size(), true, false, 0, packed));
    assert(frames.render(noisy.data(), noisy.size(), true, true, 0, encoded));
    checkJpeg(encoded);
    assert(frames.render(encoded.data(), encoded.size(), true, false, 0, packed));
    assert(frames.render(nullptr, 0, false, true, -64, encoded) && black == encoded);
    assert(frames.render(encoded.data(), encoded.size(), true, false, 0, packed));
    for (size_t i = 0; i < packed.size(); i += 2)
        assert(packed[i] <= 18 && packed[i+1] == 128);
    assert(frames.render(nullptr, 0, true, false, 64, packed) && packed.size() == 153600);
    for (size_t i = 0; i < packed.size(); i += 2)
        assert(packed[i] == 16 && packed[i+1] == 128);
    puts("PASS noisy-frame size cap, complete JPEG fallback, stale-free black video and cached black JPEG");
}

void damaged(usb::Frames &frames)
{
    Bytes out;
    const auto packet = fixture("yuv420.jpg");
    const auto reject = [&](const uint8_t *p, size_t size, bool jpegSource = true, int brightness = 0) {
        for (bool asJpeg : {true, false})
        {
            out.assign(8, 0x7e);
            assert(!frames.render(p, size, jpegSource, asJpeg, brightness, out) && out.empty());
        }
    };
    reject(nullptr, 1);
    reject(packet.data(), 0);
    reject(packet.data(), packet.size(), false);
    reject(packet.data(), SIZE_MAX);
    reject(packet.data(), packet.size(), true, INT_MIN);
    reject(packet.data(), packet.size(), true, 65);
    const auto sof = marker(packet, 0xc0), sos = marker(packet, 0xda);
    const auto quant = marker(packet, 0xdb), huffman = marker(packet, 0xc4);
    const auto corrupt = [&](size_t offset, uint8_t value) {
        Bytes bad(packet);
        bad.at(offset) = value;
        reject(bad.data(), bad.size());
    };
    corrupt(0, 0);
    corrupt(packet.size() - 1, 0);
    corrupt(sof + 1, 0xc2);
    corrupt(sof + 5, 1);
    corrupt(sof + 7, 2);
    corrupt(sof + 6, 0);
    corrupt(quant + 5, 0);
    corrupt(huffman + 5, 255);
    corrupt(sos + 6, 0x33);
    corrupt(sos + 3, 0);
    // Never inherit a missing Huffman table from the previous good packet.
    assert(frames.render(packet.data(), packet.size(), true, true, 0, out));
    Bytes bad(packet);
    const size_t table = packet[huffman+2] * 256 + packet[huffman+3] + 2;
    bad.erase(bad.begin() + huffman, bad.begin() + huffman + table);
    reject(bad.data(), bad.size());
    bad = packet;
    bad.insert(bad.end(), packet.begin(), packet.end());
    reject(bad.data(), bad.size());
    // Valid framing and tables but insufficient entropy to decode a frame.
    bad.assign(packet.begin(), packet.begin() + sos + 2 + packet[sos + 3] + 1);
    bad.insert(bad.end(), {0xff, 0xd9});
    reject(bad.data(), bad.size());
    assert(frames.render(packet.data(), packet.size(), true, true, 0, out) && out == packet);

    Bytes tagged(packet);
    tagged.insert(tagged.begin() + 2, {0xff,0xef,0,10,'p','r','i','v','a','t','e','!'});
    assert(frames.render(tagged.data(), tagged.size(), true, true, 0, out));
    checkJpeg(out);
    const char needle[] = "private!";
    assert(std::search(out.begin(), out.end(), needle, needle + 8) == out.end());
    assert(frames.render(out.data(), out.size(), true, false, 0, out));
    checkColors(out);
    puts("PASS malformed packets, oversized dimensions, failed decode, reconnect and metadata removal");
}
}

int main()
{
    av_log_set_level(AV_LOG_QUIET);
    usb::Frames frames;
    fallback(frames);
    colors(frames);
    damaged(frames);
}
