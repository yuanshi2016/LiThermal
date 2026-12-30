#include "videoCodec.h"
extern "C" {
#include <libavutil/time.h>
}
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <new>
#include <type_traits>

#ifdef LITHERMAL_CEDAR_MJPEG
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vdecoder.h>
#include <memoryAdapter.h>
#ifdef LITHERMAL_CEDAR_TEST
// Defined only by the isolated ARM decoder test, never by the application.
extern void *cedarTestSymbol(const char *name);
#endif
#endif

namespace
{
constexpr int MaxLivePacket = 256 * 1024;
bool complete(const AVPacket &p)
{
    // RTP can attach the producer's clock. Only that side data is known
    // to leave pixel interpretation unchanged, and the new packet keeps it.
    const bool timingOnly = !p.side_data_elems || (p.side_data_elems == 1 && p.side_data &&
                            p.side_data[0].type == AV_PKT_DATA_PRFT);
    return p.buf && p.data && timingOnly && !(p.flags & (AV_PKT_FLAG_CORRUPT | AV_PKT_FLAG_DISCARD)) &&
           p.size >= 4 && p.size <= MaxLivePacket &&
           p.data[0] == 0xff && p.data[1] == 0xd8 &&
           p.data[p.size-2] == 0xff && p.data[p.size-1] == 0xd9;
}

#if defined(LITHERMAL_CEDAR_MJPEG) || defined(LITHERMAL_CEDAR_TEST)
// Feed the board library only self-contained baseline, single-scan images.
// Reject partial tables and unsupported JPEG features before entering Cedar.
// FFmpeg remains available for all other packets, including changes in size.
bool baseline(const AVPacket &packet, const AVFrame &expected)
{
    if (!complete(packet) || expected.width < 16 || expected.width > PreviewWidth ||
        expected.height < 16 || expected.height > PreviewHeight || expected.width % 16 ||
        expected.height % 8 || (expected.format != AV_PIX_FMT_YUVJ420P &&
                                 expected.format != AV_PIX_FMT_YUVJ422P))
        return false;
    const uint8_t *p = packet.data + 2, *end = packet.data + packet.size - 2;
    const uint8_t sampling = expected.format == AV_PIX_FMT_YUVJ420P ? 0x22 : 0x21;
    bool sof = false;
    unsigned quant = 0, huffman = 0;
    while (end - p >= 4)
    {
        const int marker = p[1], length = p[2]*256 + p[3];
        if (p[0] != 0xff || length < 2 || length > end - p - 2)
            return false;
        const auto *next = p + 2 + length;
        p += 4;
        switch (marker)
        {
        case 0xe0: // APP0
        case 0xfe: // comment
            break;
        case 0xdb:
            if (p == next)
                return false;
            while (p < next)
            {
                if (next - p < 65 || p[0] > 1 || (quant & (1u << p[0])))
                    return false;
                quant |= 1u << *p++;
                for (int i = 0; i < 64; ++i)
                    if (!*p++)
                        return false;
            }
            break;
        case 0xc4:
            if (p == next)
                return false;
            while (p < next)
            {
                if (next - p < 17 || (*p & ~0x11))
                    return false;
                const unsigned id = *p++;
                const unsigned bit = 1u << ((id >> 3) | (id & 1));
                if (huffman & bit)
                    return false;
                huffman |= bit;
                int codes = 1, count = 0;
                for (int i = 0; i < 16; ++i)
                {
                    codes = codes * 2 - p[i];
                    if (codes <= 0)
                        return false;
                    count += p[i];
                }
                p += 16;
                if (!count || count > (id < 16 ? 12 : 162) || count > next - p)
                    return false;
                for (int i = 0; i < count; ++i, ++p)
                    if (id < 16 ? *p > 11 : (*p & 15) > 10)
                        return false;
            }
            break;
        case 0xc0:
            if (sof || length != 17 || p[0] != 8 || p[1]*256+p[2] != expected.height ||
                p[3]*256+p[4] != expected.width || p[5] != 3 || p[6] != 1 ||
                p[7] != sampling || p[8] || p[9] != 2 || p[10] != 0x11 ||
                p[11] != 1 || p[12] != 3 || p[13] != 0x11 || p[14] != 1)
                return false;
            sof = true;
            break;
        case 0xda:
        {
            static constexpr uint8_t scan[] = {3,1,0,2,0x11,3,0x11,0,63,0};
            if (!sof || quant != 3 || huffman != 15 || length != 12 ||
                std::memcmp(p, scan, sizeof(scan)) || next == end)
                return false;
            for (p = next; p < end; ++p)
                if (*p == 0xff && (++p == end || *p != 0))
                    return false;
            return true;
        }
        default:
            return false;
        }
        p = next;
    }
    return false;
}
#endif

#ifdef LITHERMAL_CEDAR_MJPEG
// Tina sun8iw20 libcedarx 2.8-1, ARM EABI hard float. Do not substitute
// the similarly named JPEG wrapper, which is absent from the stock image.
static_assert(sizeof(VConfig) == 196 && offsetof(VConfig, memops) == 124 &&
              sizeof(VideoStreamInfo) == 60 && sizeof(VideoStreamDataInfo) == 56 &&
              sizeof(VideoPicture) == 296 && offsetof(VideoPicture, pData0) == 80,
              "Unsupported Cedar decoder ABI");

#ifndef LITHERMAL_CEDAR_TEST
bool device(const char *path)
{
    struct stat st{};
    return !stat(path, &st) && S_ISCHR(st.st_mode) && !access(path, R_OK | W_OK);
}

// Registration stores function pointers in libvideoengine. Keep the two
// library handles alive across reconnects and register only MJPEG once.
struct Libraries
{
    void *decoder = dlopen("/usr/lib/libvdecoder.so", RTLD_NOW | RTLD_LOCAL);
    void *plugin = decoder ? dlopen("/usr/lib/libawmjpeg.so", RTLD_NOW | RTLD_LOCAL) : nullptr;
    ~Libraries()
    {
        if (plugin)
            dlclose(plugin);
        if (decoder)
            dlclose(decoder);
    }
};
#endif

struct CedarApi
{
    decltype(&MemAdapterGetOpsS) memory;
    decltype(&CreateVideoDecoder) create;
    decltype(&DestroyVideoDecoder) destroy;
    decltype(&InitializeVideoDecoder) initialize;
    decltype(&RequestVideoStreamBuffer) request;
    decltype(&SubmitVideoStreamData) submit;
    decltype(&DecodeVideoStream) decode;
    decltype(&GetVideoFbmBufInfo) info;
    decltype(&RequestPicture) picture;
    decltype(&ReturnPicture) release;

    bool load()
    {
#ifdef LITHERMAL_CEDAR_TEST
        auto lookup = cedarTestSymbol;
#else
        if (!device("/dev/cedar_dev") || !device("/dev/ion"))
            return false;
        static Libraries libraries;
        if (!libraries.plugin)
            return false;
        const auto lookup = [](const char *name) {
            return dlsym(!std::strcmp(name, "CedarPluginVDInit") ?
                         libraries.plugin : libraries.decoder, name);
        };
#endif
        const auto bind = [&lookup](auto &fn, const char *name) {
            using Function = typename std::remove_reference<decltype(fn)>::type;
            fn = reinterpret_cast<Function>(lookup(name));
            return fn != nullptr;
        };
        void (*registerPlugin)() = nullptr;
        if (!bind(registerPlugin, "CedarPluginVDInit") ||
            !bind(memory, "MemAdapterGetOpsS") || !bind(create, "CreateVideoDecoder") ||
            !bind(destroy, "DestroyVideoDecoder") || !bind(initialize, "InitializeVideoDecoder") ||
            !bind(request, "RequestVideoStreamBuffer") || !bind(submit, "SubmitVideoStreamData") ||
            !bind(decode, "DecodeVideoStream") || !bind(info, "GetVideoFbmBufInfo") ||
            !bind(picture, "RequestPicture") || !bind(release, "ReturnPicture"))
            return false;
        static const bool registered = (registerPlugin(), true);
        return registered;
    }
};
#endif
}

#ifdef LITHERMAL_CEDAR_TEST
bool testCedarBaseline(const AVPacket &p, const AVFrame &f) { return baseline(p, f); }
#endif

struct VideoCodec::CedarDecoder
{
#ifdef LITHERMAL_CEDAR_MJPEG
    CedarApi api{};
    ScMemOpsS *mem = nullptr;
    VideoDecoder *decoder = nullptr;
    AVFrame *image = nullptr;
    int64_t serial = 0;

    ~CedarDecoder()
    {
        av_frame_free(&image);
        if (decoder)
            api.destroy(decoder);
        if (mem)
            mem->close();
    }

    bool start(const AVFrame &reference)
    {
        for (int i = 0; i < 3; ++i)
            if (!reference.data[i] || reference.linesize[i] < (i ? reference.width/2 : reference.width))
                return false;
        if (!api.load())
            return false;
        auto *ops = api.memory();
        if (!ops || !ops->open || !ops->close || !ops->flush_cache || ops->open() != 0)
            return false;
        mem = ops;
        decoder = api.create();
        image = av_frame_alloc();
        if (!decoder || !image)
            return false;
        image->width = reference.width;
        image->height = reference.height;
        image->format = reference.format;
        if (av_frame_get_buffer(image, 32) < 0)
            return false;

        VideoStreamInfo stream{};
        stream.eCodecFormat = VIDEO_CODEC_FORMAT_MJPEG;
        stream.nWidth = image->width;
        stream.nHeight = image->height;
        stream.bIsFramePackage = 1;
        VConfig config{};
        config.memops = mem;
        config.eOutputPixelFormat = image->format == AV_PIX_FMT_YUVJ420P ?
                                    PIXEL_FORMAT_YV12 : PIXEL_FORMAT_YUV_PLANER_422;
        config.nAlignStride = 16;
        config.nSupportMaxWidth = image->width;
        config.nSupportMaxHeight = image->height;
        config.nVbvBufferSize = 2 * MaxLivePacket;
        return api.initialize(decoder, &stream, &config) == 0 && !config.bIsSoftDecoderFlag;
    }

    bool copy(const VideoPicture &p, const AVFrame *reference)
    {
        const bool sub = image->format == AV_PIX_FMT_YUVJ420P;
        const int w = image->width, h = image->height;
        const bool yv12 = p.ePixelFormat == PIXEL_FORMAT_YV12;
        // Reject reordering, cropping, padding outside the expected buffer,
        // 4:2:2 -> 4:2:0 conversion, tiled surfaces and compressed output.
        if (p.nPts != serial || p.nStreamIndex || p.bFrameErrorFlag ||
            p.bTopFieldError || p.bBottomFieldError || p.b10BitPicFlag ||
            p.bEnableAfbcFlag || p.nLbcSize || p.nWidth != w || p.nLineStride != w ||
            (p.nHeight != h && p.nHeight != ((h+15) & ~15)) ||
            p.nTopOffset || p.nLeftOffset || p.nRightOffset != w || p.nBottomOffset != h ||
            (sub ? !yv12 && p.ePixelFormat != PIXEL_FORMAT_YUV_PLANER_420 :
                   p.ePixelFormat != PIXEL_FORMAT_YUV_PLANER_422))
            return false;
        const int ySize = w * p.nHeight, chromaSize = ySize / (sub ? 4 : 2);
        const auto base = reinterpret_cast<uintptr_t>(p.pData0);
        if (!base || p.nBufSize < ySize + 2*chromaSize ||
            base > UINTPTR_MAX - (ySize + 2*chromaSize) ||
            reinterpret_cast<uintptr_t>(p.pData1) != base + ySize ||
            reinterpret_cast<uintptr_t>(p.pData2) != base + ySize + chromaSize)
            return false;

        char *planes[] = {p.pData0, yv12 ? p.pData2 : p.pData1, yv12 ? p.pData1 : p.pData2};
        for (int i = 0; i < 3; ++i)
        {
            mem->flush_cache(planes[i], i ? chromaSize : ySize);
            const int width = i ? w/2 : w, height = i && sub ? h/2 : h;
            auto *src = reinterpret_cast<const uint8_t *>(planes[i]);
            // Cross-check all planes against the stock software decoder on
            // the first frame. Allow only small IDCT rounding differences.
            int error = 0;
            for (int y = 0; y < height; ++y, src += width)
            {
                if (reference)
                {
                    const auto *ref = reference->data[i] + y*reference->linesize[i];
                    for (int x = 0; x < width; ++x)
                    {
                        const int delta = std::abs(src[x] - ref[x]);
                        if (delta > 3)
                            return false;
                        error += delta;
                    }
                }
                std::memcpy(image->data[i] + y*image->linesize[i], src, width);
            }
            if (error > width*height)
                return false;
        }
        return true;
    }

    const AVFrame *read(const AVPacket &packet, const AVFrame *reference)
    {
        if (!baseline(packet, reference ? *reference : *image) || (reference && !start(*reference)))
            return nullptr;
        char *first = nullptr, *wrap = nullptr;
        int size = 0, tail = 0;
        if (api.request(decoder, packet.size, &first, &size, &wrap, &tail, 0) ||
            !first || size <= 0 || tail < 0)
            return nullptr;
        const int head = std::min(packet.size, size);
        const int rest = packet.size - head;
        if (rest && (!wrap || rest > tail))
            return nullptr;
        std::memcpy(first, packet.data, head);
        if (rest)
            std::memcpy(wrap, packet.data + head, rest);
        VideoStreamDataInfo data{};
        data.pData = first;
        data.nLength = packet.size;
        data.nPts = ++serial;
        data.bIsFirstPart = data.bIsLastPart = data.bValid = 1;
        if (api.submit(decoder, &data, 0))
            return nullptr;
        // One packet, one attempt. Never spin on an empty output queue or
        // wait for a future packet to disambiguate the recording timestamp.
        const int result = api.decode(decoder, 0, 0, 0, 0);
        if (result != VDECODE_RESULT_FRAME_DECODED && result != VDECODE_RESULT_KEYFRAME_DECODED)
            return nullptr;
        const auto *info = api.info(decoder);
        if (!info || info->bIsSoftDecoderFlag)
            return nullptr;
        auto *picture = api.picture(decoder, 0);
        if (!picture)
            return nullptr;
        const bool valid = copy(*picture, reference);
        const int returned = api.release(decoder, picture);
        return valid && !returned ? image : nullptr;
    }
#else
    const AVFrame *read(const AVPacket &, const AVFrame *) { return nullptr; }
#endif
};

VideoCodec::VideoCodec(const std::atomic<bool> &stop) : stopping(stop) {}
VideoCodec::~VideoCodec() { closeInput(); }

int VideoCodec::interrupt(void *opaque)
{
    auto &self = *static_cast<VideoCodec *>(opaque);
    return self.stopping.load() || av_gettime_relative() >= self.deadline;
}

bool VideoCodec::open(const char *url, Input requested)
{
    closeInput();
    if (!initInput(url))
    {
        closeInput();
        return false;
    }
    if (decoder->codec_id == AV_CODEC_ID_MJPEG && requested != Input::File)
    {
        mode = requested;
        previous = av_packet_alloc(); // Reuse is optional under memory pressure.
    }
    return true;
}

bool VideoCodec::initInput(const char *url)
{
    input = avformat_alloc_context();
    if (!input)
        return false;
    input->interrupt_callback = {interrupt, this};
    deadline = av_gettime_relative() + 4000000;
    if (avformat_open_input(&input, url, nullptr, nullptr) < 0 || interrupt(this))
        return false;
    deadline = av_gettime_relative() + 3000000;
    if (avformat_find_stream_info(input, nullptr) < 0 || interrupt(this))
        return false;
    streamIndex = av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (streamIndex < 0)
        return false;
    const auto *params = input->streams[streamIndex]->codecpar;
    const auto *codec = avcodec_find_decoder(params->codec_id);
    if (!codec)
        return false;
    decoder = avcodec_alloc_context3(codec);
    if (!decoder || avcodec_parameters_to_context(decoder, params) < 0)
        return false;
    // Bound decoded allocations on the 128 MB target, including resolution changes.
    decoder->max_pixels = 1920 * 1080;
    if (avcodec_open2(decoder, codec, nullptr) < 0)
        return false;
    frame = av_frame_alloc();
    packet = av_packet_alloc();
    return frame && packet;
}

void VideoCodec::closeInput()
{
    deadline = av_gettime_relative() + 500000;
    output = nullptr;
    cedar.reset();
    mode = Input::File;
    triedCedar = false;
    decodedBy = Path::Software;
    avformat_close_input(&input);
    avcodec_free_context(&decoder);
    av_frame_free(&frame);
    av_packet_free(&packet);
    av_packet_free(&previous);
    preview.reset();
    plain.reset();
    streamIndex = -1;
}

// 1 = accepted, 0 = skip packet, -1 = tear down this connection.
int VideoCodec::decodePacket()
{
    if (cedar)
    {
        output = cedar->read(*packet, nullptr);
        if (output)
        {
            decodedBy = Path::Cedar;
            return 1;
        }
        // Retry the exact same packet below. No more driver calls until
        // reconnect, including after a resolution or color format change.
        cedar.reset();
    }
    if (avcodec_send_packet(decoder, packet) < 0)
        return 0;
    const int ret = avcodec_receive_frame(decoder, frame);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_INVALIDDATA)
        return 0;
    if (ret < 0 || frame->width <= 0 || frame->height <= 0 || frame->format < 0 ||
        !frame->data[0] || (frame->flags & AV_FRAME_FLAG_CORRUPT))
        return -1;
    output = frame;
    decodedBy = Path::Software;
    if (mode == Input::Cedar)
    {
        decodedBy = Path::Fallback;
        if (!triedCedar)
        {
            triedCedar = true;
            cedar.reset(new (std::nothrow) CedarDecoder);
            const auto *candidate = cedar ? cedar->read(*packet, frame) : nullptr;
            if (candidate)
            {
                output = candidate;
                decodedBy = Path::Cedar;
            }
            else
                cedar.reset();
        }
    }
    return 1;
}

bool VideoCodec::readFrame(uint64_t *decodeUs)
{
    if (decodeUs)
        *decodeUs = 0;
    if (!input)
        return false;
    // Only retain the last successful, complete, bounded live packet.
    // Swapping packet containers avoids cloning or hashing the bitstream.
    const AVFrame *reuse = previous && output && complete(*packet) ? output : nullptr;
    if (reuse)
        std::swap(previous, packet);
    output = nullptr;
    deadline = av_gettime_relative() + 2000000;
    while (!interrupt(this))
    {
        av_packet_unref(packet);
        // A demuxer can still return its buffered final packet on interruption.
        if (av_read_frame(input, packet) < 0 || interrupt(this))
            return false;
        if (packet->stream_index != streamIndex || (packet->flags & AV_PKT_FLAG_CORRUPT))
            continue;
        const int64_t started = decodeUs ? av_gettime_relative() : 0;
        const bool same = reuse && packet->size == previous->size && complete(*packet) &&
                          !std::memcmp(packet->data, previous->data, packet->size);
        if (reuse)
            av_packet_unref(previous);
        int result = 1;
        if (same)
        {
            // Reuse only decoded pixels. The new packet, receipt time,
            // recording, temperature lookup and display filters still run.
            output = reuse;
            decodedBy = Path::Reused;
        }
        else
        {
            reuse = nullptr;
            result = decodePacket();
        }
        if (decodeUs)
            *decodeUs += av_gettime_relative() - started;
        if (result)
        {
            if (interrupt(this))
                output = nullptr;
            return result > 0 && output;
        }
    }
    return false;
}

bool VideoCodec::convert(uint8_t *pixels, size_t capacity, unsigned quality,
                         uint64_t frameMs, unsigned epoch, bool allowFusion)
{
    return output && preview.convert(*output, pixels, capacity, quality, frameMs, epoch, allowFusion);
}

EncodedFrame VideoCodec::referenceFrame(bool first) const
{
    EncodedFrame frameRef;
    if (!output || !packet || packet->stream_index != streamIndex || !packet->data ||
        packet->size <= 0 || !decoder || decoder->codec_id != AV_CODEC_ID_MJPEG)
        return {};
    if (first)
    {
        const auto *stream = input->streams[streamIndex];
        frameRef.params.reset(avcodec_parameters_alloc());
        if (!frameRef.params || avcodec_parameters_copy(frameRef.params.get(), stream->codecpar) < 0)
            return {};
        frameRef.timeBase = stream->time_base;
    }
    frameRef.packet.reset(av_packet_clone(packet));
    return frameRef;
}
