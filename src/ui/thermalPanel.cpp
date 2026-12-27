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
constexpr int ShiftLimit = 16; // Fine translation only, in sensor pixels.
constexpr unsigned Ink = 0x0c121c, Surface = 0x1b2838, Light = 0xf1f5fa;
constexpr unsigned Muted = 0xa4b3c6, Accent = 0x50e2c4, Warm = 0xffad63, Cool = 0x7fcaff;
constexpr unsigned ZoneColor[] = {Accent, Cool, Warm};

enum Item { X, Y, W, H, SetRef, Compare, Csv, Clear, Zones, Count };
enum Alignment { Accept, ShiftX, ShiftY, AlignCount };
enum class Mode { Browse, Edit, Select, Confirm, Align };

struct Button
{
    lv_obj_t *box, *text;
};

struct Zone
{
    lv_obj_t *tab, *letter, *outline, *card, *title, *value;
};

struct Panel
{
    const Map *current, *baseline;
    int id, baselineId;
    Regions regions;
    Rect saved;
    int savedActive;
    ReferenceShift shift, savedShift;
    Item focus;
    Alignment alignment;
    Mode mode;
    bool comparing;
    lv_obj_t *root, *box, *hotspot, *back, *source, *guide;
    lv_obj_t *mean, *maximum, *minimum, *point, *refTitle, *refValue, *shiftMean;
    lv_obj_t *controls, *prompt, *outlines[2], *hint, *summary, *tabs;
    Button buttons[Zones], adjust[AlignCount];
    Zone zones[Regions::Count];
};
Panel panel{};

Rect &region() { return panel.regions.area[panel.regions.active]; }

Rect referenceArea(Rect r)
{
    r.x += panel.shift.x;
    r.y += panel.shift.y;
    return r;
}

bool fits(Rect r)
{
    return r.x >= 0 && r.x <= Width - r.w && r.y >= 0 && r.y <= Height - r.h;
}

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

void visible(lv_obj_t *obj, bool show)
{
    if (show)
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

void deltaLabel(lv_obj_t *obj, double delta)
{
    if (std::abs(delta) < 0.05)
        delta = 0;
    format(obj, "%+.1f°C", delta);
    lv_obj_set_style_text_color(obj, lv_color_hex(!delta ? Light : delta < 0 ? Cool : Warm), 0);
}

void statistics()
{
    const Rect r = region();
    Stats local{};
    if (!measure(*panel.current, r, local))
        return; // The whole plane and the initial rectangle were checked on open.
    // Put the border outside the measured cells, even at 1 x 1 and at corners.
    lv_obj_set_pos(panel.box, MapX + r.x - 1, MapY + r.y - 1);
    lv_obj_set_size(panel.box, r.w + 2, r.h + 2);
    lv_obj_set_pos(panel.hotspot, MapX + local.maxX - 2, MapY + local.maxY - 2);
    visible(panel.hotspot, r.w >= 6 && r.h >= 6 && local.min != local.max);
    format(panel.mean, "%.1f°C", local.mean);
    format(panel.maximum, "%.1f°C", local.max);
    format(panel.minimum, "%.1f°C", local.min);
    format(panel.point, "%d, %d", local.maxX, local.maxY);
    const int values[] = {r.x, r.y, r.w, r.h};
    for (int i = X; i <= H; ++i)
        format(panel.buttons[i].text, "%c  %d", "XYWH"[i], values[i]);

    Stats reference{};
    visible(panel.shiftMean, panelComparing() && (panel.shift.x || panel.shift.y));
    if (panel.comparing)
    {
        if (panel.shift.x || panel.shift.y)
            format(panel.refTitle, "#%05d  %+d,%+d", panel.baselineId, panel.shift.x, panel.shift.y);
        else
            format(panel.refTitle, "AVG vs #%05d", panel.baselineId);
        if (measure(*panel.baseline, referenceArea(r), reference))
            deltaLabel(panel.refValue, local.mean - reference.mean);
        else
        {
            lv_label_set_text(panel.refValue, "Outside ref");
            lv_obj_set_style_text_color(panel.refValue, lv_color_hex(Warm), 0);
        }
    }
    else
    {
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
    if (item == Csv)
        return !panel.comparing || panelComparing();
    return true;
}

Button makeButton(lv_obj_t *parent, int x, int y, int w, const char *text,
                  const lv_font_t *font = &lv_font_montserrat_12)
{
    auto *box = block(parent, x, y, w, 26, Surface, 5);
    lv_obj_set_style_border_color(box, lv_color_hex(Accent), 0);
    auto *caption = label(box, 0, 0, text, Light, font);
    lv_obj_center(caption);
    return {box, caption};
}

void style(Button button, bool focused, bool editing, bool enabled = true)
{
    const bool active = focused && editing;
    const unsigned bg = active ? Accent : focused ? 0x163a3a : Surface;
    const unsigned fg = active ? Ink : focused ? Accent : enabled ? Light : 0x728194;
    lv_obj_set_style_bg_color(button.box, lv_color_hex(bg), 0);
    lv_obj_set_style_border_width(button.box, focused ? 1 : 0, 0);
    lv_obj_set_style_text_color(button.text, lv_color_hex(fg), 0);
}

// A single read per region on entry. Turning between zones only changes the
// active marker and selected-region details, never redraws the thermal image.
void summarize()
{
    for (int i = 0; i < Regions::Count; ++i)
    {
        const Rect r = panel.regions.area[i];
        const Zone &z = panel.zones[i];
        lv_obj_set_pos(z.outline, MapX + r.x - 1, MapY + r.y - 1);
        lv_obj_set_size(z.outline, r.w + 2, r.h + 2);
        format(z.title, "%c   %s", 'A' + i, panel.comparing ? "DIFF" : "AVG");
        Stats current{}, reference{};
        measure(*panel.current, r, current);
        lv_obj_set_style_text_color(z.value, lv_color_hex(Light), 0);
        if (!panel.comparing)
            format(z.value, "%.1f°C", current.mean);
        else if (measure(*panel.baseline, referenceArea(r), reference))
            deltaLabel(z.value, current.mean - reference.mean);
        else
            lv_label_set_text(z.value, "Outside");
    }
}

void confirmation()
{
    const bool edit = panel.mode == Mode::Align;
    for (int i = 0; i < 2; ++i)
    {
        const Rect r = i ? referenceArea(region()) : region();
        const int x = r.x * ThumbW / Width, y = r.y * ThumbH / Height;
        const int endX = ((r.x + r.w) * ThumbW + Width - 1) / Width;
        const int endY = ((r.y + r.h) * ThumbH + Height - 1) / Height;
        lv_obj_set_pos(panel.outlines[i], 10 + 156 * i + x - 1, ThumbY + y - 1);
        lv_obj_set_size(panel.outlines[i], endX - x + 2, endY - y + 2);
    }
    lv_obj_set_style_border_color(panel.outlines[1], lv_color_hex(edit ? Accent : Light), 0);
    format(panel.adjust[ShiftX].text, "Ref X  %+d", panel.shift.x);
    format(panel.adjust[ShiftY].text, "Ref Y  %+d", panel.shift.y);
    lv_label_set_text(panel.hint, edit ? "Turn to move   /   Press to set   /   F2 undo" :
                      "Turn to select   /   Press to apply   /   F2 cancel");
    for (int i = 0; i < AlignCount; ++i)
        style(panel.adjust[i], panel.alignment == i, edit);
}

void controls()
{
    const bool confirm = panel.mode == Mode::Confirm || panel.mode == Mode::Align;
    visible(panel.prompt, confirm);
    if (confirm)
    {
        confirmation();
        return;
    }

    const bool edit = panel.mode == Mode::Edit;
    const bool select = panel.mode == Mode::Select;
    const bool overview = panel.focus == Zones;
    lv_label_set_text(panel.back, edit || select ? "F2  Undo" : "F2  Back");
    lv_obj_set_style_border_color(panel.box, lv_color_hex(edit ? Accent : Light), 0);
    visible(panel.source, !overview);
    visible(panel.guide, overview);
    if (overview)
        lv_label_set_text(panel.guide, select ? "Turn, then press" : "Press to switch");
    visible(panel.controls, !overview);
    visible(panel.summary, overview);
    lv_obj_set_style_border_width(panel.tabs, overview ? 1 : 0, 0);
    for (int i = 0; i < Regions::Count; ++i)
    {
        const Zone &z = panel.zones[i];
        const bool active = panel.regions.active == i;
        visible(z.outline, overview && !active);
        lv_obj_set_style_bg_color(z.tab, lv_color_hex(active ? Accent : Surface), 0);
        lv_obj_set_style_text_color(z.letter, lv_color_hex(active ? Ink : Muted), 0);
        lv_obj_set_style_border_width(z.card, active ? 1 : 0, 0);
        lv_obj_set_style_bg_color(z.card, lv_color_hex(active ? 0x163a3a : Surface), 0);
    }
    if (!overview)
    {
        lv_label_set_text(panel.buttons[Compare].text, panel.comparing ? "End diff" : "Compare");
        for (int i = 0; i < Zones; ++i)
            style(panel.buttons[i], panel.focus == i, edit, available(Item(i)));
    }
}

void createControls()
{
    panel.controls = block(panel.root, 10, 178, 300, 56, Ink);
    const char *names[] = {"", "", "", "", "Set ref", "Compare", LV_SYMBOL_SAVE "  CSV", "Clear ref"};
    for (int i = 0; i < Zones; ++i)
        panel.buttons[i] = makeButton(panel.controls, (i % 4) * 76, (i / 4) * 30, 72,
                                      names[i], i <= H ? &lv_font_montserrat_14 : &lv_font_montserrat_12);
}

void createZones()
{
    panel.tabs = block(panel.root, 127, 2, 100, 22, Surface, 5);
    lv_obj_set_style_border_color(panel.tabs, lv_color_hex(Accent), 0);
    panel.summary = block(panel.root, 10, 178, 300, 56, Ink);
    for (int i = 0; i < Regions::Count; ++i)
    {
        Zone &z = panel.zones[i];
        z.tab = block(panel.tabs, 3 + i * 32, 3, 30, 16, Surface, 3);
        z.letter = label(z.tab, 0, 0, "", Light);
        format(z.letter, "%c", 'A' + i);
        lv_obj_center(z.letter);
        z.outline = marker(panel.root);
        lv_obj_set_style_border_color(z.outline, lv_color_hex(ZoneColor[i]), 0);
        z.card = block(panel.summary, i * 102, 0, 96, 56, Surface, 5);
        lv_obj_set_style_border_color(z.card, lv_color_hex(Accent), 0);
        z.title = label(z.card, 0, 0, "", ZoneColor[i]);
        lv_obj_align(z.title, LV_ALIGN_TOP_MID, 0, 7);
        z.value = label(z.card, 0, 0, "", Light, &lv_font_montserrat_16);
        lv_obj_align(z.value, LV_ALIGN_TOP_MID, 0, 27);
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
    auto *question = label(panel.prompt, 0, 0, "", Light, &lv_font_montserrat_14);
    format(question, "Same view as #%05d?", panel.baselineId);
    lv_obj_align(question, LV_ALIGN_TOP_MID, 0, 167);
    for (int i = 0; i < AlignCount; ++i)
        panel.adjust[i] = makeButton(panel.prompt, 10 + 102 * i, 189, 96, i ? "" : "Compare");
    panel.hint = label(panel.prompt, 0, 0, "", Muted);
    lv_obj_align(panel.hint, LV_ALIGN_TOP_MID, 0, 220);
}

void shiftReference(int step)
{
    const Rect r = region();
    const bool x = panel.alignment == ShiftX;
    int &value = x ? panel.shift.x : panel.shift.y;
    const int low = std::max(-ShiftLimit, x ? -r.x : -r.y);
    const int high = std::min(ShiftLimit, x ? Width - r.x - r.w : Height - r.y - r.h);
    value = std::max(low, std::min(high, value + step));
}

void adjust(int step)
{
    Rect &r = region();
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
    Regions regions;
    regions.area[0] = initial;
    panelOpenRegions(parent, current, id, regions, baseline, baselineId);
}

void panelOpenRegions(lv_obj_t *parent, const Map &current, int id, const Regions &initial,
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
    panel.regions = initial;
    if (initial.active < 0 || initial.active >= Regions::Count)
        panel.regions.active = 0;
    Stats range{}, checked{};
    if (!measure(current, Full, range))
    {
        lv_obj_center(label(panel.root, 0, 0, "RAW DATA ERROR", Warm, &lv_font_montserrat_16));
        return;
    }
    for (int i = 0; i < Regions::Count; ++i)
        if (!measure(current, initial.area[i], checked))
            panel.regions.area[i] = Regions{}.area[i];
    panel.current = &current;
    if (baseline && measure(*baseline, Full, checked))
        panel.baseline = baseline;

    panel.source = block(panel.root, 0, 0, 125, 25, Ink);
    label(panel.source, 10, 5, "RAW", Accent, &lv_font_montserrat_14);
    format(label(panel.source, 52, 5, "", Light, &lv_font_montserrat_14), "#%05d", id);
    panel.guide = label(panel.root, 10, 6, "", Light);
    panel.back = label(panel.root, 0, 0, "", Muted);
    lv_obj_align(panel.back, LV_ALIGN_TOP_RIGHT, -10, 6);
    block(panel.root, 0, 26, 320, 1, Surface);
    heatmap(range);
    createZones();
    panel.box = marker(panel.root);
    panel.hotspot = marker(panel.root, LV_RADIUS_CIRCLE);
    panel.mean = metric(32, "AVG", Accent);
    panel.maximum = metric(54, "MAX", Warm);
    panel.minimum = metric(76, "MIN", Cool);
    panel.point = metric(98, "HOT", Muted);
    auto *reference = block(panel.root, 181, 122, 129, 49, Surface, 5);
    panel.refTitle = label(reference, 7, 5, "", Muted);
    panel.refValue = label(reference, 7, 24, "", Light, &lv_font_montserrat_14);
    panel.shiftMean = label(reference, 93, 25, "AVG", Muted);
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

Rect panelRegion() { return region(); }
Regions panelRegions() { return panel.regions; }
bool panelComparing() { return panel.comparing && fits(referenceArea(region())); }
ReferenceShift panelShift() { return panelComparing() ? panel.shift : ReferenceShift{}; }

Action panelInput(int direction, bool enter, bool back)
{
    if (!panel.root || (!direction && !enter && !back))
        return Action::None;
    if (!panel.current)
        return back ? Action::Close : Action::None;
    const int step = (direction > 0) - (direction < 0);
    const int movement = std::max(-8, std::min(8, direction));
    if (back)
    {
        switch (panel.mode)
        {
        case Mode::Browse:
            return Action::Close;
        case Mode::Edit:
            region() = panel.saved;
            statistics();
            break;
        case Mode::Select:
            panel.regions.active = panel.savedActive;
            statistics();
            break;
        case Mode::Align:
            panel.shift = panel.savedShift;
            panel.mode = Mode::Confirm;
            controls();
            return Action::None;
        case Mode::Confirm:
            panel.shift = {};
            break;
        }
        panel.mode = Mode::Browse;
    }
    else if (panel.mode == Mode::Edit)
    {
        if (!enter)
        {
            adjust(movement);
            return Action::None;
        }
        panel.mode = Mode::Browse;
    }
    else if (panel.mode == Mode::Select)
    {
        if (direction)
        {
            int &active = panel.regions.active;
            active = (active + step + Regions::Count) % Regions::Count;
            statistics();
        }
        else
            panel.mode = Mode::Browse;
    }
    else if (panel.mode == Mode::Align)
    {
        if (direction)
            shiftReference(movement);
        else
            panel.mode = Mode::Confirm;
    }
    else if (panel.mode == Mode::Confirm)
    {
        // Neither a turn nor committing a shift accepts the same-view prompt.
        if (direction)
            panel.alignment = Alignment((panel.alignment + step + AlignCount) % AlignCount);
        else if (panel.alignment == Accept)
        {
            panel.comparing = true;
            panel.mode = Mode::Browse;
            statistics();
        }
        else
        {
            panel.savedShift = panel.shift;
            panel.mode = Mode::Align;
        }
    }
    else if (direction)
    {
        do
            panel.focus = Item((panel.focus + step + Count) % Count);
        while (!available(panel.focus));
        if (panel.focus == Zones)
            summarize();
    }
    else if (panel.focus <= H)
    {
        panel.saved = region();
        panel.mode = Mode::Edit;
    }
    else if (panel.focus == Zones)
    {
        panel.savedActive = panel.regions.active;
        panel.mode = Mode::Select;
    }
    else if (panel.focus == Compare)
    {
        panel.shift = {};
        panel.alignment = Accept;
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
