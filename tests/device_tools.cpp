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
    DiagnosticSnapshot stats{};
    stats.video.enabled = true;
    device::refreshMetrics(stats, 1000);
    stats.video.decoded = stats.video.converted = stats.video.delivered = 25;
    stats.video.decodeUs = 25000;
    stats.video.convertUs = 50000;
    stats.video.deliveryUs = 215000;
    stats.video.maxDeliveryUs = 29000;
    stats.sampling.requests = 10;
    stats.sampling.elapsedMs = 75;
    device::refreshMetrics(stats, 2000);
    render("statistics");
    check("25.0 / 25.0 fps");
    check("1.0 / 2.0 ms");
    check("8.6 / 29.0 ms");
    stats.video.decoded = stats.video.converted = stats.video.delivered = UINT32_MAX;
    stats.video.decodeUs = stats.video.convertUs = stats.video.maxDeliveryUs = UINT64_MAX;
    stats.dropped = stats.panFailures = stats.sampling.timeouts = UINT32_MAX;
    device::refreshMetrics(stats, 3500);
    render();
    cancel();
    assert(!device::metricsVisible() && device::statsRequested());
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
    device::open();
    lv_disp_remove(display);
    assert(!device::coversPreview());
    puts("PASS tool pages, label bounds, preview drafts, thresholds, actions and close priority");
}
