// Run the production encoder callback and control loop on a memory display.
// Inject only the events normally produced by the two Linux input threads.
#ifndef LV_CONF_INCLUDE_SIMPLE
#define LV_CONF_INCLUDE_SIMPLE
#endif
#include "../src/myHAL.cpp"
#undef GALLERY_PATH
#define GALLERY_PATH "."
#include "../src/ui/menu/gallery.cpp"
#define TJE_IMPLEMENTATION
#include "utils/tiny_jpeg.h"
#include <cassert>
#include <cstring>

static uint32_t ticks = 1;
extern "C" uint32_t custom_tick_get() { return ticks; }
static unsigned photos, resets, calibrations, saves;
settingsStorage_t globalSettings{};
CameraWorker cameraWorker;
void CameraWorker::requestSettingsSave(const settingsStorage_t &) { ++saves; }
void CameraWorker::requestCalibration() { ++calibrations; }
void settings_default() { ++resets; }
void camera_take_photo_from_stream() { ++photos; }
void camera_ui_update() {}
void camera_record_toggle_dump_stream() { assert(false); }
bool camera_media_busy() { return false; }
void camera_notice(const char *) { assert(false); }
void refresh_poweroff_key() {}
void battery_card_check() {}
void ui_crosshairs_updateVisibility() {}
void widget_graph_updateSettings() {}
void Backlight_set(int) {}
void Backlight_step(int) {}

// HAL::init is never run in this test. Keep the board driver out of the link.
void settings_load() { abort(); }
void PowerManager_init() { abort(); }
void Backlight_init() { abort(); }
bool sunxifb_init(uint32_t) { abort(); }
void sunxifb_exit() { abort(); }
void sunxifb_flush(lv_disp_drv_t *, const lv_area_t *, lv_color_t *) { abort(); }
void sunxifb_get_sizes(uint32_t *, uint32_t *) { abort(); }
void *sunxifb_alloc(size_t, char *) { abort(); }
void sunxifb_free(void **, char *) { abort(); }

static void advance(uint32_t ms = 25)
{
    ticks += ms;
    lv_timer_handler();
    lv_obj_update_layout(lv_layer_sys());
}

static void key(int index)
{
    events[index] = true;
    pollControls(nullptr);
}

static void rotate(int steps)
{
    encoder_new_move = steps;
    advance();
    pollControls(nullptr);
}

static void enter(bool pollWhileDown = true)
{
    events[3] = true;
    encoder_pressed = true;
    advance();
    if (pollWhileDown)
        pollControls(nullptr);
    encoder_pressed = false;
    advance();
    pollControls(nullptr);
}

static void checkGroup(current_mode_t mode, unsigned size)
{
    auto *group = lv_group_get_default();
    assert(current_mode == mode && lv_group_get_obj_count(group) == size);
    assert((lv_group_get_focused(group) != nullptr) == (size != 0));
    assert(!lv_group_get_editing(group));
}

static void openMenu()
{
    key(1);
    checkGroup(MODE_MAINMENU, 3);
    assert(lv_obj_get_index(lv_group_get_focused(lv_group_get_default())) == 0);
}

static void checkMenus()
{
    openMenu();
    advance(600);
    rotate(1);
    key(1);
    checkGroup(MODE_MAINPAGE, 0);
    advance(75);
    openMenu(); // Reopen while the previous close animation is still running.
    rotate(1);
    enter();
    checkGroup(MODE_CAMERA_SETTINGS, 8);
    auto *oldCheckbox = lv_group_get_focused(lv_group_get_default());
    enter();
    assert(globalSettings.enableMaxValueDisplay);
    key(1);
    checkGroup(MODE_MAINPAGE, 0);
    advance(250);
    assert(lv_obj_is_valid(oldCheckbox) && !lv_obj_get_group(oldCheckbox));
    enter();
    assert(photos == 1 && globalSettings.enableMaxValueDisplay && saves == 1);

    openMenu();
    rotate(2);
    enter();
    checkGroup(MODE_SYSTEM_SETTINGS, 5);
    enter();
    assert(calibrations == 1);
    rotate(1);
    for (int i = 0; i < 3; ++i)
        enter();
    auto *reset = lv_group_get_focused(lv_group_get_default());
    assert(!strcmp(lv_label_get_text(lv_obj_get_child(reset, 0)), "再按1次后恢复"));
    key(1);
    checkGroup(MODE_MAINPAGE, 0);
    advance(250);
    assert(lv_obj_is_valid(reset) && !lv_obj_get_group(reset));
    enter();
    assert(photos == 2 && saves == 2 && !resets);

    // A held button must not select the first item on the next page.
    openMenu();
    events[3] = true;
    encoder_pressed = true;
    advance();
    key(1);
    openMenu();
    encoder_pressed = false;
    advance();
    pollControls(nullptr);
    checkGroup(MODE_MAINMENU, 3);
    rotate(1);
    enter();
    rotate(5);
    enter();
    assert(lv_group_get_editing(lv_group_get_default())); // Chart interval roller.
    key(1);
    checkGroup(MODE_MAINPAGE, 0);
}

static void checkGallery()
{
    uint8_t pixels[8 * 8 * 3]{};
    assert(tje_encode_to_file("CAP00000.jpeg", 8, 8, 3, pixels));
    openMenu();
    enter();
    checkGroup(MODE_GALLERY, 0);
    for (int i = 0; i < 2000 && (current_state != GALLERY_STATE_LIST || dirty[centerObject()]); ++i)
    {
        advance();
        usleep(1000);
    }
    assert(current_state == GALLERY_STATE_LIST && !dirty[centerObject()]);
    key(2);
    checkGroup(MODE_GALLERY, 1);
    key(1);
    checkGroup(MODE_GALLERY, 0);
    key(2);
    enter();
    assert(deleteButton && access("CAP00000.jpeg", F_OK) == 0);
    // The release deletes the last photo before the next control tick.
    // The same Enter press must not take a new photo on the main page.
    enter(false);
    checkGroup(MODE_MAINPAGE, 0);
    assert(photos == 2 && access("CAP00000.jpeg", F_OK) != 0);
    enter();
    assert(photos == 3);
    stopGallery();
}

int main()
{
    char path[] = "/tmp/lithermal-menu-XXXXXX";
    assert(mkdtemp(path) && chdir(path) == 0);
    lv_init();
    static lv_color_t pixels[PreviewWidth * PreviewHeight];
    static lv_disp_draw_buf_t buf;
    static lv_disp_drv_t display;
    lv_disp_draw_buf_init(&buf, pixels, nullptr, PreviewWidth * PreviewHeight);
    lv_disp_drv_init(&display);
    display.hor_res = PreviewWidth;
    display.ver_res = PreviewHeight;
    display.draw_buf = &buf;
    display.flush_cb = [](lv_disp_drv_t *d, const lv_area_t *, lv_color_t *) { lv_disp_flush_ready(d); };
    auto *screen = lv_disp_drv_register(&display);
    assert(screen);
    static lv_indev_drv_t input;
    lv_indev_drv_init(&input);
    input.type = LV_INDEV_TYPE_ENCODER;
    input.read_cb = encoder_read;
    encoderInput = lv_indev_drv_register(&input);
    assert(encoderInput);
    auto *group = lv_group_create();
    lv_group_set_default(group);
    lv_indev_set_group(encoderInput, group);
    checkMenus();
    checkGallery();
    advance(1200);
    pollControls(nullptr);
    advance(1200);
    checkGroup(MODE_MAINPAGE, 0);
    lv_group_del(group);
    lv_indev_delete(encoderInput);
    lv_disp_remove(screen);
    assert(chdir("/") == 0 && rmdir(path) == 0);
    puts("PASS menu focus, editing, held Enter, camera and gallery deletion");
}
