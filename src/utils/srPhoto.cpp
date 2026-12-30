#include "utils/srPhoto.h"
#include "utils/recordingTimeline.h"
#include "thermalMap.h"
#include <cerrno>
#include <cstring>
#include <unistd.h>

namespace
{
// SOI, private APP15, length, signature and three big-endian CRC32s.
// The payload after APP15 is the complete encoded image after its SOI.
constexpr uint8_t prefix[] = {0xff,0xd8, 0xff,0xef, 0,18, 'L','T','S','1'};
constexpr size_t headerSize = sizeof(prefix) + 12;
constexpr size_t limit = 512 * 1024;
uint32_t readWord(const uint8_t *s)
{
    return (uint32_t(s[0]) << 24) | (uint32_t(s[1]) << 16) | (uint32_t(s[2]) << 8) | s[3];
}

uint32_t checksum(const std::string &part)
{
    return timeline::checksum(reinterpret_cast<const uint8_t *>(part.data()), part.size());
}
}

bool tagSuperPhoto(std::vector<uint8_t> &jpeg, const std::string &raw, const std::string &cover)
{
    if (jpeg.size() < 4 || jpeg.size() > limit - headerSize || jpeg[0] != 0xff || jpeg[1] != 0xd8 ||
        raw.size() != thermal::RawBytes || cover.empty() || cover.size() > 2 * 1024 * 1024)
        return false;
    uint8_t header[headerSize];
    std::memcpy(header, prefix, sizeof(prefix));
    auto cursor = header + sizeof(prefix);
    for (uint32_t word : {checksum(raw), checksum(cover), timeline::checksum(jpeg.data() + 2, jpeg.size() - 2)})
        for (int bit = 24; bit >= 0; bit -= 8)
            *cursor++ = uint8_t(word >> bit);
    jpeg.insert(jpeg.begin() + 2, header + 2, header + sizeof(header));
    return true;
}

int verifiedSuperPhoto(const char *directory, const GalleryCapture &shown)
{
    const auto &extra = shown.files[GalleryCapture::SuperPhoto];
    const auto &cover = shown.files[GalleryCapture::Cover];
    if (!S_ISREG(extra.st_mode) || extra.st_size <= int64_t(headerSize) || extra.st_size > int64_t(limit) ||
        cover.st_size <= 0 || cover.st_size > 2 * 1024 * 1024 ||
        shown.files[GalleryCapture::Raw].st_size != thermal::RawBytes)
        return -1;
    const int fd = openGallerySuperPhoto(directory, shown);
    if (fd < 0)
        return -1;
    uint8_t header[headerSize];
    GalleryCapture readBack;
    const int source = openGalleryMedia(directory, shown.id, false, readBack);
    const int raw = openGalleryRaw(directory, shown);
    bool good = source >= 0 && raw >= 0 && readBack.sameGroup(shown) &&
        pread(fd, header, sizeof(header), 0) == ssize_t(sizeof(header)) &&
        !std::memcmp(header, prefix, sizeof(prefix)) &&
        timeline::verifyChecksum(raw, thermal::RawBytes, readWord(header + 10)) &&
        timeline::verifyChecksum(source, cover.st_size, readWord(header + 14)) &&
        timeline::verifyChecksum(fd, extra.st_size, readWord(header + 18), headerSize);
    if (source >= 0)
        close(source);
    if (raw >= 0)
        close(raw);
    // Check the group after the potentially slow readback, including in-place changes.
    if (good)
    {
        const int again = openGallerySuperPhoto(directory, shown);
        if (again >= 0)
        {
            close(again);
            return fd;
        }
    }
    close(fd);
    return -1;
}
