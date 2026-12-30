// Real FFmpeg demux/recording references. Only the proprietary board API
// is injected, and only into this target. No device or network is opened.
#include "videoCodec.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>
#include <unistd.h>

#ifdef LITHERMAL_CEDAR_MJPEG
#include <memoryAdapter.h>
#include <vdecoder.h>
#endif

using Input = VideoCodec::Input;
using Path = VideoCodec::Path;
using Pixels = std::vector<uint8_t>;

extern bool testCedarBaseline(const AVPacket &, const AVFrame &);

namespace
{
std::string fixture(const char *name)
{
    std::ifstream file(std::string(TEST_FIXTURES) + "/" + name, std::ios::binary);
    assert(file);
    return {std::istreambuf_iterator<char>(file), {}};
}

std::string changed(std::string jpeg)
{
    // Change luma quantization without changing the packet size.
    const auto pos = jpeg.find("\xff\xdb");
    assert(pos != std::string::npos && pos + 5 < jpeg.size());
    ++jpeg[pos+5];
    return jpeg;
}

void stream(const std::string &bytes)
{
    std::ofstream out("input.mjpeg", std::ios::binary);
    assert(out.write(bytes.data(), bytes.size()));
}

Pixels read(VideoCodec &codec, const std::string &expected, Path path)
{
    uint64_t us = UINT64_MAX;
    assert(codec.readFrame(&us) && us != UINT64_MAX && codec.path() == path);
    auto frame = codec.referenceFrame(true);
    assert(frame.packet && frame.params && frame.params->codec_id == AV_CODEC_ID_MJPEG);
    assert(codec.packetBytes() == expected.size());
    assert(!std::memcmp(frame.packet->data, expected.data(), expected.size()));
    Pixels pixels(PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE, 0x6d);
    assert(codec.convert(pixels.data(), PreviewBytes));
    for (size_t i = PreviewBytes; i < pixels.size(); ++i)
        assert(pixels[i] == 0x6d);
    return pixels;
}

void validate(const std::string &jpeg, int format)
{
    AVFrame f{};
    f.width = PreviewWidth;
    f.height = PreviewHeight;
    f.format = format;
    AVPacket packet{};
    assert(!av_new_packet(&packet, jpeg.size()));
    std::memcpy(packet.data, jpeg.data(), jpeg.size());
    assert(testCedarBaseline(packet, f));
    packet.flags = AV_PKT_FLAG_CORRUPT;
    assert(!testCedarBaseline(packet, f));
    packet.flags = 0;
    AVPacketSideData side{};
    packet.side_data = &side;
    packet.side_data_elems = 1;
    side.type = AV_PKT_DATA_PRFT;
    assert(testCedarBaseline(packet, f));
    side.type = AV_PKT_DATA_NEW_EXTRADATA;
    assert(!testCedarBaseline(packet, f));
    packet.side_data_elems = 0;
    packet.side_data = nullptr;
    ++f.width;
    assert(!testCedarBaseline(packet, f));
    --f.width;
    const int size = packet.size;
    for (int i = 0; i < size; ++i)
    {
        packet.size = i;
        assert(!testCedarBaseline(packet, f));
    }
    packet.size = 256*1024+1;
    assert(!testCedarBaseline(packet, f));
    packet.size = size;
    const auto sof = jpeg.find("\xff\xc0"), sos = jpeg.find("\xff\xda");
    const auto huffman = jpeg.find("\xff\xc4"), quant = jpeg.find("\xff\xdb");
    assert(sof < sos && huffman < sos && quant < sos);
    for (size_t i : {sof+1, sof+3, sof+4, sof+7, sof+11, sos+4, huffman+3, huffman+5,
                     quant+2, quant+4, sos+15})
    {
        const auto value = packet.data[i];
        packet.data[i] = 0xff;
        assert(!testCedarBaseline(packet, f));
        packet.data[i] = value;
    }
    assert(testCedarBaseline(packet, f));
    av_packet_unref(&packet);
}

void reuse(const std::string &a, const std::string &b)
{
    std::atomic<bool> stop{false};
    VideoCodec codec(stop);
    stream(a+a+b+b+a);
    assert(codec.open("input.mjpeg"));
    const auto first = read(codec, a, Path::Software);
    assert(first == read(codec, a, Path::Software));
    const auto second = read(codec, b, Path::Software);
    assert(first != second && a.size() == b.size());
    assert(codec.open("input.mjpeg", Input::Live));
    assert(read(codec, a, Path::Software) == first);
    const auto saved = codec.referenceFrame(true);
    assert(read(codec, a, Path::Reused) == first);
    assert(read(codec, b, Path::Software) == second);
    assert(read(codec, b, Path::Reused) == second);
    assert(read(codec, a, Path::Software) == first);
    assert(!codec.readFrame() && !codec.referenceFrame(false).packet);
    codec.closeInput();
    assert(!std::memcmp(saved.packet->data, a.data(), a.size()));
    assert(codec.open("input.mjpeg", Input::Live));
    assert(read(codec, a, Path::Software) == first);
    stop = true;
    assert(!codec.readFrame());
    assert(!codec.referenceFrame(false).packet);
    codec.closeInput();
#ifndef LITHERMAL_CEDAR_MJPEG
    stop = false;
    assert(codec.open("input.mjpeg", Input::Cedar));
    assert(read(codec, a, Path::Fallback) == first);
    assert(read(codec, a, Path::Reused) == first);
    assert(read(codec, b, Path::Fallback) == second);
#endif
    puts("PASS exact live reuse, fresh packet references, cancellation, reconnect and file isolation");
}
}

#ifdef LITHERMAL_CEDAR_MJPEG
namespace mock
{
enum Fault
{
    Good, MissingSymbol, NoMemory, FailedOpen, FailedCreate, FailedInit,
    ShortBuffer, SubmitError, NoProgress, MissingPicture, Software, BadPts, ErrorFrame,
    BadStride, BadCrop, Truncated, BadPlane, WrongColor, WrongPixels, ReleaseError
};
Fault fault = Good;
int opened, created, borrowed, submitted, plugins;
char head[256], ring[8192];
std::string expected;
std::vector<char> image;
VideoPicture picture{};
FbmBufInfo fbm{};
VideoDecoder decoder{};

void prepare(const std::string &jpeg)
{
    expected = jpeg;
    // A separate FFmpeg decode supplies deterministic simulated DMA planes.
    auto *codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
    AVCodecContext *context = avcodec_alloc_context3(codec);
    AVFrame *f = av_frame_alloc();
    AVPacket p{};
    assert(f && context && !avcodec_open2(context, codec, nullptr));
    assert(!av_new_packet(&p, jpeg.size()));
    std::memcpy(p.data, jpeg.data(), jpeg.size());
    assert(!avcodec_send_packet(context, &p) && !avcodec_receive_frame(context, f));
    const int w = f->width, h = f->height;
    const bool sub = f->format == AV_PIX_FMT_YUVJ420P;
    const int bytes = w*h, chroma = bytes/(sub ? 4 : 2);
    image.resize(bytes + 2*chroma);
    picture = {};
    picture.nRightOffset = picture.nWidth = picture.nLineStride = w;
    picture.nBottomOffset = picture.nHeight = h;
    picture.ePixelFormat = sub ? PIXEL_FORMAT_YV12 : PIXEL_FORMAT_YUV_PLANER_422;
    picture.nBufSize = image.size();
    picture.pData0 = image.data();
    picture.pData1 = image.data() + bytes;
    picture.pData2 = picture.pData1 + chroma;
    char *plane[] = {picture.pData0, sub ? picture.pData2 : picture.pData1,
                    sub ? picture.pData1 : picture.pData2};
    for (int i = 0; i < 3; ++i)
    {
        const int width = i ? w/2 : w, height = i && sub ? h/2 : h;
        for (int y = 0; y < height; ++y)
            std::memcpy(plane[i]+width*y, f->data[i]+f->linesize[i]*y, width);
    }
    av_packet_unref(&p);
    av_frame_free(&f);
    avcodec_free_context(&context);
}

void CedarPluginVDInit() { assert(++plugins == 1); }
ScMemOpsS *MemAdapterGetOpsS()
{
    static ScMemOpsS ops{};
    ops.open = [] { if (fault == FailedOpen) return -1; ++opened; return 0; };
    ops.close = [] { assert(!created && opened == 1); --opened; };
    ops.flush_cache = [](void *p, int n) { assert(p && n > 0); };
    return fault == NoMemory ? nullptr : &ops;
}

VideoDecoder *CreateVideoDecoder()
{
    if (fault == FailedCreate)
        return nullptr;
    assert(opened && !created);
    ++created;
    return &decoder;
}

void DestroyVideoDecoder(VideoDecoder *p)
{
    assert(p == &decoder && created == 1 && !borrowed);
    --created;
}

int InitializeVideoDecoder(VideoDecoder *, VideoStreamInfo *s, VConfig *c)
{
    assert(s->eCodecFormat == VIDEO_CODEC_FORMAT_MJPEG && s->bIsFramePackage);
    assert(c->memops && c->eOutputPixelFormat == picture.ePixelFormat);
    return fault == FailedInit ? -1 : 0;
}

int RequestVideoStreamBuffer(VideoDecoder *, int n, char **p, int *bytes,
                             char **rest, int *tail, int)
{
    assert(n == int(expected.size()) && n > int(sizeof(head)) && n < int(sizeof(ring)));
    *bytes = sizeof(head);
    *p = head;
    *rest = ring;
    *tail = fault == ShortBuffer ? n - *bytes - 1 : int(sizeof(ring));
    return 0;
}

int SubmitVideoStreamData(VideoDecoder *, VideoStreamDataInfo *s, int)
{
    assert(s->pData == head && s->bValid && s->bIsFirstPart && s->bIsLastPart);
    assert(s->nLength == int(expected.size()));
    assert(!std::memcmp(head, expected.data(), sizeof(head)));
    assert(!std::memcmp(ring, expected.data()+sizeof(head), expected.size()-sizeof(head)));
    picture.nPts = s->nPts;
    ++submitted;
    return fault == SubmitError ? -1 : 0;
}

int DecodeVideoStream(VideoDecoder *, int, int, int, int64_t)
{
    return fault == NoProgress ? VDECODE_RESULT_CONTINUE : VDECODE_RESULT_FRAME_DECODED;
}

FbmBufInfo *GetVideoFbmBufInfo(VideoDecoder *)
{
    fbm.bIsSoftDecoderFlag = fault == Software;
    return &fbm;
}

VideoPicture *RequestPicture(VideoDecoder *, int)
{
    switch (fault)
    {
    case MissingPicture: return nullptr;
    case BadPts: --picture.nPts; break;
    case ErrorFrame: picture.bFrameErrorFlag = 1; break;
    case BadStride: picture.nLineStride = INT32_MAX; break;
    case BadCrop: ++picture.nTopOffset; break;
    case Truncated: --picture.nBufSize; break;
    case BadPlane: picture.pData2 = nullptr; break;
    case WrongColor: picture.ePixelFormat = PIXEL_FORMAT_NV12; break;
    case WrongPixels: picture.pData0[0] ^= 0x7f; break;
    default: break;
    }
    ++borrowed;
    return &picture;
}

int ReturnPicture(VideoDecoder *, VideoPicture *p)
{
    assert(p == &picture && borrowed == 1);
    --borrowed;
    std::fill(image.begin(), image.end(), 0); // invalidate simulated DMA immediately
    return fault == ReleaseError ? -1 : 0;
}
}

void *cedarTestSymbol(const char *name)
{
    if (mock::fault == mock::MissingSymbol && !std::strcmp(name, "ReturnPicture"))
        return nullptr;
    if (!std::strcmp(name, "CedarPluginVDInit"))
        return reinterpret_cast<void *>(&mock::CedarPluginVDInit);
#define LOOKUP(fn) if (!std::strcmp(name, #fn)) \
    return reinterpret_cast<void *>(static_cast<decltype(&fn)>(&mock::fn))
    LOOKUP(MemAdapterGetOpsS);
    LOOKUP(CreateVideoDecoder);
    LOOKUP(DestroyVideoDecoder);
    LOOKUP(InitializeVideoDecoder);
    LOOKUP(RequestVideoStreamBuffer);
    LOOKUP(SubmitVideoStreamData);
    LOOKUP(DecodeVideoStream);
    LOOKUP(GetVideoFbmBufInfo);
    LOOKUP(RequestPicture);
    LOOKUP(ReturnPicture);
#undef LOOKUP
    assert(false);
    return nullptr;
}

void board(const std::string &a, const std::string &b)
{
    using namespace mock;
    std::atomic<bool> stop{false};
    VideoCodec codec(stop);
    stream(a+a+b+a);
    assert(codec.open("input.mjpeg"));
    const auto first = read(codec, a, Path::Software);
    assert(read(codec, a, Path::Software) == first);
    const auto second = read(codec, b, Path::Software);

    // These failures must close even a partially initialized backend.
    for (auto reason : {MissingSymbol, NoMemory, FailedOpen, FailedCreate, FailedInit, WrongPixels})
    {
        prepare(a);
        fault = reason;
        assert(codec.open("input.mjpeg", Input::Cedar));
        assert(read(codec, a, Path::Fallback) == first);
        assert(!created && !opened && !borrowed);
    }
    for (auto reason : {Good, ShortBuffer, SubmitError, NoProgress, MissingPicture, Software,
                        BadPts, ErrorFrame, BadStride, BadCrop, Truncated, BadPlane, WrongColor, ReleaseError})
    {
        fault = Good;
        prepare(a);
        assert(codec.open("input.mjpeg", Input::Cedar));
        assert(read(codec, a, Path::Cedar) == first);
        const int initial = submitted;
        assert(read(codec, a, Path::Reused) == first && submitted == initial);
        prepare(b);
        fault = reason;
        const auto path = reason == Good ? Path::Cedar : Path::Fallback;
        assert(read(codec, b, path) == second);
        assert(!borrowed && created == (reason == Good) && opened == created);
        const int after = submitted;
        prepare(a);
        fault = Good;
        assert(read(codec, a, path) == first && submitted == after + (reason == Good));
        codec.closeInput();
        assert(!created && !opened && !borrowed);
    }
    puts("PASS simulated Cedar probe, wrapped buffers, YUV parity, same-packet fallback and cleanup");
}
#endif

int main()
{
    av_log_set_level(AV_LOG_ERROR);
    char temp[] = "/tmp/lithermal-decode-XXXXXX";
    assert(mkdtemp(temp) && !chdir(temp));
    for (const auto *name : {"yuv420.jpg", "yuv422.jpg"})
    {
        const auto a = fixture(name), b = changed(a);
        validate(a, !std::strcmp(name, "yuv420.jpg") ? AV_PIX_FMT_YUVJ420P : AV_PIX_FMT_YUVJ422P);
        reuse(a, b);
#ifdef LITHERMAL_CEDAR_MJPEG
        board(a, b);
#endif
    }
    assert(!unlink("input.mjpeg") && !chdir("/") && !rmdir(temp));
}
