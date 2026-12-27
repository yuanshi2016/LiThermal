#include "my_main.h"
#include <algorithm>
#include <cstring>

extern "C" const lv_img_dsc_t crosshairs;
lv_obj_t *crosshairs_max_obj, *crosshairs_min_obj;
lv_obj_t *crosshairs_max, *crosshairs_min;
lv_obj_t *crosshairs_label_max, *crosshairs_label_min;

namespace {
struct Box
{
    int x, y, w, h;
    bool overlaps(const Box &other) const
    {
        return other.w && x < other.x + other.w && other.x < x + w &&
               y < other.y + other.h && other.y < y + h;
    }
};

Box placeMarker(lv_obj_t *image, float x, float y)
{
    const int width = crosshairs.header.w, height = crosshairs.header.h;
    // Keep the crosshair centred on the measured pixel, including at the edges.
    const int left = lroundf(x * (PreviewWidth - 1)) - width / 2;
    const int top = lroundf(y * (PreviewHeight - 1)) - height / 2;
    lv_obj_set_pos(image, left, top);
    return {left, top, width, height};
}

Box placeLabel(lv_obj_t *label, float value, const Box &marker,
               const Box &otherMarker, const Box &otherLabel)
{
    char text[16];
    snprintf(text, sizeof(text), "%.1f", value);
    if (std::strcmp(text, lv_label_get_text(label)) != 0)
        lv_label_set_text(label, text);

    const int w = lv_obj_get_self_width(label), h = lv_obj_get_self_height(label);
    const int y = std::max(0, std::min(PreviewHeight - h, marker.y + marker.h / 2 - h / 2));
    constexpr int gap = 2;
    Box best{};
    int distance = PreviewHeight + 1;
    // Prefer either side at the measured height. At a shared corner, stack
    // the two labels just above/below one another, clear of both markers.
    for (int left : {marker.x + marker.w + gap, marker.x - gap - w})
    {
        if (left < 0 || left + w > PreviewWidth)
            continue;
        for (int top : {y, otherMarker.y - gap - h, otherMarker.y + otherMarker.h + gap,
                        otherLabel.y - gap - h, otherLabel.y + otherLabel.h + gap})
        {
            const Box candidate{left, top, w, h};
            if (top < 0 || top + h > PreviewHeight || candidate.overlaps(otherMarker) ||
                candidate.overlaps(otherLabel) || std::abs(top - y) >= distance)
                continue;
            best = candidate;
            distance = std::abs(top - y);
        }
    }
    lv_obj_set_pos(label, best.x, best.y);
    return best;
}

bool setVisible(lv_obj_t *obj, bool visible)
{
    if (visible == !lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN))
        return false;
    if (visible)
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    return true;
}

void createMarker(lv_obj_t *&layer, lv_obj_t *&image, lv_obj_t *&label)
{
    layer = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(layer);
    lv_obj_set_size(layer, PreviewWidth, PreviewHeight);
    lv_obj_center(layer);
    lv_obj_clear_flag(layer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(layer, LV_OBJ_FLAG_HIDDEN);
    image = lv_img_create(layer);
    lv_img_set_src(image, &crosshairs);
    label = lv_label_create(layer);
    lv_obj_set_style_pad_all(label, 0, 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_style_bg_color(label, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(label, LV_OPA_70, 0);
    lv_obj_set_style_radius(label, 3, 0);
}
}

void ui_crosshairs_updatePos()
{
    static uint32_t sequence, session;
    if (!crosshairs_max_obj || !crosshairs_min_obj)
        return;
    const bool live = !globalSettings.use4117Cursors &&
                      uiTemperature.state == TemperatureState::Valid &&
                      (current_mode == MODE_MAINPAGE || current_mode == MODE_CAMERA_SETTINGS);
    const bool high = live && globalSettings.enableMaxValueDisplay;
    const bool low = live && globalSettings.enableMinValueDisplay;
    const bool highChanged = setVisible(crosshairs_max_obj, high);
    const bool lowChanged = setVisible(crosshairs_min_obj, low);
    const bool sameSample = sequence == uiTemperature.sequence && session == uiTemperature.session;
    if ((!high && !low) || (!highChanged && !lowChanged && sameSample))
        return;
    sequence = uiTemperature.sequence;
    session = uiTemperature.session;

    const auto &v = uiTemperature.value;
    Box highMarker{}, lowMarker{}, highLabel{};
    if (high)
        highMarker = placeMarker(crosshairs_max, v.MaxTemperaturePoint.positionX,
                                 v.MaxTemperaturePoint.positionY);
    if (low)
        lowMarker = placeMarker(crosshairs_min, v.MinTemperaturePoint.positionX,
                                v.MinTemperaturePoint.positionY);
    if (high)
        highLabel = placeLabel(crosshairs_label_max, v.maxTemperature, highMarker, lowMarker, {});
    if (low)
        placeLabel(crosshairs_label_min, v.minTemperature, lowMarker, highMarker, highLabel);
}

void ui_crosshairs_updateVisibility()
{
    ui_crosshairs_updatePos();
}

void ui_crosshairs_create()
{
    createMarker(crosshairs_max_obj, crosshairs_max, crosshairs_label_max);
    createMarker(crosshairs_min_obj, crosshairs_min, crosshairs_label_min);
}
