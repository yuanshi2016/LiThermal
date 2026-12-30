#include "thermalReview.h"
#include "systemTuning.h"
#include "utils/thermalFiles.h"
#include "my_main.h"
#include <new>
#include <system_error>

namespace thermal
{
PhotoPtr readPhoto(const char *directory, const GalleryCapture &source)
{
    const auto &raw = source.files[GalleryCapture::Raw];
    if (source.hasVideo() || !S_ISREG(raw.st_mode) || raw.st_size != RawBytes)
        return {};
    try
    {
        auto photo = std::make_shared<Photo>();
        photo->source = source;
        if (loadMap(directory, source, photo->data))
            return photo;
    }
    catch (const std::bad_alloc &)
    {
        // A valid JPEG is still viewable on a low-memory device.
    }
    return {};
}

void Review::present(lv_obj_t *canvas, const GalleryCapture &shown, PhotoPtr photo, bool referenceChanged)
{
    current = std::move(photo);
    hasRaw = shown.files[GalleryCapture::Raw].st_mode != 0;
    if (referenceChanged)
    {
        reference.reset();
        camera_notice("REFERENCE CHANGED");
    }
    if (!current)
        return;

    auto *hint = lv_label_create(canvas);
    lv_label_set_text(hint, "F3  RAW");
    lv_obj_set_style_bg_color(hint, lv_color_hex(0x0b1721), 0);
    lv_obj_set_style_bg_opa(hint, LV_OPA_80, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x9ff4dc), 0);
    lv_obj_set_style_pad_all(hint, 3, 0);
    lv_obj_set_style_radius(hint, 4, 0);
    lv_obj_align(hint, LV_ALIGN_TOP_RIGHT, -5, 5);
}

void Review::openPanel()
{
    panelOpenRegions(lv_layer_top(), current->data, current->source.id, regions,
                     reference ? &reference->data : nullptr, reference ? reference->source.id : -1);
    opened = true;
}

void Review::closePanel()
{
    if (opened)
    {
        regions = panelRegions();
        panelClose();
        opened = false;
    }
}

void Review::leave()
{
    closePanel();
    current.reset();
    hasRaw = false;
}

void Review::forget(int id)
{
    if (reference && reference->source.id == id)
        reference.reset();
}

bool Review::input(const char *directory, int direction, bool enter, bool back, bool menu)
{
    if (!opened)
    {
        if (!menu || back)
            return false;
        if (current)
            openPanel();
        else
            camera_notice(hasRaw ? "RAW UNAVAILABLE" : "NO RAW DATA");
        return true;
    }
    // F3 also closes the panel while editing. Revert uncommitted coordinates
    // just as F2 does, so the next photo never inherits a tentative selection.
    const Action action = panelInput(direction, enter, back || menu);
    if (menu && !back)
    {
        closePanel();
        return true;
    }
    switch (action)
    {
    case Action::SetReference:
    case Action::ClearReference:
        closePanel();
        reference = action == Action::SetReference ? current : nullptr;
        openPanel();
        break;
    case Action::Export:
        save(directory);
        break;
    case Action::Close:
        closePanel();
        break;
    case Action::None:
        break;
    }
    return true;
}

void Review::save(const char *directory)
{
    if (exporting())
    {
        camera_notice("CSV BUSY");
        return;
    }

    // Only an explicit same-view confirmation enables pointwise differences.
    // The UI may move the rectangle, close the panel or replace its reference
    // while this immutable snapshot is being saved.
    const auto roi = panelRegion();
    const auto shift = panelShift();
    auto image = current;
    auto base = panelComparing() ? reference : nullptr;
    savedFile.clear();
    finished = false;
    timer = lv_timer_create([](lv_timer_t *t) {
        auto *self = static_cast<Review *>(t->user_data);
        if (self->finished && !global_poweroff_request)
            self->finish(true);
    }, 50, this);
    if (!timer)
    {
        reportError();
        return;
    }
    try
    {
        writer = std::thread([this, path = std::string(directory), image, roi, base, shift] {
            tuneBackgroundThread();
            try
            {
                if (!exportCsv(path.c_str(), image->source, image->data, roi,
                               base ? &base->source : nullptr, base ? &base->data : nullptr,
                               savedFile, shift.x, shift.y))
                    savedFile.clear();
            }
            catch (const std::bad_alloc &)
            {
                savedFile.clear();
            }
            finished = true;
        });
        camera_notice("SAVING CSV");
    }
    catch (const std::exception &)
    {
        lv_timer_del(timer);
        timer = nullptr;
        reportError();
    }
}

void Review::reportError()
{
    failed = true;
    errorAt = lv_tick_get();
    camera_save_error("CSV ERROR");
}

bool Review::finish(bool notify)
{
    if (!exporting())
        return true;
    writer.join();
    lv_timer_del(timer);
    timer = nullptr;
    const bool ok = !savedFile.empty();
    if (ok)
        failed = false;
    if (notify)
    {
        if (ok)
            camera_notice(("CSV SAVED\n" + savedFile.substr(savedFile.find_last_of('/') + 1)).c_str());
        else
            reportError();
    }
    return ok;
}

bool Review::stop()
{
    leave();
    reference.reset();
    // If the completion timer ran just before the power key, the display
    // may not have refreshed yet. Retain the error for its notice lifetime.
    const bool ok = finish(false) && !(failed && lv_tick_elaps(errorAt) < 2000);
    failed = false;
    return ok;
}
}
