#include "deviceTools.h"
#include "diagnosticLog.h"
#include <lvgl.h>
#include <algorithm>
#include <cassert>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

settingsStorage_t globalSettings{};
using device::Action;
static lv_color_t screen[240][320];
static lv_disp_t *display;

static void initDisplay()
{
    lv_init();
    static lv_color_t pixels[320 * 40];
    static lv_disp_draw_buf_t draw;
    static lv_disp_drv_t driver;
    lv_disp_draw_buf_init(&draw, pixels, nullptr, 320 * 40);
    lv_disp_drv_init(&driver);
    driver.hor_res = 320;
    driver.ver_res = 240;
    driver.draw_buf = &draw;
    driver.flush_cb = [](lv_disp_drv_t *d, const lv_area_t *area, lv_color_t *data) {
        assert(area->x1 >= 0 && area->x2 < 320 && area->y1 >= 0 && area->y2 < 240);
        const int width = area->x2 - area->x1 + 1;
        for (int y = area->y1; y <= area->y2; ++y, data += width)
            std::copy_n(data, width, screen[y] + area->x1);
        lv_disp_flush_ready(d);
    };
    display = lv_disp_drv_register(&driver);
    assert(display);
}

static bool inspect(lv_obj_t *obj, const char *text = nullptr)
{
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN))
        return false;
    if (lv_obj_check_type(obj, &lv_label_class))
    {
        lv_area_t a{}, parent{};
        lv_obj_get_coords(obj, &a);
        lv_obj_get_coords(lv_obj_get_parent(obj), &parent);
        if (a.x1 < parent.x1 || a.x2 > parent.x2 || a.y1 < parent.y1 || a.y2 > parent.y2)
        {
            std::fprintf(stderr, "Overflow [%d,%d..%d,%d] %s\n", a.x1, a.y1, a.x2, a.y2, lv_label_get_text(obj));
            std::abort();
        }
        return text && !std::strcmp(lv_label_get_text(obj), text);
    }
    // A long selected value must also leave its name visible in the same row.
    if (lv_obj_get_child_cnt(obj) == 2)
    {
        auto *name = lv_obj_get_child(obj, 0), *value = lv_obj_get_child(obj, 1);
        if (lv_obj_check_type(name, &lv_label_class) && lv_obj_check_type(value, &lv_label_class))
        {
            lv_area_t a{}, b{};
            lv_obj_get_coords(name, &a);
            lv_obj_get_coords(value, &b);
            if (a.x2 >= b.x1)
            {
                std::fprintf(stderr, "Overlap [%d >= %d] %s | %s\n", a.x2, b.x1,
                             lv_label_get_text(name), lv_label_get_text(value));
                std::abort();
            }
        }
    }
    bool found = false;
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(obj); ++i)
        found |= inspect(lv_obj_get_child(obj, i), text);
    return found;
}

static void render(const char *name = nullptr)
{
    lv_refr_now(display);
    inspect(lv_layer_sys());
    const char *dir = std::getenv("THERMAL_PANEL_SCREENSHOTS");
    if (!dir || !name)
        return;
    FILE *file = std::fopen((std::string(dir) + "/" + name + ".ppm").c_str(), "wb");
    assert(file);
    std::fprintf(file, "P6\n320 240\n255\n");
    for (const auto &line : screen)
        for (const auto &p : line)
        {
            const unsigned char rgb[] = {p.ch.red, p.ch.green, p.ch.blue};
            assert(std::fwrite(rgb, 1, sizeof(rgb), file) == sizeof(rgb));
        }
    assert(std::fclose(file) == 0);
}


static void act(int steps = 0, bool enter = false, bool back = false, bool quit = false,
                Action expected = Action::None)
{
    assert(device::input(steps, enter, back, quit) == expected);
    render();
}
static void press(Action expected = Action::None) { act(0, true, false, false, expected); }
static void cancel() { act(0, false, true); }
static void check(const char *value) { assert(inspect(lv_layer_sys(), value)); }

static void localQuality()
{
    auto &s = globalSettings;
    s.imageBrightness = 39;
    s.imageContrast = 65;
    const auto tone = [&](unsigned expectedB, unsigned expectedC) {
        unsigned b, c;
        device::previewTone(s, b, c);
        assert(b == expectedB && c == expectedC);
    };
    const auto all = [&](unsigned sr) {
        const auto q = device::previewQuality(s);
        assert(q.scale == 2 && q.spatial == 3 && q.temporal == 3 && q.sharpness == 3 &&
               q.localContrast == 3 && q.superResolution == sr);
        tone(39, 65);
    };
    const auto bypass = [&] {
        assert(!device::coversPreview());
        const auto q = device::previewQuality(s);
        assert(!q.scale && !q.spatial && !q.temporal && !q.sharpness && !q.localContrast &&
               !q.superResolution);
        tone(50, 50);
    };
    const auto background = lv_color_hex(0x5f294d);
    lv_obj_set_style_bg_color(lv_scr_act(), background, 0);
    device::open();
    press();
    check("预览调节");
    act(2);
    press();
    check("本机画质");
    const unsigned PreviewQuality::*fields[] = {
        &PreviewQuality::scale, &PreviewQuality::spatial, &PreviewQuality::temporal,
        &PreviewQuality::sharpness, &PreviewQuality::localContrast
    };
    for (unsigned i = 0; i < 5; ++i)
    {
        const auto last = s;
        press();
        assert(!device::coversPreview() && screen[90][160].full == background.full);
        act(INT_MAX);
        const unsigned high = i ? 3 : 2;
        tone(39, 65);
        assert(device::previewQuality(s).*fields[i] == high);
        assert(!std::memcmp(&s, &last, sizeof(s)));
        act(0, true, true);
        assert(device::coversPreview() && device::previewQuality(s).*fields[i] == 0);
        press();
        act(1);
        assert(device::previewQuality(s).*fields[i] == 1);
        act(1);
        assert(device::previewQuality(s).*fields[i] == 2);
        act(1);
        press(Action::Save);
        assert(device::previewQuality(s).*fields[i] == high);
        act(1);
    }
    all(0);
    render("quality");
    press(); // Compare is also available directly after the five local controls.
    bypass();
    act(-1);
    all(0);
    cancel();
    assert(device::coversPreview());
    cancel(); // Return to the original row in View.
    check("03 / 06");
    check("预览调节");
    act(1);
    press();
    act(1);
    all(1);
    assert(!s.previewSR);
    press(Action::Save);
    assert(s.previewSR == 1);
    act(1);
    press();
    act(INT_MAX);
    check("<  四帧  >");
    assert(!s.photoSR && device::coversPreview());
    press(Action::Save);
    assert(s.photoSR == 1);
    render("preview-settings");
    s.preserveUI = 1;
    act(1);
    act(-1);
    check("四帧 (暂停)");
    check("需关闭照片保留UI才能拍照超分");
    press();
    act(-1);
    press(Action::Save);
    assert(!s.photoSR && s.preserveUI);
    s.preserveUI = 0;
    act(1);
    const auto saved = s;
    press();
    check("模组原图    旋转切换    F2 返回");
    bypass();
    act(1);
    check("当前画质    旋转切换    F2 返回");
    all(1);
    act(-1);
    bypass();
    press();
    assert(device::coversPreview());
    all(1);
    press();
    bypass();
    act(1, true, false, true, Action::Close);
    all(1);
    assert(!std::memcmp(&s, &saved, sizeof(s)));

    // F3 cancels an in-flight adjustment at any depth without storing it.
    device::open();
    press();
    act(2);
    press();
    press();
    act(INT_MIN);
    assert(!device::previewQuality(s).scale && s.previewScale == 2);
    act(0, true, false, true, Action::Close);
    all(1);
    puts("PASS local filtering drafts, preserved camera settings, temporary A/B and RAW capture guard");
}

int main()
{
    initDisplay();
    auto &s = globalSettings;
    s.imageBrightness = s.imageContrast = 50;
    s.noiseSpatial = s.noiseTemporal = s.detailStrength = 50;
    s.highLimitC = 70;
    device::open();
    device::open();
    render("tools");
    check("高级设置");
    assert(device::coversPreview());
    press();
    check("预览调节");
    press();
    assert(!device::coversPreview());
    act(7);
    unsigned b, c;
    device::previewTone(s, b, c);
    assert(b == 57 && c == 50 && s.imageBrightness == 50);
    act(1, true, true); // Back takes priority over Enter and a simultaneous turn.
    device::previewTone(s, b, c);
    assert(b == 50 && c == 50 && device::coversPreview());
    act(1);
    press();
    act(-3);
    press(Action::Save);
    assert(s.imageContrast == 47);
    cancel();
    act(1);
    press();
    check("模组图像");
    press();
    act(INT_MAX);
    render("noise");
    press(Action::Save);
    assert(s.noiseMode == 3);
    for (unsigned i = 1; i < 5; ++i)
    {
        act(1);
        press();
        act(2);
        press(Action::Save);
    }
    assert(s.noiseSpatial == 52 && s.noiseTemporal == 52 && s.detailMode == 2 && s.detailStrength == 52);
    cancel();
    act(1);
    press();
    press();
    act(1);
    press(Action::Save);
    assert(s.enableHighAlarm);
    act(1);
    press();
    act(INT_MIN);
    press(Action::Save);
    assert(s.highLimitC == 1);
    act(1);
    press();
    act(1);
    press(Action::Save);
    act(1);
    press();
    act(INT_MAX);
    press();
    assert(!s.lowLimitC);
    act(1);
    press();
    act(1);
    press(Action::Save);
    assert(s.showPeak);
    s.highLimitC = 70;
    s.lowLimitC = -10;
    act(1);
    act(-1);
    render("alerts");
    act(1);
    press(Action::ResetPeak);
    check("已重置峰值");
    cancel();
    act(1);
    press();
    act(1);
    press(Action::Save);
    assert(s.recordTemperature);
    act(1);
    press();
    check("节能与电池");
    press();
    act(2);
    press(Action::Save);
    assert(s.dimSeconds == 30);
    act(1);
    press();
    act(1);
    press(Action::Save);
    assert(s.offSeconds == 60);
    act(1);
    press();
    act(24);
    act(21);
    press(Action::Save);
    assert(s.warnMv == 3200);
    act(1);
    render("power");
    press();
    act(24);
    act(24);
    press();
    assert(!s.shutdownMv);
    check("确认启用低压自动关机");
    cancel();
    assert(!s.shutdownMv);
    press();
    act(24);
    act(24);
    press();
    press(Action::Save);
    assert(s.shutdownMv == s.warnMv);
    cancel();
    act(1);
    press();
    check("诊断与备份");
    render("service");
    assert(!device::statsRequested());
    press();
    assert(device::metricsVisible() && !device::coversPreview() && device::statsRequested());
    check("LIVE  1 / 2");
    act(1);
    check("LIVE  2 / 2");
    check("--");
    DiagnosticSnapshot stats{};
    stats.boot.previewMs = 0;
    stats.system.processPercent = 0;
    stats.system.availableKiB = 0;
    device::refreshMetrics(stats, 800);
    render();
    check("0 / -- ms");
    check("-- / 0%");
    check("0 / -- KiB");
    check("--");
    stats.video.enabled = true;
    device::refreshMetrics(stats, 1000);
    render();
    check("0 / 0 帧");
    press();
    check("LIVE  1 / 2");
    stats.video.decoded = stats.video.converted = stats.video.delivered = 25;
    stats.video.decodeUs = 25000;
    stats.video.convertUs = 50000;
    stats.video.deliveryUs = 215000;
    stats.video.maxDeliveryUs = 29000;
    stats.sampling.requests = 10;
    stats.sampling.elapsedMs = 75;
    stats.boot.previewMs = 820;
    stats.boot.temperatureMs = 1180;
    stats.system.busyPercent = 53;
    stats.system.processPercent = 86;
    stats.system.availableKiB = 61340;
    stats.system.rssKiB = 16920;
    stats.video.cedarDecoded = 20;
    stats.video.cedarFallback = 3;
    stats.video.reused = 2;
    stats.video.srMerged = 8;
    stats.video.srRejected = 4;
    stats.video.srSkipped = 1;
    device::refreshMetrics(stats, 2000);
    render("statistics");
    check("25.0 / 25.0 fps");
    check("1.0 / 2.0 ms");
    check("8.6 / 29.0 ms");
    act(-1);
    assert(device::metricsVisible() && !device::coversPreview() && device::statsRequested());
    render("system-stats");
    check("LIVE  2 / 2");
    check("820 / 1180 ms");
    check("53% / 86%");
    check("61340 / 16920 KiB");
    check("20 / 3 帧");
    check("2 / 8 帧");
    check("4 / 1 帧");
    press();
    check("25.0 / 25.0 fps");
    act(INT_MIN);
    check("LIVE  2 / 2");
    stats.video.decoded = stats.video.converted = stats.video.delivered = UINT32_MAX;
    stats.video.decodeUs = stats.video.convertUs = stats.video.maxDeliveryUs = UINT64_MAX;
    stats.dropped = stats.panFailures = stats.sampling.timeouts = UINT32_MAX;
    stats.boot.previewMs = stats.boot.temperatureMs = INT64_MAX;
    stats.system.busyPercent = stats.system.processPercent = INT_MAX;
    stats.system.availableKiB = stats.system.rssKiB = INT_MAX;
    stats.video.cedarDecoded = stats.video.cedarFallback = stats.video.reused = UINT64_MAX;
    stats.video.srMerged = stats.video.srRejected = stats.video.srSkipped = UINT64_MAX;
    device::refreshMetrics(stats, 2999);
    render();
    check("820 / 1180 ms");
    device::refreshMetrics(stats, 3500);
    render();
    check("999999+ / 999999+ 帧");
    press();
    check("LIVE  1 / 2");
    act(1);
    cancel();
    assert(!device::metricsVisible() && device::statsRequested());
    press();
    check("LIVE  1 / 2");
    press();
    act(0, false, false, true, Action::Close);
    assert(!device::metricsVisible() && device::statsRequested());
    device::open();
    act(-1);
    press();
    check("诊断与备份");
    act(1);
    press();
    act(-1);
    press();
    assert(!device::statsRequested());
    act(1);
    press(Action::Export);
    act(1);
    press();
    cancel();
    press();
    press(Action::Backup);
    act(1);
    press();
    act(1);
    press();
    press(Action::Restore);
    act(1);
    press();
    check("应用版本");
    act(0, false, false, true, Action::Close);
    for (int i = 0; i < 25; ++i)
    {
        device::open();
        press();
        press();
        act(INT_MIN);
        act(0, true, false, true, Action::Close);
        assert(!device::coversPreview() && s.imageBrightness == 50);
    }
    localQuality();
    device::open();
    press();
    act(-1);
    press();
    assert(!device::previewQuality(s).scale);
    lv_disp_remove(display);
    assert(!device::coversPreview() && device::previewQuality(s).scale == s.previewScale);
    puts("PASS tool pages, label bounds, preview drafts, thresholds, actions and close priority");
}
