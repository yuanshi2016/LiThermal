// Run the production encoder callback and control loop on a memory display.
// Inject only the events normally produced by the two Linux input threads.
#ifndef LV_CONF_INCLUDE_SIMPLE
#define LV_CONF_INCLUDE_SIMPLE
#endif
#include "../src/myHAL.cpp"
#include "thermalPanel.h"
#undef GALLERY_PATH
#define GALLERY_PATH "."
#include "../src/ui/menu/gallery.cpp"
#define TJE_IMPLEMENTATION
#include "utils/tiny_jpeg.h"
#include <cassert>
#include <cstring>

static uint32_t ticks = 1;
extern "C" uint32_t custom_tick_get() { return ticks; }
static unsigned photos, resets, calibrations, saves, peakResets;
settingsStorage_t globalSettings{};
CameraWorker cameraWorker;
void CameraWorker::requestSettingsSave(const settingsStorage_t &) { ++saves; }
void CameraWorker::requestCalibration() { ++calibrations; }
void settings_default() { ++resets; }
void camera_take_photo_from_stream() { ++photos; }
void camera_ui_update() {}
void camera_reset_peak() { ++peakResets; }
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

static void holdEncoder()
{
    events[3] = true;
    encoder_pressed = true;
    advance();
}

static void releaseEncoder()
{
    encoder_pressed = false;
    advance();
    pollControls(nullptr);
}

static void enter(bool pollWhileDown = true)
{
    holdEncoder();
    if (pollWhileDown)
        pollControls(nullptr);
    releaseEncoder();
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
    holdEncoder();
    pollControls(nullptr);
    events[1] = true; // Cancel the final reset before LVGL processes release.
    releaseEncoder();
    checkGroup(MODE_MAINPAGE, 0);
    advance(250);
    assert(lv_obj_is_valid(reset) && !lv_obj_get_group(reset));
    enter();
    assert(photos == 2 && saves == 2 && !resets);

    // A held button must not select the first item on the next page.
    openMenu();
    holdEncoder();
    key(1);
    openMenu();
    releaseEncoder();
    checkGroup(MODE_MAINMENU, 3);
    rotate(1);
    enter();
    rotate(5);
    enter();
    assert(lv_group_get_editing(lv_group_get_default())); // Chart interval roller.
    key(1);
    checkGroup(MODE_MAINPAGE, 0);
}

template<typename Ready>
static void waitGallery(Ready ready)
{
    for (int i = 0; i < 2000 && !ready(); ++i)
    {
        advance();
        usleep(1000);
    }
    assert(ready());
    checkGroup(MODE_GALLERY, 0);
}

static void waitCard(int id)
{
    assert(!review.visible() && !deleteButton);
    waitGallery([] { return current_state == GALLERY_STATE_LIST && !dirty[centerObject()]; });
    assert(image_src_id[centerObject()] == id);
}

static void writeRaw(const char *path, float temperature)
{
    uint32_t bits;
    std::memcpy(&bits, &temperature, sizeof(bits));
    std::string raw(thermal::RawBytes, '\0');
    for (size_t i = 0; i < raw.size(); ++i)
        raw[i] = char(bits >> ((i % 4) * 8));
    FILE *file = std::fopen(path, "wb");
    assert(file && std::fwrite(raw.data(), 1, raw.size(), file) == raw.size());
    assert(std::fclose(file) == 0);
}

static void checkPanel(int x, int y)
{
    checkGroup(MODE_GALLERY, 0);
    assert(current_state == GALLERY_STATE_FULLSCREEN && fullscreen && !deleteButton);
    assert(review.visible() && !review.exporting());
    const auto region = thermal::panelRegion();
    assert(region.x == x && region.y == y && region.w == 32 && region.h == 24);
}

static void openRaw()
{
    enter();
    waitGallery([] { return fullscreen && !playing; });
    assert(!review.visible() && lv_obj_get_child_cnt(fullscreen) == 1);
    assert(!strcmp(lv_label_get_text(lv_obj_get_child(fullscreen, 0)), "F3  RAW"));
    key(2);
}

static void checkReview()
{
    openRaw();
    checkPanel(64, 48);
    // One burst advances focus just once, but all detents reach the edited axis.
    rotate(8);
    enter(false);
    rotate(-5);
    checkPanel(64, 43);
    rotate(30);
    checkPanel(64, 51);
    key(1);
    checkPanel(64, 48);
    rotate(-8);
    enter();
    rotate(6);
    enter();
    checkPanel(70, 48);
    enter();
    rotate(-3);
    checkPanel(67, 48);
    events[1] = true;
    enter(); // F2 and Enter in a single HAL tick must undo the uncommitted edit.
    checkPanel(70, 48);
    enter();
    rotate(-8);
    checkPanel(62, 48);
    events[2] = true;
    key(1); // Simultaneous F2 and F3 also favor Undo.
    checkPanel(70, 48);

    for (int i = 0; i < 4; ++i)
        rotate(8);
    enter(); // Set reference and reopen with the committed rectangle.
    assert(review.baseline() && review.baseline()->source.id == 2);
    checkPanel(70, 48);
    enter();
    rotate(3);
    checkPanel(73, 48);
    key(2); // Leaving via F3 must not carry a tentative edit to the next photo.
    assert(!review.visible() && fullscreen && !deleteButton);
    key(2);
    checkPanel(70, 48);
    key(1);
    assert(!review.visible() && fullscreen);
    key(1);
    waitCard(2);

    rotate(8);
    waitCard(1);
    openRaw();
    checkPanel(70, 48);
    for (int i = 0; i < 5; ++i)
        rotate(8);
    enter(); // Compare requires a second, distinct press.
    assert(!thermal::panelComparing());
    key(1);
    checkPanel(70, 48);
    assert(!thermal::panelComparing());
    enter(false);
    assert(!thermal::panelComparing());
    enter();
    assert(thermal::panelComparing());
    key(1);
    assert(!review.visible() && !thermal::panelComparing() && fullscreen);
    enter();
    waitCard(1);
    rotate(-8);
    waitCard(2);
    assert(photos == 2 && !resets);
    puts("PASS HAL RAW navigation, fast turns, apply, F2 undo, matched-view confirmation and exit");
}

static void checkDeleteCancellation()
{
    key(2);
    checkGroup(MODE_GALLERY, 1);
    // Close and reopen between encoder samples. Even if the hardware has
    // already gone up, the next LVGL release belongs to the previous button.
    for (bool released : {false, true})
    {
        holdEncoder();
        pollControls(nullptr);
        if (released)
            encoder_pressed = false;
        key(1);
        waitCard(2);
        key(2);
        releaseEncoder();
        assert(deleteButton && !strcmp(lv_label_get_text(lv_obj_get_child(deleteButton, 0)), "删除"));
    }
    key(1);
    waitCard(2);

    // The encoder timer may run first after F2, F3 or a turn has arrived.
    // None of those releases may execute the armed destructive click.
    for (int cancel : {1, 2, 0})
    {
        key(2);
        enter();
        assert(deleteButton && !strcmp(lv_label_get_text(lv_obj_get_child(deleteButton, 0)), "确认删除"));
        holdEncoder();
        pollControls(nullptr);
        if (cancel)
            events[cancel] = true;
        else
            encoder_new_move = 8;
        releaseEncoder();
        waitCard(cancel ? 2 : 1);
        assert(access("CAP00002.jpeg", F_OK) == 0 && access("CAP00002.raw", F_OK) == 0);
    }
    rotate(-8);
    waitCard(2);
    assert(review.baseline() && photos == 2);
    puts("PASS stale presses and queued cancellation before a destructive release");
}

static void checkGallery()
{
    uint8_t pixels[8 * 8 * 3]{};
    assert(tje_encode_to_file("CAP00000.jpeg", 8, 8, 3, pixels));
    assert(tje_encode_to_file("CAP00001.jpeg", 8, 8, 3, pixels));
    assert(tje_encode_to_file("CAP00002.jpeg", 8, 8, 3, pixels));
    writeRaw("CAP00001.raw", 26.5f);
    writeRaw("CAP00002.raw", 19.0f);
    openMenu();
    enter();
    waitCard(2);
    checkReview();
    checkDeleteCancellation();
    // F3 in the list must still open Delete, including on a RAW-capable card.
    key(2);
    checkGroup(MODE_GALLERY, 1);
    key(1);
    waitCard(2);
    assert(access("CAP00002.raw", F_OK) == 0 && review.baseline());
    key(2);
    enter();
    assert(deleteButton && access("CAP00002.jpeg", F_OK) == 0);
    enter(false);
    waitCard(1);
    assert(!review.baseline() && access("CAP00002.jpeg", F_OK) != 0 && access("CAP00002.raw", F_OK) != 0);
    key(2);
    enter();
    enter();
    waitCard(0);
    assert(access("CAP00001.jpeg", F_OK) != 0 && access("CAP00001.raw", F_OK) != 0);
    key(2);
    enter();
    assert(deleteButton && access("CAP00000.jpeg", F_OK) == 0);
    // The release accepts deletion. Completion may return on a later tick.
    // The same Enter press must not take a new photo on the main page.
    enter(false);
    for (int i = 0; i < 2000 && current_mode != MODE_MAINPAGE; ++i)
    {
        advance();
        usleep(1000);
    }
    checkGroup(MODE_MAINPAGE, 0);
    assert(photos == 2 && access("CAP00000.jpeg", F_OK) != 0);
    enter();
    assert(photos == 3);
    assert(stopGallery());
}

static void checkTools()
{
    const unsigned written = saves, taken = photos;
    globalSettings.highLimitC = 70;
    globalSettings.lowLimitC = 0;
    globalSettings.imageBrightness = 50;
    globalSettings.imageContrast = 50;
    openMenu();
    key(2);
    checkGroup(MODE_DEVICE_TOOLS, 0);
    enter();
    enter();
    rotate(6);
    assert(globalSettings.imageBrightness == 50 && !device::coversPreview());
    key(1);
    assert(saves == written && globalSettings.imageBrightness == 50 && device::coversPreview());
    enter();
    rotate(5);
    enter();
    assert(saves == written + 1 && globalSettings.imageBrightness == 55);
    key(1);
    rotate(2);
    enter();
    rotate(-1);
    enter();
    assert(peakResets == 1 && saves == written + 1);
    key(2);
    checkGroup(MODE_MAINPAGE, 0);
    openMenu();
    holdEncoder();
    key(2);
    releaseEncoder();
    assert(device::coversPreview());
    events[1] = events[2] = events[3] = true;
    pollControls(nullptr);
    checkGroup(MODE_MAINPAGE, 0);
    assert(taken == photos && saves == written + 1);
    puts("PASS F3 tools entry, live adjustment, commit, reset, undo and held Enter isolation");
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
    checkTools();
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
