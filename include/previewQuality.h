#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>

// Local rendering only. Zero in every field preserves the legacy preview.
struct PreviewQuality
{
    unsigned scale = 0, spatial = 0, temporal = 0, sharpness = 0, localContrast = 0, superResolution = 0;

    unsigned pack() const;
    static PreviewQuality unpack(unsigned code);
};

enum class PreviewFusion { Off, Skipped, Rejected, Merged };

// Keep processing off the critical path after an expensive attempt. The
// decoder timestamps this independently of the optional diagnostic counters.
struct PreviewBudget
{
    uint64_t retryMs = 0;
    unsigned view = 0;
    bool allow(uint64_t ms, unsigned epoch)
    {
        if (view != epoch)
        {
            view = epoch;
            retryMs = 0;
        }
        return ms >= retryMs;
    }
    void account(uint64_t ms, uint64_t elapsedUs, PreviewFusion state)
    {
        // Half of the 40 ms nominal frame period for the entire conversion.
        if (elapsedUs >= 20000 && (state == PreviewFusion::Merged || state == PreviewFusion::Rejected))
            retryMs = ms + 1500;
    }
};

struct AVFrame;
struct SwsContext;

// One instance per decoder. No filter has access to recording packets,
// capture buffers, temperature readings or a previously delivered UI slot.
class PreviewFilter
{
public:
    PreviewFilter();
    ~PreviewFilter();
    PreviewFilter(const PreviewFilter &) = delete;
    PreviewFilter &operator=(const PreviewFilter &) = delete;

    void reset();
    bool convert(const AVFrame &frame, uint8_t *pixels, std::size_t capacity,
                 unsigned code, uint64_t frameMs, unsigned epoch, bool allowFusion);
    PreviewFusion fusion() const { return result; }

private:
    struct Work;
    std::unique_ptr<Work> work;
    SwsContext *scale = nullptr;
    PreviewFusion result = PreviewFusion::Off;
};
