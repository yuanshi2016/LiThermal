#pragma once
#include "thermalMap.h"
#include "utils/filenameAllocator.h"
#include <atomic>
#include <lvgl.h>
#include <memory>
#include <string>
#include <thread>

namespace thermal
{
struct Photo
{
    GalleryCapture source;
    Map data;
};

// Passed across the decoder/UI/export boundaries without copying the matrix.
using PhotoPtr = std::shared_ptr<const Photo>;
PhotoPtr readPhoto(const char *directory, const GalleryCapture &source);

// Owned by the LVGL thread. The reference and selected rectangle survive
// closing the gallery so the second photo can be taken after setting a baseline.
class Review
{
public:
    void present(lv_obj_t *canvas, const GalleryCapture &shown, PhotoPtr photo, bool referenceChanged);
    void leave();
    bool input(const char *directory, int direction, bool enter, bool back, bool menu);
    void forget(int id);
    bool stop();

    PhotoPtr baseline() const { return reference; }
    bool visible() const { return opened; }
    bool exporting() const { return writer.joinable(); }

private:
    void openPanel();
    void closePanel();
    void save(const char *directory);
    bool finish(bool notify);
    void reportError();

    Rect region{64, 48, 32, 24};
    PhotoPtr current, reference;
    bool opened = false, hasRaw = false, failed = false;
    uint32_t errorAt = 0;
    lv_timer_t *timer = nullptr;
    std::thread writer;
    std::atomic<bool> finished{false};
    std::string savedFile;
};
}
