// Headless LVGL test. Only the video start and battery sample providers are
// simulated. Advance the UI clock without waiting for hardware or wall time.
#include "my_main.h"
#include <cassert>
#include <cstring>

settingsStorage_t globalSettings{};
TemperatureSample uiTemperature{};
current_mode_t current_mode = MODE_MAINPAGE;
VideoPlayer videoPlayer;
static unsigned starts;
void VideoPlayer::start(const std::string &) { ++starts; }

static bool batteryValid, batteryCharging;
static int16_t batteryMv;
void PowerManager_watchBattery(bool) {}
bool PowerManager_getBattery(int16_t &mv, bool &charging)
{
    mv = batteryMv;
    charging = batteryCharging;
    return batteryValid;
}
void battery_card_check();

extern lv_obj_t *crosshairs_max_obj, *crosshairs_min_obj;
extern lv_obj_t *crosshairs_max, *crosshairs_min;
extern lv_obj_t *crosshairs_label_max, *crosshairs_label_min;

static uint32_t ticks = 1;
extern "C" uint32_t custom_tick_get() { return ticks; }

static void advance(unsigned ms)
{
    ticks += ms;
    lv_timer_handler();
    lv_obj_update_layout(lv_scr_act());
    lv_obj_update_layout(lv_layer_sys());
}

static lv_area_t rect(lv_obj_t *obj)
{
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a;
}

static bool shown(lv_obj_t *obj) { return !lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN); }

static bool inside(lv_area_t a)
{
    return 0 <= a.x1 && a.x1 < a.x2 && a.x2 < PreviewWidth &&
           0 <= a.y1 && a.y1 < a.y2 && a.y2 < PreviewHeight;
}

static bool apart(lv_area_t a, lv_area_t b)
{
    return a.x2 < b.x1 || a.x1 > b.x2 || a.y2 < b.y1 || a.y1 > b.y2;
}

static void boot()
{
    auto *screen = lv_scr_act();
    const auto children = lv_obj_get_child_cnt(screen);
    assert(waitboot_start_video() && starts == 1);
    assert(lv_obj_get_child_cnt(screen) == children);
    waitboot_scr_load(screen);
    assert(starts == 1 && lv_obj_get_child_cnt(screen) > children);
    auto *layer = lv_obj_get_child(screen, -1);
    auto *bar = lv_obj_get_child(layer, 1);
    assert(lv_obj_check_type(bar, &lv_bar_class));
    assert(waitboot_update(VideoLink::WaitingForUsb, false));
    advance(600);
    assert(lv_bar_get_value(bar) == 12 && inside(rect(bar)));
    assert(lv_obj_get_width(bar) == 220);
    assert(waitboot_update(VideoLink::OpeningStream, false));
    advance(300);
    assert(lv_bar_get_value(bar) == 58);
    advance(8000); // A slow server cannot finish the bar on elapsed time alone.
    assert(lv_bar_get_value(bar) == 58);
    assert(waitboot_update(VideoLink::StreamOpen, false));
    assert(lv_bar_get_value(bar) == 86);
    assert(waitboot_update(VideoLink::WaitingForUsb, false));
    assert(lv_bar_get_value(bar) == 12);
    assert(!waitboot_update(VideoLink::StreamOpen, true));
    advance(250);
    assert(lv_bar_get_value(bar) == 100);
    assert(!waitboot_update(VideoLink::StreamOpen, true));
    advance(300);
    assert(lv_obj_get_child_cnt(screen) == children);
    auto *later = lv_obj_create(screen);
    advance(31000); // A cancelled deletion must not fire on a later object.
    assert(lv_obj_is_valid(later));
    lv_obj_del(later);
    assert(waitboot_start_video() && starts == 2);
    waitboot_scr_load(screen);
    advance(600);
    assert(starts == 2 && lv_obj_get_child_cnt(screen) > children);
    advance(30000);
    assert(lv_obj_get_child_cnt(screen) == children);
    assert(!waitboot_update(VideoLink::StreamOpen, true));
    // A first frame may also arrive before the logo has faded out.
    waitboot_scr_load(screen);
    assert(!waitboot_update(VideoLink::StreamOpen, true));
    advance(550);
    assert(lv_obj_get_child_cnt(screen) == children);
}

static void markers()
{
    ui_crosshairs_create();
    globalSettings.enableMinValueDisplay = globalSettings.enableMaxValueDisplay = 1;
    uiTemperature.state = TemperatureState::Valid;
    auto &v = uiTemperature.value;
    v.minTemperature = -273.1f;
    v.maxTemperature = 3000;
    // Include coincident corners, marker half-widths, and adjacent label rows.
    const int xs[] = {0, 1, 6, 7, 8, 29, 49, 71, 107, 160, 210, 260, 291, 311, 312, 318, 319};
    const int ys[] = {0, 1, 7, 8, 11, 17, 23, 39, 56, 67, 120, 178, 215, 228, 231, 232, 238, 239};
    for (int x : xs) for (int y : ys) for (int x2 : xs) for (int y2 : ys)
    {
        v.MaxTemperaturePoint = {x / 319.f, y / 239.f};
        v.MinTemperaturePoint = {x2 / 319.f, y2 / 239.f};
        ++uiTemperature.sequence;
        ui_crosshairs_updatePos();
        lv_obj_update_layout(lv_scr_act());
        const auto high = rect(crosshairs_label_max), low = rect(crosshairs_label_min);
        const auto hot = rect(crosshairs_max), cold = rect(crosshairs_min);
        assert(hot.x1 + 7 == x && hot.y1 + 7 == y && cold.x1 + 7 == x2 && cold.y1 + 7 == y2);
        assert(inside(high) && inside(low) && apart(high, low));
        assert(apart(high, hot) && apart(high, cold) && apart(low, hot) && apart(low, cold));
    }
    printf("Checked %u pairs of temperature markers\n", uiTemperature.sequence);

    // A toggle, recovery or session change can arrive with the same sequence.
    globalSettings.enableMinValueDisplay = 0;
    ui_crosshairs_updateVisibility();
    assert(!shown(crosshairs_min_obj) && shown(crosshairs_max_obj));
    globalSettings.enableMinValueDisplay = 1;
    v.minTemperature = -25.1f;
    ui_crosshairs_updateVisibility();
    assert(shown(crosshairs_min_obj) && !strcmp(lv_label_get_text(crosshairs_label_min), "-25.1"));
    ++uiTemperature.session;
    v.maxTemperature = 14.4f;
    ui_crosshairs_updatePos();
    assert(!strcmp(lv_label_get_text(crosshairs_label_max), "14.4"));
    globalSettings.use4117Cursors = 1;
    ui_crosshairs_updatePos();
    assert(!shown(crosshairs_max_obj) && !shown(crosshairs_min_obj));
    globalSettings.use4117Cursors = 0;
    for (auto state : {TemperatureState::Stale, TemperatureState::Frozen,
                       TemperatureState::Idle, TemperatureState::Valid})
    {
        uiTemperature.state = state;
        ui_crosshairs_updatePos();
        assert(shown(crosshairs_max_obj) == (state == TemperatureState::Valid));
        assert(shown(crosshairs_min_obj) == (state == TemperatureState::Valid));
    }
}

static void batteryCard()
{
    current_mode = MODE_MAINMENU;
    ui_crosshairs_updatePos();
    assert(!shown(crosshairs_max_obj) && !shown(crosshairs_min_obj));
    battery_card_check();
    advance(1100);
    auto *card = lv_obj_get_child(lv_layer_sys(), -1);
    auto *label = lv_obj_get_child(card, 0);
    auto *icon = lv_obj_get_child(card, 1);
    assert(!strcmp(lv_label_get_text(label), "--.--V") && !shown(icon));
    assert(inside(rect(label)));
    batteryMv = 3892;
    batteryCharging = batteryValid = true;
    battery_card_check();
    advance(35);
    assert(!strcmp(lv_label_get_text(label), "3.89V") && shown(icon));
    assert(inside(rect(label)) && inside(rect(icon)) && apart(rect(label), rect(icon)));
    batteryValid = false;
    battery_card_check();
    advance(35);
    assert(!strcmp(lv_label_get_text(label), "--.--V") && !shown(icon));
    current_mode = MODE_MAINPAGE;
    battery_card_check();
    advance(200);
    current_mode = MODE_MAINMENU;
    battery_card_check();
    advance(1000);
    assert(inside(rect(label)));
}

int main()
{
    static lv_color_t pixels[PreviewWidth * PreviewHeight];
    static lv_disp_draw_buf_t buf;
    static lv_disp_drv_t drv;
    lv_init();
    lv_disp_draw_buf_init(&buf, pixels, nullptr, PreviewWidth * PreviewHeight);
    lv_disp_drv_init(&drv);
    drv.hor_res = PreviewWidth;
    drv.ver_res = PreviewHeight;
    drv.draw_buf = &buf;
    drv.flush_cb = [](lv_disp_drv_t *d, const lv_area_t *, lv_color_t *) { lv_disp_flush_ready(d); };
    auto *display = lv_disp_drv_register(&drv);
    assert(display);
    lv_obj_clear_flag(lv_scr_act(), LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(lv_layer_sys(), LV_OBJ_FLAG_SCROLLABLE);
    boot();
    markers();
    batteryCard();
    lv_disp_remove(display);
}
