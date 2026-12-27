// The backlight code sees only these two fakes. There is no system-call
// fallback, even for an unexpected path or command.
#include "my_main.h"
#include "powerPolicy.h"
#include <cassert>
#include <cerrno>
#include <cstring>
#include <sys/ioctl.h>
#include <termios.h>

static int displayOpen(const char *, int, int);
static int displayIoctl(int, unsigned long, unsigned long *);
#define open displayOpen
#define ioctl displayIoctl
#include "../src/Backlight.cpp"
#undef ioctl
#undef open

settingsStorage_t globalSettings{};
current_mode_t current_mode = MODE_MAINPAGE;
void PowerManager_watchBattery(bool) { abort(); }
bool PowerManager_getBattery(int16_t &, bool &) { abort(); }

static uint32_t ticks = 1;
extern "C" uint32_t custom_tick_get() { return ticks; }
static unsigned opened, writes, sliderCalls;
static unsigned flushes;
static lv_color_t frame[PreviewHeight][PreviewWidth];
static int brightness;
static bool failWrite;
void ui_brightnessSlider_create() {}
void ui_brightnessSlider_show(int) { ++sliderCalls; }

static int displayOpen(const char *path, int flags, int)
{
    assert(!strcmp(path, "/dev/disp") && (flags & O_RDWR));
    ++opened;
    return 4095;
}

static int displayIoctl(int fd, unsigned long command, unsigned long *values)
{
    assert(fd == 4095 && values[0] == 0);
    if (command == DISP_LCD_GET_BRIGHTNESS)
        return brightness;
    assert(command == DISP_LCD_SET_BRIGHTNESS && values[1] <= 255);
    ++writes;
    if (failWrite)
    {
        errno = EIO;
        return -1;
    }
    brightness = values[1];
    return 0;
}

static void advance(unsigned ms)
{
    ticks += ms;
    lv_timer_handler();
    lv_obj_update_layout(lv_layer_sys());
}

static void backlight()
{
    brightness = gamma_lut[180];
    globalSettings.brightness = 200;
    Backlight_init();
    assert(opened == 1 && brightnessTimer);
    advance(30);
    assert(sliderCalls && brightness > gamma_lut[180] && brightness < gamma_lut[200]);
    sliderCalls = 0;
    Backlight_apply(ScreenMode::Dim);
    advance(1000); // An interrupted fade must not brighten the LCD again.
    assert(brightness == gamma_lut[100] && globalSettings.brightness == 200 && !sliderCalls);
    Backlight_apply(ScreenMode::Off);
    advance(1000);
    assert(!brightness && globalSettings.brightness == 200 && !sliderCalls);

    const unsigned before = writes;
    failWrite = true;
    Backlight_apply(ScreenMode::Normal);
    assert(!brightness && writes == before + 1);
    failWrite = false;
    advance(499);
    Backlight_apply(ScreenMode::Normal);
    assert(!brightness && writes == before + 1);
    advance(1);
    Backlight_apply(ScreenMode::Normal);
    assert(brightness == gamma_lut[200] && writes == before + 2);
    advance(2000);
    Backlight_apply(ScreenMode::Normal);
    assert(writes == before + 2 && globalSettings.brightness == 200 && !sliderCalls);
    Backlight_step(-1);
    advance(30);
    assert(globalSettings.brightness == 192 && sliderCalls && brightness < gamma_lut[200]);
    puts("PASS dim and blank interrupt fades, transient wake failure retries once, user adjustment resumes");
}

static lv_obj_t *expectLabel(const char *text)
{
    advance(1);
    assert(lv_obj_get_child_cnt(lv_layer_sys()) == 1);
    auto *label = lv_obj_get_child(lv_layer_sys(), 0);
    assert(!lv_obj_has_flag(label, LV_OBJ_FLAG_HIDDEN) && !strcmp(lv_label_get_text(label), text));
    lv_area_t area;
    lv_obj_get_coords(label, &area);
    assert(area.x1 >= 0 && area.x1 < area.x2 && area.x2 < PreviewWidth);
    assert(area.y1 >= 0 && area.y1 < area.y2 && area.y2 < PreviewHeight);
    return label;
}

static void coverWarning(const PowerState &state, lv_obj_t *label)
{
    lv_area_t area;
    lv_obj_get_coords(label, &area);
    assert(area.y1 == (state.countdown ? 28 : 3));
    assert(area.y2 < (state.countdown ? 78 : 36));
    const auto &corner = frame[area.y1 + 1][area.x1 + 1];
    const auto red = lv_color_hex(0x921c16).full;
    lv_refr_now(nullptr);
    assert(corner.full == red);

    // Model opening the opaque tools panel after a low reading. The very
    // next poll must restore the warning without waiting for a new value.
    auto *cover = lv_obj_create(lv_layer_sys());
    lv_obj_remove_style_all(cover);
    lv_obj_set_size(cover, PreviewWidth, PreviewHeight);
    lv_obj_set_style_bg_color(cover, lv_color_hex(0x0b141f), 0);
    lv_obj_set_style_bg_opa(cover, LV_OPA_COVER, 0);
    lv_refr_now(nullptr);
    assert(corner.full != red);
    battery_power_status(state);
    lv_refr_now(nullptr);
    assert(lv_obj_get_child(lv_layer_sys(), -1) == label && corner.full == red);

    const unsigned before = flushes;
    for (int i = 0; i < 40; ++i)
        battery_power_status(state);
    lv_refr_now(nullptr);
    assert(flushes == before);
    lv_obj_del(cover);
}

static void warnings()
{
    Backlight_set(0);
    battery_power_status({});
    assert(!lv_obj_get_child_cnt(lv_layer_sys()));
    for (int visit = 0; visit < 20; ++visit)
    {
        PowerState state{ScreenMode::Alert, true, 15, false};
        Backlight_apply(state.screen);
        assert(brightness > 0 && !globalSettings.brightness);
        for (; state.countdown; --state.countdown)
        {
            char text[64];
            snprintf(text, sizeof(text), "LOW BATTERY   OFF IN %u s\nPress any key to cancel", unsigned(state.countdown));
            battery_power_status(state);
            auto *label = expectLabel(text);
            if (!visit && state.countdown == 15)
                coverWarning(state, label);
            if (state.countdown == 8)
            {
                // Rebuild while the same second is still on screen.
                lv_obj_del(label);
                battery_power_status(state);
                expectLabel(text);
            }
        }
        Backlight_apply(ScreenMode::Normal);
        battery_power_status(state);
        auto *label = expectLabel("LOW BATTERY");
        if (!visit)
            coverWarning(state, label);
        assert(!brightness && !globalSettings.brightness);
        battery_power_status({});
        assert(lv_obj_has_flag(label, LV_OBJ_FLAG_HIDDEN));
        lv_obj_del(label);
    }
    puts("PASS 20 low-voltage countdowns, visible bounds, label recreation, cancellation and brightness restore");
}

int main()
{
    static lv_color_t pixels[PreviewWidth * PreviewHeight];
    static lv_disp_draw_buf_t buf;
    static lv_disp_drv_t driver;
    lv_init();
    lv_disp_draw_buf_init(&buf, pixels, nullptr, PreviewWidth * PreviewHeight);
    lv_disp_drv_init(&driver);
    driver.hor_res = PreviewWidth;
    driver.ver_res = PreviewHeight;
    driver.draw_buf = &buf;
    driver.flush_cb = [](lv_disp_drv_t *d, const lv_area_t *a, lv_color_t *pixels) {
        ++flushes;
        for (int y = a->y1; y <= a->y2; ++y)
            for (int x = a->x1; x <= a->x2; ++x)
                frame[y][x] = *pixels++;
        lv_disp_flush_ready(d);
    };
    auto *display = lv_disp_drv_register(&driver);
    assert(display);
    backlight();
    warnings();
    lv_timer_del(brightnessTimer);
    lv_disp_remove(display);
}
