#include "cameraUtils.h"
#include "thermalSR.h"
#include "utils/srPhoto.h"
#include "utils/tiny_jpeg.h"
#include <algorithm>
#include <iterator>
#include <unistd.h>

PhotoDetail CameraUtils::enhance(const PhotoReceipt &receipt, const std::string (&parts)[3],
                                 const std::atomic<bool> &enabled, uint64_t started)
{
    struct Burst { thermal::Map frames[4]; };
    std::unique_ptr<Burst> burst(new Burst);
    if (!thermal::decode(parts[2].data(), parts[2].size(), burst->frames[0]))
        return PhotoDetail::Invalid;
    const uint64_t deadline = started + 1600;
    for (int i = 1; i < 4; ++i)
    {
        // Space request starts by at least one nominal frame interval.
        const uint64_t due = started + 40;
        while (enabled && monotonicMs() < due)
            usleep(4000);
        started = monotonicMs();
        if (!enabled || started >= deadline)
            return PhotoDetail::Unavailable;
        std::string extra[3];
        if (!getPhoto(extra, std::min<uint64_t>(500, deadline - started), &enabled) ||
            monotonicMs() >= deadline)
            return PhotoDetail::Unavailable;
        if (!thermal::decode(extra[2].data(), extra[2].size(), burst->frames[i]))
            return PhotoDetail::Invalid;
    }

    std::unique_ptr<thermal::SrMap> image(new thermal::SrMap);
    switch (thermal::reconstruct(burst->frames, *image))
    {
    case thermal::SrStatus::Invalid: return PhotoDetail::Invalid;
    case thermal::SrStatus::Motion: return PhotoDetail::Motion;
    case thermal::SrStatus::LowDetail: return PhotoDetail::LowDetail;
    case thermal::SrStatus::NoShift: return PhotoDetail::NoShift;
    case thermal::SrStatus::Success: break;
    }
    if (!enabled)
        return PhotoDetail::Unavailable;
    burst.reset();
    // Include new subpixel peaks in the white-hot rendering. Only the
    // original RAW plane is used for measurements.
    const auto range = std::minmax_element(std::begin(image->values), std::end(image->values));
    const float low = *range.first, high = *range.second;
    if (high <= low)
        return PhotoDetail::LowDetail;
    std::vector<uint8_t> pixels(thermal::SrWidth * thermal::SrHeight * 3);
    auto dest = pixels.data();
    const float gain = 255.f / (high - low);
    for (float value : image->values)
    {
        const float level = (value - low) * gain;
        const auto gray = uint8_t(std::max(0.f, std::min(255.f, level + 0.5f)));
        dest[0] = dest[1] = dest[2] = gray;
        dest += 3;
    }
    image.reset();
    std::vector<uint8_t> jpeg;
    const auto append = [](void *ctx, void *p, int n) {
        auto &dst = *static_cast<std::vector<uint8_t> *>(ctx);
        const auto *src = static_cast<uint8_t *>(p);
        dst.insert(dst.end(), src, src + n);
    };
    if (!tje_encode_with_func(append, &jpeg, 3, thermal::SrWidth, thermal::SrHeight, 3, pixels.data()) ||
        !tagSuperPhoto(jpeg, parts[2], parts[1]) || !enabled)
        return PhotoDetail::Unavailable;
    return appendSuperPhoto(receipt, jpeg.data(), jpeg.size()) ? PhotoDetail::Enhanced : PhotoDetail::WriteFailed;
}
