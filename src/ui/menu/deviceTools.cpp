#include "deviceTools.h"
#include "my_main.h"
#include "diagnosticLog.h"

#ifndef LITHERMAL_REVISION
#define LITHERMAL_REVISION "local"
#endif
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
    Light, Contrast, Quality, LiveSR, PhotoSR, Compare,
    Scale, LocalSpatial, LocalTemporal, Sharpness, LocalContrast,
    Noise, Spatial, Temporal, Detail, Strength,
    Hot, Upper, Cold, Lower, Peak, Reset,
    Power, Service, Dim, Blank, Warn, Shutdown,
    Metrics, Collect, Export, Backup, Restore, Version
};
struct Item
{
    Field field;
    const char *title;
    const char *tip;
};
const Item home[] = {
    {View, "预览调节", "本机画质、超分与原图对比"},
    {Module, "模组图像", "降噪和细节增强会改变模组输出"},
    {Alerts, "测温提醒", "设置上下限，查看本次连接的峰值"},
    {Timeline, "录像温度记录", "下次录像开始时生效，另存 CSV"},
    {Power, "节能与电池", "闲置调暗、息屏和低压提醒"},
    {Service, "诊断与备份", "查看性能，导出日志或管理设置"}
};
const Item view[] = {
    {Light, "画面亮度", "旋转预览效果，默认 50"},
    {Contrast, "对比度", "旋转预览效果，默认 50"},
    {Quality, "本机画质", "调整缩放、降噪、锐化与局部对比度"},
    {LiveSR, "实时超分", "仅对小于屏幕的输入尝试多帧合成"},
    {PhotoSR, "拍照超分", "静止目标优先，合成失败保留原片"},
    {Compare, "原图对比", "旋转切换模组原图与当前画质"}
};
const Item quality[] = {
    {Scale, "缩放算法", "输入与屏幕等大时无需缩放"},
    {LocalSpatial, "空间降噪", "减少单帧噪点，过高会模糊细节"},
    {LocalTemporal, "时域降噪", "结合相邻帧，运动时减弱降噪"},
    {Sharpness, "锐化强度", "增强边缘，过高可能放大噪点"},
    {LocalContrast, "局部对比度", "突出附近的明暗变化，不改变测温"},
    {Compare, "原图对比", "旋转切换模组原图与当前画质"}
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
const Item power[] = {
    {Dim, "闲置调暗", "转动或按键唤醒，首次操作仅唤醒"},
    {Blank, "自动息屏", "息屏时仍可录像，按键唤醒"},
    {Warn, "低压提醒", "电压单位为 mV，请按实测设置"},
    {Shutdown, "低压关机", "启用前请核实电压，倒计时可取消"}
};
const Item service[] = {
    {Metrics, "运行统计", "进入后开始采集，退出后可手动关闭"},
    {Collect, "性能采集", "仅本次开机有效"},
    {Export, "导出诊断", "另存到 UDISK，不含图片和温度"},
    {Backup, "备份设置", "保存当前设置，替换上次手动备份"},
    {Restore, "恢复设置", "恢复手动备份，低压关机将关闭"},
    {Version, "应用版本", "显示当前应用的提交编号"}
};
const Item metrics[] = {
    {Metrics, "解码 / 交付", ""}, {Metrics, "解码 / 转换", ""},
    {Metrics, "交付均值 / 峰值", ""}, {Metrics, "采样均值 / 超时", ""},
    {Metrics, "未显示 / 重连", ""}, {Metrics, "丢屏 / 显示异常", ""}
};
const Item systemMetrics[] = {
    {Metrics, "首帧 / 首次测温", ""}, {Metrics, "整机 / 应用 CPU", ""},
    {Metrics, "可用 / 应用 RSS", ""}, {Metrics, "硬解 / 回退", ""},
    {Metrics, "复用 / 超分合成", ""}, {Metrics, "超分拒绝 / 跳过", ""}
};
uint32_t collect = 0;
struct Readings
{
    char video[Rows][48]{}, system[Rows][48]{};
    uint64_t previous = 0;
    VideoStats old{};
    bool sampled = false;
};
Readings readings{};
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
    bool editing = false, confirming = false, systemPage = false;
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
    case Quality: return pageOf("本机画质", quality);
    case Module: return pageOf("模组图像", module);
    case Alerts: return pageOf("测温提醒", alerts);
    case Power: return pageOf("节能与电池", power);
    case Service: return pageOf("诊断与备份", service);
    case Metrics: return panel.systemPage ? pageOf("运行统计", systemMetrics) : pageOf("运行统计", metrics);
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
    static const char *const scale[] = {"原始", "双三次", "边缘自适应"};
    static const char *const level[] = {"关闭", "低", "中", "高"};
    static const char *const live[] = {"关闭", "自动"};
    static const char *const photo[] = {"关闭", "四帧"};
    static const char *const noise[] = {"保持", "关闭", "普通", "高级"};
    static const char *const detail[] = {"保持", "关闭", "开启"};
    auto &s = globalSettings;
    switch (field)
    {
    case Timeline: return {&s.recordTemperature};
    case Light: return {&s.imageBrightness, nullptr, 0, 100};
    case Contrast: return {&s.imageContrast, nullptr, 0, 100};
    case Scale: return {&s.previewScale, nullptr, 0, 2, scale};
    case LocalSpatial: return {&s.previewSpatial, nullptr, 0, 3, level};
    case LocalTemporal: return {&s.previewTemporal, nullptr, 0, 3, level};
    case Sharpness: return {&s.previewSharpness, nullptr, 0, 3, level};
    case LocalContrast: return {&s.previewLocalContrast, nullptr, 0, 3, level};
    case LiveSR: return {&s.previewSR, nullptr, 0, 1, live};
    case PhotoSR: return {&s.photoSR, nullptr, 0, 1, photo};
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
    case Dim: return {&s.dimSeconds, nullptr, 0, 3600};
    case Blank: return {&s.offSeconds, nullptr, 0, 3600};
    case Warn: return {&s.warnMv, nullptr, 0, 5500};
    case Shutdown: return {&s.shutdownMv, nullptr, 0, 5500};
    case Collect: return {&collect};
    default: return {};
    }
}

int powerStep(Field field, int old, bool up)
{
    const auto &s = globalSettings;
    int value = old;
    if (field == Dim || field == Blank)
    {
        for (int n : {0, 15, 30, 60, 120, 300, 600, 900, 1800, 3600})
        {
            if (n && field == Dim && s.offSeconds && n >= int(s.offSeconds))
                continue;
            if (n && field == Blank && s.dimSeconds && n <= int(s.dimSeconds))
                continue;
            if (up && n > old)
                return n;
            if (!up && n < old)
                value = n;
        }
        return value;
    }
    const int minimum = (field == Warn && s.shutdownMv) ? int(s.shutdownMv) : 1000;
    const int maximum = (field == Shutdown && s.warnMv) ? int(s.warnMv) : 5500;
    if (up)
        return old ? std::min(old + 50, maximum) : minimum;
    return old <= minimum ? 0 : std::max(old - 50, minimum);
}

const char *describe(Field f, bool draft, char (&value)[32])
{
    if (f == Version)
        return LITHERMAL_REVISION;
    if (f == Backup || f == Restore || f == Export)
        return "执行";
    const Binding b = bind(f);
    if (!b.editable())
        return f == Reset ? "执行" : ">";
    const int n = draft ? panel.draft : b.read();
    if (f == PhotoSR && n && globalSettings.preserveUI)
        return "四帧 (暂停)";
    if (f == Dim || f == Blank || f == Warn || f == Shutdown)
    {
        if (!n)
            return "关闭";
        if (f == Warn || f == Shutdown)
            snprintf(value, sizeof(value), "%d mV", n);
        else if (!(n % 60))
            snprintf(value, sizeof(value), "%d 分钟", n / 60);
        else
            snprintf(value, sizeof(value), "%d 秒", n);
        return value;
    }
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

bool tuning()
{
    return panel.editing && (panel.page == Quality ||
                             (panel.page == View && view[panel.cursor].field != PhotoSR));
}

bool bypass()
{
    return tuning() && page().items[panel.cursor].field == Compare && panel.draft == 0;
}

void render()
{
    const auto menu = page();
    const auto &choice = menu.items[panel.cursor];
    visible(panel.strip, tuning());
    visible(panel.paper, !tuning());
    char text[96];
    if (tuning())
    {
        if (choice.field == Compare)
            snprintf(text, sizeof(text), "%s    旋转切换    F2 返回", bypass() ? "模组原图" : "当前画质");
        else
        {
            char value[32];
            snprintf(text, sizeof(text), "%s  %s   按下确认  F2 撤销", choice.title,
                     describe(choice.field, true, value));
        }
        lv_label_set_text(panel.status, text);
        return;
    }
    lv_label_set_text(panel.title, menu.heading);
    const bool stats = panel.page == Metrics;
    snprintf(text, sizeof(text), "%02u / %02u", panel.cursor + 1, menu.count);
    lv_label_set_text(panel.position, stats ? (panel.systemPage ? "LIVE  2 / 2" : "LIVE  1 / 2") : text);
    const int pitch = std::min(37, 156 / int(menu.count));
    for (unsigned i = 0; i < Rows; ++i)
    {
        const auto &row = panel.rows[i];
        visible(row.box, i < menu.count);
        if (i >= menu.count)
            continue;
        const auto &item = menu.items[i];
        const bool active = !stats && panel.cursor == i;
        const bool editing = active && (panel.editing || panel.confirming);
        lv_obj_set_y(row.box, 36 + int(i) * pitch);
        lv_obj_set_height(row.box, pitch - 2);
        lv_obj_set_style_bg_color(row.box, lv_color_hex(editing ? 0x4c3721 : active ? Selected : Card), 0);
        lv_obj_set_style_text_color(row.name, lv_color_hex(active ? Text : Muted), 0);
        lv_obj_set_style_text_color(row.value, lv_color_hex(editing ? Amber : active ? Mint : Text), 0);
        lv_label_set_text(row.name, item.title);
        if (stats)
        {
            const auto &counters = panel.systemPage ? readings.system : readings.video;
            lv_label_set_text(row.value, counters[i][0] ? counters[i] : "--");
            continue;
        }
        char value[32];
        const char *description = describe(item.field, panel.editing && active, value);
        if (editing)
        {
            snprintf(text, sizeof(text), "<  %s  >", description);
            description = text;
        }
        lv_label_set_text(row.value, description);
    }
    if (panel.confirming)
    {
        const char *question = choice.field == Backup ? "确认替换手动备份" :
                               choice.field == Restore ? "确认恢复设置并关闭低压关机" : "确认启用低压自动关机";
        lv_label_set_text(panel.tip, question);
        lv_label_set_text(panel.keys, "再次按下确认      F2 取消");
        return;
    }
    if (stats)
    {
        lv_label_set_text(panel.tip, panel.systemPage ? "从应用启动计时，应用 CPU 每核 100%" :
                                                      "交付耗时从解码完成算起");
        lv_label_set_text(panel.keys, "旋转或按下翻页   F2 返回   F3 退出");
        return;
    }
    lv_label_set_text(panel.tip, choice.field == PhotoSR && globalSettings.preserveUI ?
                      "需关闭照片保留UI才能拍照超分" : choice.tip);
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
        if (panel.confirming)
        {
            panel.confirming = false;
            panel.editing = false;
        }
        else if (panel.editing)
            panel.editing = false;
        else if (panel.page != Home)
        {
            const auto old = panel.page;
            panel.page = old == Metrics ? Service : old == Quality ? View : Home;
            const auto parent = page();
            panel.cursor = 0;
            for (unsigned i = 0; i < parent.count; ++i)
                if (parent.items[i].field == old)
                    panel.cursor = i;
        }
        else
            return close();
    }
    else if (exit)
        return close();
    else if (panel.page == Metrics)
        panel.systemPage = !panel.systemPage;
    else if (panel.confirming)
    {
        panel.editing = panel.confirming = false;
        if (enter && !steps)
        {
            if (field == Shutdown)
            {
                binding.apply(panel.draft);
                action = Action::Save;
            }
            else
                action = field == Backup ? Action::Backup : Action::Restore;
        }
    }
    else if (enter)
    {
        if (field == Version)
            return Action::None;
        if (field == Backup || field == Restore ||
            (field == Shutdown && panel.editing && panel.draft && panel.draft != binding.read()))
            panel.confirming = true;
        else if (field == Export)
            action = Action::Export;
        else if (field == Compare)
        {
            // Compare always starts with the module image. Never write a
            // temporary local bypass to settings, or alter the camera itself.
            panel.editing = !panel.editing;
            panel.draft = 0;
        }
        else if (panel.editing)
        {
            panel.editing = false;
            if (panel.draft != binding.read())
            {
                binding.apply(panel.draft);
                if (field != Collect)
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
            if (field == Metrics)
            {
                panel.systemPage = false;
                if (!collect)
                    readings = {};
                collect = 1;
            }
            panel.page = field;
            panel.cursor = 0;
        }
    }
    else if (panel.editing)
    {
        int change = std::min(24, std::max(-24, steps));
        if (binding.degrees && (change > 3 || change < -3))
            change *= 5;
        if (field == Compare)
            panel.draft = !panel.draft;
        else if (panel.page == Power)
        {
            for (int i = 0; i < std::abs(change); ++i)
                panel.draft = powerStep(field, panel.draft, change > 0);
        }
        else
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

bool statsRequested() { return collect != 0; }
bool metricsVisible() { return panel.root && panel.page == Metrics; }
bool coversPreview() { return panel.root && !tuning() && !metricsVisible(); }

namespace
{
template <typename T>
void pairValues(char (&row)[48], T left, T right, const char *unit, const char *suffix = "")
{
    // Keep a missing sample distinct from zero and leave space for the name.
    const auto cell = [suffix](char (&text)[12], T value) -> const char * {
        if (value < 0)
            return "--";
        const unsigned limit = *suffix ? 9999 : 999999;
        if (uint64_t(value) > limit)
            snprintf(text, sizeof(text), "%u+%s", limit, suffix);
        else
            snprintf(text, sizeof(text), "%u%s", unsigned(value), suffix);
        return text;
    };
    char a[12], b[12];
    snprintf(row, sizeof(row), "%s / %s%s", cell(a, left), cell(b, right), unit);
}

void videoMetrics(const DiagnosticSnapshot &s, uint64_t interval)
{
    const auto &v = s.video;
    auto &counters = readings.video;
    // Rate over the current interval, averages since collection was enabled.
    if (interval)
    {
        const auto rate = [interval](uint64_t count) {
            return std::min(999.9, count * 1000.0 / interval);
        };
        snprintf(counters[0], 48, "%.1f / %.1f fps", rate(v.decoded - readings.old.decoded),
                 rate(v.delivered - readings.old.delivered));
    }
    const auto millis = [](uint64_t micros, uint64_t count) {
        return count ? std::min(9999.9, (micros / 1000.0) / count) : 0.0;
    };
    const auto count = [](uint64_t value) { return unsigned(std::min<uint64_t>(99999, value)); };
    if (v.converted && v.decoded)
        snprintf(counters[1], 48, "%.1f / %.1f ms", millis(v.decodeUs, v.decoded), millis(v.convertUs, v.converted));
    if (v.delivered)
        snprintf(counters[2], 48, "%.1f / %.1f ms", millis(v.deliveryUs, v.delivered), millis(v.maxDeliveryUs, 1));
    if (s.sampling.requests)
        snprintf(counters[3], 48, "%u ms / %u", count(s.sampling.elapsedMs / s.sampling.requests),
                 count(s.sampling.timeouts));
    snprintf(counters[4], 48, "%u / %u", count(v.replaced), count(v.reconnects));
    snprintf(counters[5], 48, "%u / %u", count(s.dropped), count(s.cacheFailures + s.blitFailures + s.panFailures));
    pairValues(readings.system[3], v.cedarDecoded, v.cedarFallback, " 帧");
    pairValues(readings.system[4], v.reused, v.srMerged, " 帧");
    pairValues(readings.system[5], v.srRejected, v.srSkipped, " 帧");
}
}

void refreshMetrics(const DiagnosticSnapshot &s, uint64_t now)
{
    if (!collect)
    {
        if (readings.sampled)
            readings = {};
        return;
    }
    const auto &v = s.video;
    const bool continuous = readings.sampled && now >= readings.previous &&
        v.enabled == readings.old.enabled && v.decoded >= readings.old.decoded &&
        v.delivered >= readings.old.delivered;
    if (continuous && now - readings.previous < 1000)
        return;
    // Populate both pages at once so flipping pages neither waits for the
    // next report nor resets the rate calculation.
    memset(readings.video, 0, sizeof(readings.video));
    memset(readings.system, 0, sizeof(readings.system));
    pairValues(readings.system[0], s.boot.previewMs, s.boot.temperatureMs, " ms");
    pairValues(readings.system[1], s.system.busyPercent, s.system.processPercent, "", "%");
    pairValues(readings.system[2], s.system.availableKiB, s.system.rssKiB, " KiB");
    if (v.enabled)
        videoMetrics(s, continuous ? now - readings.previous : 0);
    readings.previous = now;
    readings.old = v;
    readings.sampled = true;
    if (metricsVisible())
        render();
}

void previewTone(const settingsStorage_t &s, unsigned &brightness, unsigned &contrast)
{
    brightness = s.imageBrightness;
    contrast = s.imageContrast;
    if (bypass())
        brightness = contrast = 50;
    else if (tuning())
    {
        const Field field = page().items[panel.cursor].field;
        if (field == Light)
            brightness = panel.draft;
        else if (field == Contrast)
            contrast = panel.draft;
    }
}

PreviewQuality previewQuality(const settingsStorage_t &s)
{
    if (bypass())
        return {};
    PreviewQuality q{s.previewScale, s.previewSpatial, s.previewTemporal, s.previewSharpness,
                     s.previewLocalContrast, s.previewSR};
    if (tuning())
    {
        switch (page().items[panel.cursor].field)
        {
        case Scale: q.scale = panel.draft; break;
        case LocalSpatial: q.spatial = panel.draft; break;
        case LocalTemporal: q.temporal = panel.draft; break;
        case Sharpness: q.sharpness = panel.draft; break;
        case LocalContrast: q.localContrast = panel.draft; break;
        case LiveSR: q.superResolution = panel.draft; break;
        default: break;
        }
    }
    return q;
}
} // namespace device
