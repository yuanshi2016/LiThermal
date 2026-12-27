#include "thermalPanel.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace thermal
{
namespace
{
constexpr int MapX = 10, MapY = 34;
constexpr int RampWidth = 60, SharedWidth = 170, RampHeight = 5;
constexpr int ThumbW = 144, ThumbH = 108, ThumbY = 32;
constexpr Rect Full{0, 0, Width, Height};
constexpr Rect Default{(Width - 32) / 2, (Height - 24) / 2, 32, 24};
constexpr unsigned Ink = 0x0c121c, Surface = 0x1b2838, Light = 0xf1f5fa;
constexpr unsigned Muted = 0xa4b3c6, Accent = 0x50e2c4, Warm = 0xffad63, Cool = 0x7fcaff;

enum Item { X, Y, W, H, SetRef, Compare, Csv, Clear, Count };
enum class Mode { Browse, Edit, Confirm };

struct Panel
{
    const Map *current, *baseline;
    int id, baselineId;
    Rect region, saved;
    Item focus;
    Mode mode;
    bool comparing;
    lv_obj_t *root, *box, *hotspot, *back;
    lv_obj_t *mean, *maximum, *minimum, *point, *refTitle, *refValue;
    lv_obj_t *controls, *prompt, *outlines[2], *buttons[Count], *captions[Count];
};
Panel panel{};

// One native-size, row-major sensor image. The selection and hotspot are
// separate objects so adjusting a coordinate never recolors the heatmap.
lv_color_t pixels[Width * Height], palette[256];
lv_color_t ramp[RampWidth * RampHeight], sharedRamp[SharedWidth * RampHeight];

// Indexed canvases keep both static comparison thumbnails under 34 KiB.
struct Thumbnail
{
    lv_color32_t colors[256];
    uint8_t indices[ThumbW * ThumbH];
};
static_assert(sizeof(Thumbnail) == LV_CANVAS_BUF_SIZE_INDEXED_8BIT(ThumbW, ThumbH), "LVGL palette layout");
Thumbnail thumbnails[2];

lv_obj_t *block(lv_obj_t *parent, int x, int y, int w, int h, unsigned color, int radius = 0)
{
    auto *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    return obj;
}

lv_obj_t *label(lv_obj_t *parent, int x, int y, const char *text, unsigned color,
                const lv_font_t *font = &lv_font_montserrat_12)
{
    auto *obj = lv_label_create(parent);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_label_set_text(obj, text);
    lv_obj_set_pos(obj, x, y);
    return obj;
}

template<typename... Args>
void format(lv_obj_t *obj, const char *pattern, Args... args)
{
    char buffer[40];
    std::snprintf(buffer, sizeof(buffer), pattern, args...);
    lv_label_set_text(obj, buffer);
}

void canvas(lv_obj_t *parent, int x, int y, int width, int height, void *buffer,
            lv_img_cf_t format = LV_IMG_CF_TRUE_COLOR)
{
    auto *obj = lv_canvas_create(parent);
    lv_canvas_set_buffer(obj, buffer, width, height, format);
    lv_obj_set_pos(obj, x, y);
}

uint8_t colorIndex(double value, double low, double high)
{
    return high == low ? 128 : uint8_t((value - low) * 255 / (high - low) + 0.5);
}

void legend(lv_obj_t *parent, int y, int width, lv_color_t *buffer, double low, double high)
{
    const int side = width == RampWidth ? Width : 300;
    for (int i = 0; i < width * RampHeight; ++i)
        buffer[i] = palette[(i % width) * 255 / (width - 1)];
    canvas(parent, MapX + (side - width) / 2, y + 5, width, RampHeight, buffer);
    const char *units = width == RampWidth ? "%.1f" : "%.1f°C";
    format(label(parent, MapX, y, "", Muted), units, low);
    auto *right = label(parent, 0, 0, "", Muted);
    format(right, units, high);
    lv_obj_align(right, LV_ALIGN_TOP_RIGHT, MapX + side - 320, y);
}

void heatmap(const Stats &range)
{
    constexpr unsigned colors[] = {0x131533, 0x373790, 0x812b9c, 0xca3171,
                                   0xf25a39, 0xfe9d33, 0xffdf6b, 0xfffadd};
    constexpr int steps = sizeof(colors) / sizeof(colors[0]) - 1;
    for (int i = 0; i < 256; ++i)
    {
        const int segment = std::min(steps - 1, i * steps / 255);
        palette[i] = lv_color_mix(lv_color_hex(colors[segment + 1]), lv_color_hex(colors[segment]),
                                  i * steps - segment * 255);
    }
    for (int i = 0; i < Width * Height; ++i)
        pixels[i] = palette[colorIndex(panel.current->values[i], range.min, range.max)];
    canvas(panel.root, MapX, MapY, Width, Height, pixels);
    legend(panel.root, 157, RampWidth, ramp, range.min, range.max);
}

lv_obj_t *marker(lv_obj_t *parent, int radius = 0)
{
    auto *obj = block(parent, 0, 0, 5, 5, Ink, radius);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(obj, 1, 0);
    lv_obj_set_style_border_color(obj, lv_color_white(), 0);
    lv_obj_set_style_outline_color(obj, lv_color_hex(Ink), 0);
    // LVGL 8 draws an outline with zero padding over the outer border pixel.
    lv_obj_set_style_outline_pad(obj, 1, 0);
    lv_obj_set_style_outline_width(obj, 1, 0);
    return obj;
}

lv_obj_t *metric(int y, const char *name, unsigned color)
{
    label(panel.root, 185, y + 2, name, color);
    auto *value = label(panel.root, 0, 0, "", Light, &lv_font_montserrat_16);
    lv_obj_align(value, LV_ALIGN_TOP_RIGHT, -10, y);
    return value;
}

void statistics()
{
    const Rect r = panel.region;
    Stats local{};
    if (!measure(*panel.current, r, local))
        return; // The whole plane and the initial rectangle were checked on open.
    // Put the border outside the measured cells, even at 1 x 1 and at corners.
    lv_obj_set_pos(panel.box, MapX + r.x - 1, MapY + r.y - 1);
    lv_obj_set_size(panel.box, r.w + 2, r.h + 2);
    lv_obj_set_pos(panel.hotspot, MapX + local.maxX - 2, MapY + local.maxY - 2);
    if (r.w < 6 || r.h < 6 || local.min == local.max)
        lv_obj_add_flag(panel.hotspot, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_clear_flag(panel.hotspot, LV_OBJ_FLAG_HIDDEN);
    format(panel.mean, "%.1f°C", local.mean);
    format(panel.maximum, "%.1f°C", local.max);
    format(panel.minimum, "%.1f°C", local.min);
    format(panel.point, "%d, %d", local.maxX, local.maxY);
    const int values[] = {r.x, r.y, r.w, r.h};
    for (int i = X; i <= H; ++i)
        format(panel.captions[i], "%c  %d", "XYWH"[i], values[i]);

    Stats reference{};
    if (panel.comparing && measure(*panel.baseline, r, reference))
    {
        format(panel.refTitle, "AVG vs #%05d", panel.baselineId);
        const double delta = local.mean - reference.mean;
        format(panel.refValue, "%+.1f°C", std::abs(delta) < 0.05 ? 0.0 : delta);
        lv_obj_set_style_text_color(panel.refValue, lv_color_hex(std::abs(delta) < 0.05 ? Light :
                                    delta < 0 ? Cool : Warm), 0);
    }
    else
    {
        panel.comparing = false;
        if (panel.baseline)
            format(panel.refTitle, "REF #%05d", panel.baselineId);
        else
            format(panel.refTitle, "ROI   %d px", r.w * r.h);
        lv_label_set_text(panel.refValue, !panel.baseline ? "No reference" :
                          panel.id == panel.baselineId ? "This photo" : "Check view");
        lv_obj_set_style_text_color(panel.refValue, lv_color_hex(Light), 0);
    }
}

bool available(Item item)
{
    if (item == SetRef)
        return !panel.baseline || panel.id != panel.baselineId;
    if (item == Compare)
        return panel.baseline && panel.id != panel.baselineId;
    if (item == Clear)
        return panel.baseline;
    return true;
}

void controls()
{
    const bool edit = panel.mode == Mode::Edit;
    const bool confirm = panel.mode == Mode::Confirm;
    lv_label_set_text(panel.back, edit ? "F2  Undo" : confirm ? "F2  Cancel" : "F2  Back");
    lv_obj_set_style_border_color(panel.box, lv_color_hex(edit ? Accent : Light), 0);
    lv_obj_add_flag(confirm ? panel.controls : panel.prompt, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(confirm ? panel.prompt : panel.controls, LV_OBJ_FLAG_HIDDEN);
    if (confirm)
    {
        const Rect r = panel.region;
        const int x = r.x * ThumbW / Width, y = r.y * ThumbH / Height;
        const int endX = ((r.x + r.w) * ThumbW + Width - 1) / Width;
        const int endY = ((r.y + r.h) * ThumbH + Height - 1) / Height;
        for (int i = 0; i < 2; ++i)
        {
            lv_obj_set_pos(panel.outlines[i], 10 + 156 * i + x - 1, ThumbY + y - 1);
            lv_obj_set_size(panel.outlines[i], endX - x + 2, endY - y + 2);
        }
        return;
    }
    lv_label_set_text(panel.captions[Compare], panel.comparing ? "End diff" : "Compare");
    for (int i = 0; i < Count; ++i)
    {
        const bool focused = panel.focus == i;
        const bool active = focused && edit;
        const unsigned bg = active ? Accent : focused ? 0x163a3a : Surface;
        const unsigned fg = active ? Ink : focused ? Accent :
                            available(Item(i)) ? Light : 0x728194;
        lv_obj_set_style_bg_color(panel.buttons[i], lv_color_hex(bg), 0);
        lv_obj_set_style_border_width(panel.buttons[i], focused ? 1 : 0, 0);
        lv_obj_set_style_text_color(panel.captions[i], lv_color_hex(fg), 0);
    }
}

void createControls()
{
    panel.controls = block(panel.root, 10, 178, 300, 56, Ink);
    const char *names[] = {"", "", "", "", "Set ref", "Compare", LV_SYMBOL_SAVE "  CSV", "Clear ref"};
    for (int i = 0; i < Count; ++i)
    {
        auto *button = block(panel.controls, (i % 4) * 76, (i / 4) * 30, 72, 26, Surface, 5);
        lv_obj_set_style_border_color(button, lv_color_hex(Accent), 0);
        panel.buttons[i] = button;
        panel.captions[i] = label(button, 0, 0, names[i], Light,
                                  i <= H ? &lv_font_montserrat_14 : &lv_font_montserrat_12);
        lv_obj_center(panel.captions[i]);
    }
}

void createConfirmation(const Stats &range, const Stats &reference)
{
    panel.prompt = block(panel.root, 0, 0, 320, 240, Ink);
    if (!available(Compare))
        return;
    const double low = std::min(range.min, reference.min);
    const double high = std::max(range.max, reference.max);
    for (int i = 0; i < 2; ++i)
    {
        const Map &source = i ? *panel.baseline : *panel.current;
        auto &image = thumbnails[i];
        for (int j = 0; j < 256; ++j)
            image.colors[j].full = lv_color_to32(palette[j]);
        for (int y = 0; y < ThumbH; ++y)
            for (int x = 0; x < ThumbW; ++x)
            {
                const int sx = (2 * x + 1) * Width / (2 * ThumbW);
                const int sy = (2 * y + 1) * Height / (2 * ThumbH);
                image.indices[y * ThumbW + x] = colorIndex(source.values[sy * Width + sx], low, high);
            }
        const int left = 10 + 156 * i;
        auto *title = label(panel.prompt, left, 7, "", i ? Muted : Accent, &lv_font_montserrat_14);
        format(title, i ? "Ref #%05d" : "Current #%05d", i ? panel.baselineId : panel.id);
        canvas(panel.prompt, left, ThumbY, ThumbW, ThumbH, &image, LV_IMG_CF_INDEXED_8BIT);
        panel.outlines[i] = marker(panel.prompt);
    }
    legend(panel.prompt, 149, SharedWidth, sharedRamp, low, high);
    auto *card = block(panel.prompt, 10, 178, 300, 56, 0x163a3a, 6);
    auto *question = label(card, 0, 0, "", Light, &lv_font_montserrat_16);
    format(question, "Same view as #%05d?", panel.baselineId);
    lv_obj_align(question, LV_ALIGN_TOP_MID, 0, 6);
    lv_obj_align(label(card, 0, 0, "Press to compare   /   F2 to cancel", Accent),
                 LV_ALIGN_TOP_MID, 0, 31);
}

void adjust(int step)
{
    Rect &r = panel.region;
    int *values[] = {&r.x, &r.y, &r.w, &r.h};
    const int limits[] = {Width - r.w, Height - r.h, Width - r.x, Height - r.y};
    int &value = *values[panel.focus];
    const int next = std::min(limits[panel.focus], std::max(panel.focus <= Y ? 0 : 1, value + step));
    if (next != value)
    {
        value = next;
        statistics();
    }
}
}

void panelOpen(lv_obj_t *parent, const Map &current, int id, Rect initial,
               const Map *baseline, int baselineId)
{
    panelClose();
    panel = {};
    panel.root = block(parent, 0, 0, 320, 240, Ink);
    lv_obj_add_event_cb(panel.root, [](lv_event_t *) {
        panel.root = nullptr;
        panel.current = panel.baseline = nullptr;
        panel.comparing = false;
    }, LV_EVENT_DELETE, nullptr);
    panel.id = id;
    panel.baselineId = baselineId;
    panel.region = initial;
    Stats range{}, checked{};
    if (!measure(current, Full, range))
    {
        lv_obj_center(label(panel.root, 0, 0, "RAW DATA ERROR", Warm, &lv_font_montserrat_16));
        return;
    }
    if (!measure(current, initial, checked))
        panel.region = Default;
    panel.current = &current;
    if (baseline && measure(*baseline, Full, checked))
        panel.baseline = baseline;

    label(panel.root, 10, 5, "RAW", Accent, &lv_font_montserrat_14);
    format(label(panel.root, 52, 5, "", Light, &lv_font_montserrat_14), "#%05d", id);
    label(panel.root, 129, 6, "160 x 120", Muted);
    panel.back = label(panel.root, 0, 0, "", Muted);
    lv_obj_align(panel.back, LV_ALIGN_TOP_RIGHT, -10, 6);
    block(panel.root, 0, 26, 320, 1, Surface);
    heatmap(range);
    panel.box = marker(panel.root);
    panel.hotspot = marker(panel.root, LV_RADIUS_CIRCLE);
    panel.mean = metric(32, "AVG", Accent);
    panel.maximum = metric(54, "MAX", Warm);
    panel.minimum = metric(76, "MIN", Cool);
    panel.point = metric(98, "HOT", Muted);
    auto *reference = block(panel.root, 181, 122, 129, 49, Surface, 5);
    panel.refTitle = label(reference, 7, 5, "", Muted);
    panel.refValue = label(reference, 7, 24, "", Light, &lv_font_montserrat_14);
    createControls();
    createConfirmation(range, checked);
    statistics();
    controls();
}

void panelClose()
{
    if (panel.root)
        lv_obj_del(panel.root);
}

Rect panelRegion() { return panel.region; }
bool panelComparing() { return panel.comparing; }

Action panelInput(int direction, bool enter, bool back)
{
    if (!panel.root || (!direction && !enter && !back))
        return Action::None;
    if (!panel.current)
        return back ? Action::Close : Action::None;
    const int step = (direction > 0) - (direction < 0);
    if (back)
    {
        if (panel.mode == Mode::Browse)
            return Action::Close;
        if (panel.mode == Mode::Edit)
        {
            panel.region = panel.saved;
            statistics();
        }
        panel.mode = Mode::Browse;
    }
    else if (panel.mode == Mode::Edit)
    {
        if (!enter)
        {
            adjust(std::max(-8, std::min(8, direction)));
            return Action::None;
        }
        panel.mode = Mode::Browse;
    }
    else if (panel.mode == Mode::Confirm)
    {
        // A turn or Back dismisses the prompt. Only a distinct press opts in.
        panel.comparing = enter && !direction;
        panel.mode = Mode::Browse;
        statistics();
    }
    else if (direction)
    {
        do
            panel.focus = Item((panel.focus + step + Count) % Count);
        while (!available(panel.focus));
    }
    else if (panel.focus <= H)
    {
        panel.saved = panel.region;
        panel.mode = Mode::Edit;
    }
    else if (panel.focus == Compare)
    {
        if (panel.comparing)
        {
            panel.comparing = false;
            statistics();
        }
        else
            panel.mode = Mode::Confirm;
    }
    else
        return panel.focus == SetRef ? Action::SetReference :
               panel.focus == Csv ? Action::Export : Action::ClearReference;
    controls();
    return Action::None;
}
}
