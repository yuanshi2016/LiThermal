#include "usbFrames.h"
#include "videoCodec.h"
#include "utils/tiny_jpeg.h"
#include <algorithm>
#include <cstring>
#include <new>

namespace usb
{
namespace
{
constexpr size_t MaxInput = 256 * 1024, MaxJpeg = 128 * 1024;
constexpr size_t YuyvBytes = PreviewWidth * PreviewHeight * 2;
using Bytes = std::vector<uint8_t>;

struct Image
{
    int width = 0, height = 0;
    bool direct = true;
};

int word(const uint8_t *p) { return p[0] * 256 + p[1]; }

// A live module packet must contain one self-contained baseline scan. Check
// size before decoding and require its own tables so a damaged packet cannot
// silently borrow decoder state from an earlier source.
bool inspect(const uint8_t *data, size_t size, Image &image)
{
    if (size < 4 || size > MaxInput || word(data) != 0xffd8 || word(data + size - 2) != 0xffd9)
        return false;
    const auto *p = data + 2, *end = data + size - 2;
    int components = 0;
    uint8_t ids[3]{};
    unsigned quant = 0, required = 0, dc = 0, ac = 0;
    bool restart = false;
    while (end - p >= 4)
    {
        const int marker = p[1], length = word(p + 2);
        if (*p != 0xff || length < 2 || length > end - p - 2)
            return false;
        const auto *next = p + 2 + length;
        p += 4;
        switch (marker)
        {
        case 0xc0: // SOF0, 8-bit grayscale or YCbCr 4:4:4, 4:2:2 or 4:2:0.
            if (components || length < 8 || p[0] != 8 || (p[5] != 1 && p[5] != 3))
                return false;
            image.width = word(p + 3);
            image.height = word(p + 1);
            components = p[5];
            if (!image.width || !image.height || image.width > PreviewWidth ||
                image.height > PreviewHeight || length != 8 + 3 * components)
                return false;
            for (int i = 0; i < components; ++i)
            {
                const auto *c = p + 6 + i * 3;
                if (c[2] > 3 || (c[1] != 0x11 && (i || (c[1] != 0x21 && c[1] != 0x22))))
                    return false;
                ids[i] = c[0];
                required |= 1u << c[2];
            }
            if (components == 3 && (ids[0] == ids[1] || ids[0] == ids[2] || ids[1] == ids[2]))
                return false;
            break;
        case 0xdb: // DQT
            if (p == next)
                return false;
            while (p < next)
            {
                if (next - p < 65 || *p > 3 || memchr(p + 1, 0, 64))
                    return false;
                quant |= 1u << *p;
                p += 65;
            }
            break;
        case 0xc4: // DHT
            if (p == next)
                return false;
            while (p < next)
            {
                if (next - p < 17 || (*p & ~0x13))
                    return false;
                const unsigned table = *p++;
                int symbols = 0, freeCodes = 1;
                for (int i = 0; i < 16; ++i)
                {
                    freeCodes = 2 * freeCodes - *p;
                    if (freeCodes <= 0)
                        return false;
                    symbols += *p++;
                }
                if (!symbols || symbols > (table < 16 ? 12 : 162) || symbols > next - p)
                    return false;
                (table < 16 ? dc : ac) |= 1u << (table & 3);
                for (int i = 0; i < symbols; ++i, ++p)
                    if (table < 16 ? *p > 11 : (*p & 15) > 10)
                        return false;
            }
            break;
        case 0xdd:
            if (length != 4)
                return false;
            restart = word(p) != 0;
            break;
        case 0xda: // Exactly one full scan and one EOI. No appended captures.
            if (!components || (quant & required) != required || length != 6 + 2 * components ||
                p[0] != components || next[-3] != 0 || next[-2] != 63 || next[-1] != 0 || next == end)
                return false;
            for (int i = 0; i < components; ++i)
            {
                const int tables = p[2 + 2*i];
                if (p[1 + 2*i] != ids[i] || !(dc & (1u << (tables >> 4))) || !(ac & (1u << (tables & 15))))
                    return false;
            }
            for (p = next; p < end; ++p)
                if (*p == 0xff && (++p == end || (*p && !(restart && *p >= 0xd0 && *p <= 0xd7))))
                    return false;
            return true;
        default:
            if (marker != 0xfe && (marker < 0xe0 || marker > 0xef))
                return false;
            // A vendor attachment or arbitrary comment is not part of a
            // camera view. Re-encode its pixels instead of exporting metadata.
            static constexpr char comment[] = "Created by Tiny JPEG Encoder";
            if (!(marker == 0xe0 && length == 16 && !memcmp(p, "JFIF\0", 5) && !p[12] && !p[13]) &&
                !(marker == 0xfe && length == int(sizeof(comment) + 1) &&
                  !memcmp(p, comment, sizeof(comment) - 1)))
                image.direct = false;
        }
        p = next;
    }
    return false;
}

struct Sink
{
    Bytes &bytes;
    bool full = false;
};

void append(void *opaque, void *data, int count)
{
    auto &sink = *static_cast<Sink *>(opaque);
    if (count <= 0 || size_t(count) > MaxJpeg - sink.bytes.size())
        sink.full = true;
    if (!sink.full)
    {
        const auto *p = static_cast<const uint8_t *>(data);
        sink.bytes.insert(sink.bytes.end(), p, p + count);
    }
}

bool encode(const uint8_t *pixels, Bytes &output)
{
    // This project's Tiny JPEG reads B,G,R from the first three bytes.
    // A noisy frame can exceed the UVC descriptor at quality 2. Retry at
    // quality 1 without growing storage or sending a truncated JPEG.
    output.reserve(MaxJpeg);
    for (int quality = 2; quality >= 1; --quality)
    {
        output.clear();
        Sink sink{output};
        if (!tje_encode_with_func(append, &sink, quality, PreviewWidth, PreviewHeight, 4, pixels))
            break;
        if (!sink.full && !output.empty())
            return true;
    }
    output.clear();
    return false;
}

void yuyv(const uint8_t *pixels, Bytes &output)
{
    // BT.601 video range. Share the mean chroma of each horizontal pair.
    output.resize(YuyvBytes);
    auto *dest = output.data();
    for (size_t i = 0; i < YuyvBytes; i += 4, pixels += 8)
    {
        const int b = pixels[0] + pixels[4], g = pixels[1] + pixels[5], r = pixels[2] + pixels[6];
        dest[i] = 16 + ((66*pixels[2] + 129*pixels[1] + 25*pixels[0] + 128) >> 8);
        dest[i+1] = (128*512 + 256 - 38*r - 74*g + 112*b) >> 9;
        dest[i+2] = 16 + ((66*pixels[6] + 129*pixels[5] + 25*pixels[4] + 128) >> 8);
        dest[i+3] = (128*512 + 256 + 112*r - 94*g - 18*b) >> 9;
    }
}

// Native 4:2:0 and 4:2:2 need only range adjustment and interleaving. Keep
// the JPEG luma samples and avoid a 300 KiB BGRA intermediate on this path.
struct VideoRange
{
    uint8_t y[256]{}, c[256]{};
    constexpr VideoRange()
    {
        for (int i = 0; i < 256; ++i)
        {
            y[i] = uint8_t(16 + (219 * i + 127) / 255);
            c[i] = uint8_t(16 + (224 * i + 127) / 255);
        }
    }
};

bool nativeYuyv(const AVFrame &frame, Bytes &output)
{
    const bool half = frame.format == AV_PIX_FMT_YUVJ420P;
    if ((!half && frame.format != AV_PIX_FMT_YUVJ422P) || frame.width != PreviewWidth ||
        frame.height != PreviewHeight)
        return false;
    static constexpr VideoRange range{};
    output.resize(YuyvBytes);
    auto *p = output.data();
    for (int row = 0; row < PreviewHeight; ++row)
    {
        const int chroma = half ? row / 2 : row;
        const auto *y = frame.data[0] + row * frame.linesize[0];
        const auto *u = frame.data[1] + chroma * frame.linesize[1];
        const auto *v = frame.data[2] + chroma * frame.linesize[2];
        for (int x = 0; x < PreviewWidth; x += 2, p += 4)
        {
            p[0] = range.y[y[x]];
            p[1] = range.c[u[x/2]];
            p[2] = range.y[y[x+1]];
            p[3] = range.c[v[x/2]];
        }
    }
    return true;
}
}

struct Frames::Decoder
{
    AVCodecContext *codec = nullptr;
    AVFrame *frame = nullptr;
    AVPacket *packet = nullptr;
    SwsContext *scale = nullptr;

    ~Decoder()
    {
        sws_freeContext(scale);
        av_packet_free(&packet);
        av_frame_free(&frame);
        avcodec_free_context(&codec);
    }

    bool open()
    {
        const auto *mjpeg = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
        if (!mjpeg || !(codec = avcodec_alloc_context3(mjpeg)))
            return false;
        codec->thread_count = 1;
        codec->max_pixels = PreviewWidth * PreviewHeight;
        codec->err_recognition = AV_EF_BITSTREAM | AV_EF_BUFFER | AV_EF_EXPLODE;
        frame = av_frame_alloc();
        packet = av_packet_alloc();
        return frame && packet && avcodec_open2(codec, mjpeg, nullptr) >= 0;
    }

    bool read(const uint8_t *data, size_t bytes, const Image &image)
    {
        if (!codec && !open())
            return false;
        if (frame->data[0] && packet->size == int(bytes) && !memcmp(packet->data, data, bytes))
            return true;
        av_frame_unref(frame);
        if (!packet->buf || !av_buffer_is_writable(packet->buf) ||
            size_t(packet->buf->size) < bytes + AV_INPUT_BUFFER_PADDING_SIZE)
        {
            av_packet_unref(packet);
            if (av_new_packet(packet, int((bytes + 4095) & ~size_t(4095))) < 0)
                return false;
        }
        packet->size = int(bytes);
        memcpy(packet->data, data, bytes);
        memset(packet->data + bytes, 0, AV_INPUT_BUFFER_PADDING_SIZE);
        return avcodec_send_packet(codec, packet) >= 0 && avcodec_receive_frame(codec, frame) >= 0 &&
               frame->width == image.width && frame->height == image.height && frame->data[0] &&
               frame->format >= 0 && !(frame->flags & AV_FRAME_FLAG_CORRUPT) && !frame->decode_error_flags;
    }

    bool convert(Bytes &pixels)
    {
        // Accurate rounding avoids the zero-row 320x240 YUV420/422 path in
        // the Tina ARM libraries. Keep the scaler across equal input sizes.
        scale = sws_getCachedContext(scale, frame->width, frame->height, AVPixelFormat(frame->format),
                                     PreviewWidth, PreviewHeight, AV_PIX_FMT_BGRA,
                                     SWS_BILINEAR | SWS_ACCURATE_RND, nullptr, nullptr, nullptr);
        if (!scale)
            return false;
        pixels.resize(PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE);
        uint8_t *dst[4] = {pixels.data()};
        int stride[4] = {PreviewWidth * 4};
        return sws_scale(scale, frame->data, frame->linesize, 0, frame->height, dst, stride) == PreviewHeight;
    }
};

Frames::Frames() = default;
Frames::~Frames() = default;

bool Frames::render(const uint8_t *data, size_t bytes, bool jpegSource, bool jpegTarget,
                    int brightness, Bytes &output)
{
    // Preserve a caller's input if it also supplied the previous output
    // buffer as this frame. The ordinary worker path reuses separate buffers.
    const auto offset = uintptr_t(data) - uintptr_t(output.data());
    if (data && offset < output.size())
    {
        Bytes converted;
        const bool ok = bytes <= output.size() - offset &&
                        render(data, bytes, jpegSource, jpegTarget, brightness, converted);
        output.swap(converted);
        return ok;
    }
    try
    {
        output.clear();
        if (brightness < -64 || brightness > 64)
            return false;
        if (!data)
        {
            if (bytes)
                return false;
            if (!jpegTarget)
            {
                output.resize(YuyvBytes);
                for (size_t i = 0; i < YuyvBytes; i += 2)
                {
                    output[i] = 16;
                    output[i+1] = 128;
                }
                return true;
            }
            if (blackJpeg.empty())
            {
                // A module using passthrough may never need an RGB buffer.
                const bool temporary = pixels.empty();
                pixels.assign(PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE, 0);
                const bool ok = encode(pixels.data(), output);
                if (temporary)
                    Bytes().swap(pixels);
                if (!ok)
                    return false;
                blackJpeg = output;
            }
            else
                output = blackJpeg;
            return true;
        }
        if (jpegSource)
        {
            Image image;
            if (!inspect(data, bytes, image))
                return false;
            if (!decoder)
                decoder.reset(new Decoder);
            if (!decoder->read(data, bytes, image))
            {
                decoder.reset();
                return false;
            }
            if (jpegTarget && !brightness && image.direct && bytes <= MaxJpeg &&
                image.width == PreviewWidth && image.height == PreviewHeight)
            {
                output.assign(data, data + bytes);
                return true;
            }
            if (!jpegTarget && !brightness && nativeYuyv(*decoder->frame, output))
                return true;
            if (!decoder->convert(pixels))
                return false;
            data = pixels.data();
        }
        else if (bytes != PreviewBytes)
            return false;
        if (brightness)
        {
            pixels.resize(PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE);
            for (int i = 0; i < PreviewBytes; i += 4)
                for (int c = 0; c < 3; ++c)
                    pixels[i+c] = uint8_t(std::min(255, std::max(0, data[i+c] + brightness)));
            data = pixels.data();
        }
        if (jpegTarget)
            return encode(data, output);
        yuyv(data, output);
        return true;
    }
    catch (const std::bad_alloc &)
    {
        output.clear();
        return false;
    }
}
}
