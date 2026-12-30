#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace usb
{
// One converter per USB worker. Input is one bounded MJPEG packet or a
// packed 320x240 BGRA frame. A missing source (nullptr, 0) always gives
// opaque black, including when the host requests positive brightness.
class Frames
{
public:
    Frames();
    ~Frames();
    Frames(const Frames &) = delete;
    Frames &operator=(const Frames &) = delete;
    // Brightness is in [-64, 64]. Failure clears output.
    bool render(const uint8_t *data, size_t bytes, bool jpegSource, bool jpegTarget,
                int brightness, std::vector<uint8_t> &output);

private:
    struct Decoder;
    std::unique_ptr<Decoder> decoder;
    std::vector<uint8_t> pixels, blackJpeg;
};
}
