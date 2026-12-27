#include "deviceTools.h"
#include "my_main.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace device
{
namespace
{
constexpr uint32_t Background = 0x0b141f, Card = 0x142331, Selected = 0x184139;
constexpr uint32_t Mint = 0x6de6c7, Text = 0xeff5f8, Muted = 0xacbfce, Amber = 0xffc883;
constexpr unsigned Rows = 6;
enum Field
{
    Home, View, Module, Alerts, Timeline,
    Light, Contrast, Noise, Spatial, Temporal, Detail, Strength,
    Hot, Upper, Cold, Lower, Peak, Reset
};
struct Item
{
    Field field;
    const char *title;
    const char *tip;
};
const Item home[] = {
    {View, "预览调节", "仅调整本机画面，原视频保持不变"},
    {Module, "模组图像", "降噪和细节增强会改变模组输出"},
    {Alerts, "测温提醒", "设置上下限，查看本次连接的峰值"},
    {Timeline, "录像温度记录", "下次录像开始时生效，另存 CSV"}
};
const Item view[] = {
    {Light, "画面亮度", "旋转预览效果，默认 50"},
    {Contrast, "对比度", "旋转预览效果，默认 50"}
};
const Item module[] = {
    {Noise, "数字降噪", "保持表示不下发，保留模组当前设置"},
    {Spatial, "帧内强度", "普通模式用此值，高级模式按帧内处理"},
    {Temporal, "帧间强度", "仅在高级模式下生效"},
    {Detail, "细节增强", "保持表示不下发，保留模组当前设置"},
    {Strength, "增强强度", "仅在细节增强开启时生效"}
};
const Item alerts[] = {
    {Hot, "高温提醒", "连续两次达到上限后提醒"},
    {Upper, "高温上限", "单位为摄氏度，必须大于下限"},
    {Cold, "低温提醒", "连续两次达到下限后提醒"},
    {Lower, "低温下限", "单位为摄氏度，必须小于上限"},
    {Peak, "保持峰值", "显示本次连接中采到的最高温度"},
    {Reset, "重置峰值", "按下旋钮，从下一笔有效温度开始"}
};
struct Row
{
    lv_obj_t *box, *name, *value;
};
struct Panel
{
    lv_obj_t *root, *paper, *title, *position, *tip, *keys;
    lv_obj_t *strip, *status;
    Row rows[Rows];
    Field page = Home;
    unsigned cursor = 0;
    bool editing = false;
    int draft = 0;
};
Panel panel{};

struct Page
{
    const char *heading;
    const Item *items;
    unsigned count;
};
template <size_t N> Page pageOf(const char *heading, const Item (&items)[N])
{
    static_assert(N <= Rows, "Too many controls for the panel");
    return {heading, items, N};
}

Page page()
{
    switch (panel.page)
    {
    case View: return pageOf("预览调节", view);
    case Module: return pageOf("模组图像", module);
    case Alerts: return pageOf("测温提醒", alerts);
    default: return pageOf("高级设置", home);
    }
}

struct Binding
{
    uint32_t *number = nullptr;
    int32_t *degrees = nullptr;
    int low = 0, high = 1;
    const char *const *options = nullptr;
    int read() const { return degrees ? *degrees : number ? int(*number) : 0; }
    bool editable() const { return number || degrees; }
    void apply(int v) const
    {
        if (degrees)
            *degrees = v;
        else if (number)
            *number = unsigned(v);
    }
};

Binding bind(Field field)
{
    static const char *const noise[] = {"保持", "关闭", "普通", "高级"};
    static const char *const detail[] = {"保持", "关闭", "开启"};
    auto &s = globalSettings;
    switch (field)
    {
    case Timeline: return {&s.recordTemperature};
    case Light: return {&s.imageBrightness, nullptr, 0, 100};
    case Contrast: return {&s.imageContrast, nullptr, 0, 100};
    case Noise: return {&s.noiseMode, nullptr, 0, 3, noise};
    case Spatial: return {&s.noiseSpatial, nullptr, 0, 100};
    case Temporal: return {&s.noiseTemporal, nullptr, 0, 100};
    case Detail: return {&s.detailMode, nullptr, 0, 2, detail};
    case Strength: return {&s.detailStrength, nullptr, 0, 100};
    case Hot: return {&s.enableHighAlarm};
    case Upper: return {nullptr, &s.highLimitC, s.lowLimitC + 1, 3000};
    case Cold: return {&s.enableLowAlarm};
    case Lower: return {nullptr, &s.lowLimitC, -273, s.highLimitC - 1};
    case Peak: return {&s.showPeak};
    default: return {};
    }
}

const char *describe(Field f, bool draft, char (&value)[32])
{
    const Binding b = bind(f);
    if (!b.editable())
        return f == Reset ? "执行" : ">";
    const int n = draft ? panel.draft : b.read();
    if (b.options)
        return b.options[std::min(std::max(n, 0), b.high)];
    if (b.high == 1 && !b.degrees)
        return n ? "开启" : "关闭";
    snprintf(value, sizeof(value), b.degrees ? "%d °C" : "%d", n);
    return value;
}

lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color)
{
    auto *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    return obj;
}

lv_obj_t *label(lv_obj_t *parent, lv_align_t align, int x, int y, uint32_t color)
{
    auto *obj = lv_label_create(parent);
    lv_obj_set_style_text_font(obj, &ui_font_tools16, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_label_set_text(obj, "");
    lv_obj_align(obj, align, x, y);
    return obj;
}

void visible(lv_obj_t *obj, bool show)
{
    if (show)
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

bool tuning() { return panel.editing && panel.page == View; }

void render()
{
    const auto menu = page();
    const auto &choice = menu.items[panel.cursor];
    visible(panel.strip, tuning());
    visible(panel.paper, !tuning());
    char text[96];
    if (tuning())
    {
        snprintf(text, sizeof(text), "%s   %d     按下确认    F2 撤销", choice.title, panel.draft);
        lv_label_set_text(panel.status, text);
        return;
    }
    lv_label_set_text(panel.title, menu.heading);
    snprintf(text, sizeof(text), "%02u / %02u", panel.cursor + 1, menu.count);
    lv_label_set_text(panel.position, text);
    const int pitch = std::min(37, 156 / int(menu.count));
    for (unsigned i = 0; i < Rows; ++i)
    {
        const auto &row = panel.rows[i];
        visible(row.box, i < menu.count);
        if (i >= menu.count)
            continue;
        const auto &item = menu.items[i];
        const bool active = panel.cursor == i, editing = active && panel.editing;
        lv_obj_set_y(row.box, 36 + int(i) * pitch);
        lv_obj_set_height(row.box, pitch - 2);
        lv_obj_set_style_bg_color(row.box, lv_color_hex(editing ? 0x4c3721 : active ? Selected : Card), 0);
        lv_obj_set_style_text_color(row.name, lv_color_hex(active ? Text : Muted), 0);
        lv_obj_set_style_text_color(row.value, lv_color_hex(editing ? Amber : active ? Mint : Text), 0);
        lv_label_set_text(row.name, item.title);
        char value[32];
        const char *description = describe(item.field, editing, value);
        if (editing)
        {
            snprintf(text, sizeof(text), "<  %s  >", description);
            description = text;
        }
        lv_label_set_text(row.value, description);
    }
    lv_label_set_text(panel.tip, choice.tip);
    lv_label_set_text(panel.keys, panel.editing ? "按下确认     F2 撤销     F3 退出" :
                                                "按下选择     F2 返回     F3 退出");
}

Action close()
{
    lv_obj_del(panel.root);
    return Action::Close;
}
} // namespace

void open()
{
    if (panel.root)
        return;
    panel.root = box(lv_layer_sys(), 0, 0, 320, 240, Background);
    lv_obj_set_style_bg_opa(panel.root, LV_OPA_TRANSP, 0);
    lv_obj_add_event_cb(panel.root, [](lv_event_t *) { panel = {}; }, LV_EVENT_DELETE, nullptr);
    panel.paper = box(panel.root, 0, 0, 320, 240, Background);
    box(panel.paper, 11, 10, 4, 16, Mint);
    panel.title = label(panel.paper, LV_ALIGN_TOP_LEFT, 23, 6, Text);
    panel.position = label(panel.paper, LV_ALIGN_TOP_RIGHT, -14, 6, Mint);
    for (auto &row : panel.rows)
    {
        row.box = box(panel.paper, 9, 0, 302, 24, Card);
        lv_obj_set_style_radius(row.box, 5, 0);
        row.name = label(row.box, LV_ALIGN_LEFT_MID, 11, 0, Text);
        row.value = label(row.box, LV_ALIGN_RIGHT_MID, -12, 0, Mint);
    }
    panel.tip = label(panel.paper, LV_ALIGN_TOP_MID, 0, 191, Muted);
    box(panel.paper, 0, 214, 320, 26, Card);
    panel.keys = label(panel.paper, LV_ALIGN_TOP_MID, 0, 215, Mint);
    panel.strip = box(panel.root, 0, 204, 320, 36, Background);
    panel.status = label(panel.strip, LV_ALIGN_CENTER, 0, 0, Mint);
    render();
}

Action input(int steps, bool enter, bool back, bool exit)
{
    if (!panel.root)
        return Action::Close;
    if (!steps && !enter && !back && !exit)
        return Action::None;
    const auto menu = page();
    const Field field = menu.items[panel.cursor].field;
    const auto binding = bind(field);
    Action action = Action::None;
    if (back)
    {
        if (panel.editing)
            panel.editing = false;
        else if (panel.page != Home)
        {
            const auto old = panel.page;
            panel.page = Home;
            panel.cursor = 0;
            for (unsigned i = 0; i < page().count; ++i)
                if (home[i].field == old)
                    panel.cursor = i;
        }
        else
            return close();
    }
    else if (exit)
        return close();
    else if (enter)
    {
        if (panel.editing)
        {
            panel.editing = false;
            if (panel.draft != binding.read())
            {
                binding.apply(panel.draft);
                action = Action::Save;
            }
        }
        else if (binding.editable())
        {
            panel.draft = binding.read();
            panel.editing = true;
        }
        else if (field == Reset)
            action = Action::ResetPeak;
        else
        {
            panel.page = field;
            panel.cursor = 0;
        }
    }
    else if (panel.editing)
    {
        int change = std::min(24, std::max(-24, steps));
        if (binding.degrees && (change > 3 || change < -3))
            change *= 5;
        panel.draft = std::max(binding.low, std::min(binding.high, panel.draft + change));
    }
    else
    {
        const int count = int(menu.count);
        panel.cursor = (int(panel.cursor) + steps % count + count) % count;
    }
    render();
    if (action == Action::ResetPeak)
        lv_label_set_text(panel.tip, "已重置峰值");
    return action;
}

bool coversPreview() { return panel.root && !tuning(); }

void previewTone(const settingsStorage_t &s, unsigned &brightness, unsigned &contrast)
{
    brightness = s.imageBrightness;
    contrast = s.imageContrast;
    if (tuning())
    {
        if (view[panel.cursor].field == Light)
            brightness = panel.draft;
        else
            contrast = panel.draft;
    }
}
} // namespace device
