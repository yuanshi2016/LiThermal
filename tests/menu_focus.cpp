// Run the production encoder callback and control loop on a memory display.
// Inject only the events normally produced by the two Linux input threads.
#ifndef LV_CONF_INCLUDE_SIMPLE
#define LV_CONF_INCLUDE_SIMPLE
#endif
#include "../src/myHAL.cpp"
#include "../src/ui/poweroff.cpp"
#include "thermalPanel.h"
#undef GALLERY_PATH
#define GALLERY_PATH "."
#include "../src/ui/menu/gallery.cpp"
#define TJE_IMPLEMENTATION
#include "utils/tiny_jpeg.h"
#include <algorithm>
#include <cassert>
#include <cstring>

static uint32_t ticks = 1;
extern "C" uint32_t custom_tick_get() { return ticks; }
static unsigned photos, resets, calibrations, saves, peakResets, diagnosticsRequests;
static bool monitorBattery;
static PowerState screenState;
static PowerBattery testBattery;
static ProfileState pendingProfile = ProfileState::Idle;
uint64_t monotonicMs() { return ticks; }
PowerBattery PowerManager_monitorBattery(bool enable)
{
    monitorBattery = enable;
    return enable ? testBattery : PowerBattery{};
}
void Backlight_apply(ScreenMode mode) { screenState.screen = mode; }
void battery_power_status(const PowerState &s)
{
    assert(s.screen == screenState.screen);
    screenState = s;
}
bool profile_start(bool load)
{
    pendingProfile = load ? ProfileState::Loading : ProfileState::Saving;
    return true;
}
ProfileState profile_poll()
{
    const auto value = pendingProfile;
    if (value != ProfileState::Loading && value != ProfileState::Saving)
        pendingProfile = ProfileState::Idle;
    return value;
}
void camera_export_diagnostics() { ++diagnosticsRequests; }
settingsStorage_t globalSettings{};
CameraWorker cameraWorker;
void CameraWorker::requestSettingsSave(const settingsStorage_t &) { ++saves; }
void CameraWorker::requestCalibration() { ++calibrations; }
void settings_default() { ++resets; }
void camera_take_photo_from_stream() { ++photos; }
static device::UsbStatus simulatedUsb, indicatedUsb;
void camera_usb_status(const device::UsbStatus &status) { indicatedUsb = status; }
void camera_ui_update() {}
void camera_reset_peak() { ++peakResets; }
void camera_record_toggle_dump_stream() { assert(false); }
bool camera_media_busy() { return false; }
static bool usbBusy;
static unsigned switches;
bool camera_usb_busy() { return usbBusy; }
namespace usb
{
Camera camera;
device::UsbStatus Camera::status() { return simulatedUsb; }
bool Camera::stop() { return true; }
bool Camera::request(device::UsbRequest next)
{
    assert(!usbBusy);
    ++switches;
    simulatedUsb = {next.mode, device::UsbState::Switching, next.temperature};
    return true;
}
}
void camera_save_error(const char *) { assert(false); }
void camera_notice(const char *message)
{
    assert(!strcmp(message, "READING PROFILE") || !strcmp(message, "SETTINGS RESTORED") ||
           !strcmp(message, "SAVING PROFILE") || !strcmp(message, "PROFILE SAVED"));
}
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
void sunxifb_flush(lv_disp_drv_t *d, const lv_area_t *, lv_color_t *) { lv_disp_flush_ready(d); }
void sunxifb_get_sizes(uint32_t *, uint32_t *) { abort(); }
void *sunxifb_alloc(size_t, char *) { abort(); }
void sunxifb_free(void **, char *) { abort(); }

static void advance(uint32_t ms = 25)
{
    ticks += ms;
    lv_timer_handler();
    lv_obj_update_layout(lv_layer_sys());
}

static void tap(int index)
{
    const int code = index == 3 ? KEY_ENTER : KEY_F1 + index;
    publishKey(code, 1);
    publishKey(code, 0);
}

static void key(int index)
{
    tap(index);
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
    publishKey(KEY_ENTER, 1);
    advance();
}

static void releaseEncoder()
{
    publishKey(KEY_ENTER, 0);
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
    tap(1); // Cancel the final reset before LVGL processes release.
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
    tap(1);
    enter(); // F2 and Enter in a single HAL tick must undo the uncommitted edit.
    checkPanel(70, 48);
    enter();
    rotate(-8);
    checkPanel(62, 48);
    tap(2);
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
            publishKey(KEY_ENTER, 0);
        key(1);
        waitCard(2);
        key(2);
        releaseEncoder();
        assert(deleteButton && !strcmp(lv_label_get_text(lv_obj_get_child(deleteButton, 0)), "删除"));
    }
    // Recovery can begin after an armed press but before LVGL handles the
    // release. The encoder runs before pollControls in this sequence.
    enter();
    assert(!strcmp(lv_label_get_text(lv_obj_get_child(deleteButton, 0)), "确认删除"));
    holdEncoder();
    pollControls(nullptr);
    simulatedUsb.state = device::UsbState::Switching;
    releaseEncoder();
    assert(deleteButton && current_state == GALLERY_STATE_MENU && access("CAP00002.jpeg", F_OK) == 0);
    simulatedUsb = {};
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
            tap(cancel);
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
    globalSettings.offSeconds = 15;
    pollControls(nullptr);
    ticks += 16000;
    pollControls(nullptr);
    assert(HAL::screenBlank());
    enter();
    assert(!HAL::screenBlank() && current_state != GALLERY_STATE_DELETING);
    assert(deleteButton && access("CAP00002.jpeg", F_OK) == 0);
    globalSettings.offSeconds = 0;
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
    tap(1);
    tap(2);
    tap(3);
    pollControls(nullptr);
    checkGroup(MODE_MAINPAGE, 0);
    assert(taken == photos && saves == written + 1);
    puts("PASS F3 tools entry, live adjustment, commit, reset, undo and held Enter isolation");
}

static void checkUsb()
{
    using device::UsbMode;
    using device::UsbState;
    const auto taken = photos, written = saves, exported = diagnosticsRequests;
    openMenu();
    key(2);
    rotate(6);
    enter();
    rotate(3);
    enter(); // screen
    rotate(2);
    enter(); // review
    usbBusy = true;
    enter(); // a newly busy camera must invalidate the review
    assert(!switches);
    usbBusy = false;
    pollControls(nullptr);
    rotate(-2);
    enter();
    rotate(2);
    enter();
    assert(!switches);
    enter();
    assert(switches == 1 && indicatedUsb.mode == UsbMode::Screen && indicatedUsb.state == UsbState::Switching);
    key(2);
    key(1);
    rotate(-3);
    enter();
    enter();
    checkGroup(MODE_DEVICE_TOOLS, 0);
    assert(switches == 1 && taken == photos && written == saves && exported == diagnosticsRequests);
    simulatedUsb = {UsbMode::Screen, UsbState::Streaming, false, 120};
    usb::Feed::Frame image;
    usb::feed.start(UsbMode::Screen, image);
    pollControls(nullptr);
    assert(indicatedUsb.state == UsbState::Streaming && indicatedUsb.fps10 == 120);
    lv_refr_now(nullptr);
    assert(usb::feed.take(image) && image.data.size() == PreviewBytes);
    assert(std::any_of(image.data.begin(), image.data.end(), [](uint8_t x) { return x; }));
    enter();
    enter();
    assert(switches == 2 && indicatedUsb.mode == UsbMode::Mtp && indicatedUsb.state == UsbState::Switching);
    usb::feed.stop();
    key(2);
    checkGroup(MODE_DEVICE_TOOLS, 0);
    simulatedUsb = {UsbMode::Mtp, UsbState::RestoreFailed};
    usbBusy = true;
    enter();
    enter();
    assert(switches == 2);
    usbBusy = false;
    enter();
    assert(switches == 2 && indicatedUsb.state == UsbState::RestoreFailed);
    enter();
    assert(switches == 3 && indicatedUsb.state == UsbState::Switching && indicatedUsb.mode == UsbMode::Mtp);
    simulatedUsb = {};
    key(2);
    checkGroup(MODE_MAINPAGE, 0);
    puts("PASS USB input interlock, busy cancellation, LVGL flush and MTP recovery retry");
}

static void pollSteps(int count)
{
    while (count-- > 0)
    {
        advance();
        pollControls(nullptr);
    }
}

static void wakeWithF1()
{
    publishKey(KEY_F1, 1);
    pollControls(nullptr);
    assert(screenState.screen == ScreenMode::Normal && !screenState.countdown);
    for (int i = 0; i < 160; ++i)
    {
        if (i == 50)
            publishKey(KEY_F1, 2);
        pollSteps(1);
        assert(!HAL::key_pressed[0] && !blackOverlay && !global_poweroff_request);
    }
    publishKey(KEY_F1, 0);
    pollSteps(1);
    assert(!swallowing);
}

static void checkPower()
{
    const auto taken = photos;
    const auto written = saves;
    for (int concurrent : {2, 3})
    {
        tap(concurrent);
        key(1);
        checkGroup(MODE_MAINMENU, 3);
        assert(photos == taken);
        key(1);
        checkGroup(MODE_MAINPAGE, 0);
    }
    tap(0);
    tap(2);
    tap(3);
    pollControls(nullptr);
    assert(photos == taken && !blackOverlay);
    globalSettings.dimSeconds = 15;
    globalSettings.offSeconds = 30;
    pollControls(nullptr);
    ticks += 15000;
    pollControls(nullptr);
    assert(screenState.screen == ScreenMode::Dim && !monitorBattery);
    key(2); // Must never reach the recording callback.
    assert(screenState.screen == ScreenMode::Normal);
    ticks += 15000;
    pollControls(nullptr);
    assert(screenState.screen == ScreenMode::Dim);
    wakeWithF1();
    ticks += 31000;
    pollControls(nullptr);
    assert(HAL::screenBlank());
    wakeWithF1();
    ticks += 31000;
    pollControls(nullptr);
    enter();
    assert(!HAL::screenBlank() && taken == photos);
    openMenu();
    key(2);
    rotate(5); // Diagnostics keeps its original index before the new USB entry.
    enter();
    rotate(2);
    enter();
    assert(diagnosticsRequests == 1);
    rotate(1);
    enter();
    enter();
    assert(pendingProfile == ProfileState::Saving);
    pendingProfile = ProfileState::Saved;
    pollControls(nullptr);
    rotate(1);
    enter();
    enter();
    assert(pendingProfile == ProfileState::Loading);
    key(2);
    checkGroup(MODE_DEVICE_TOOLS, 0);
    pendingProfile = ProfileState::Loaded;
    pollControls(nullptr);
    assert(saves == written + 1);
    key(2);
    checkGroup(MODE_MAINPAGE, 0);
    globalSettings.warnMv = 3200;
    globalSettings.shutdownMv = 3000;
    for (unsigned i = 1; i <= 3; ++i)
    {
        ticks += 500;
        testBattery = {i, 2900, false, ticks};
        pollControls(nullptr);
    }
    assert(monitorBattery && HAL::lowBattery() && screenState.countdown == 15 && !global_poweroff_request);
    rotate(1);
    assert(!screenState.countdown && screenState.warning && !global_poweroff_request);
    for (unsigned i = 4; i <= 9; ++i)
    {
        ticks += 500;
        testBattery = {i, static_cast<int16_t>(i < 7 ? 3300 : 2900), false, ticks};
        pollControls(nullptr);
    }
    assert(screenState.countdown == 15);
    wakeWithF1();
    globalSettings.warnMv = globalSettings.shutdownMv = 0;
    pollControls(nullptr);
    assert(!monitorBattery && !HAL::lowBattery());
    puts("PASS wake consumes the entire key gesture, settings transfer, diagnostics and low-power cancellation");
}

static void checkInputLoss()
{
    const auto taken = photos;
    // Script read() results. Interrupt a real press, then lose the device
    // just before shutdown. No queued key may outlive the failing reader.
    for (int result : {-1, 0, 1})
    {
        int calls = 0;
        readKeys([&](input_event &ev) -> ssize_t {
            switch (++calls)
            {
            case 1:
                ev = {};
                ev.type = EV_KEY;
                ev.code = KEY_F1;
                ev.value = 1;
                return sizeof(ev);
            case 2:
                pollControls(nullptr);
                assert(blackOverlay && poweroff_started);
                errno = EINTR;
                return -1;
            default:
                assert(calls == 3);
                pollSteps(159);
                assert(poweroff_started && !global_poweroff_request);
                tap(1);
                tap(2);
                tap(3);
                errno = EIO;
                return result;
            }
        });
        assert(calls == 3);
        pollSteps(40);
        assert(!global_poweroff_request && !blackOverlay && !HAL::key_pressed[0]);
        checkGroup(MODE_MAINPAGE, 0);
        assert(photos == taken);
    }

    // A loss of synchronization invalidates levels until a fresh press.
    int count = 0;
    readKeys([&](input_event &ev) -> ssize_t {
        ev = {};
        ev.type = EV_KEY;
        ev.code = KEY_F1;
        ev.value = 1;
        switch (count++)
        {
        case 0: break;
        case 1:
            pollSteps(3);
            assert(poweroff_started);
            ev.type = EV_SYN;
            ev.code = SYN_DROPPED;
            break;
        case 2: pollSteps(2); break; // This press precedes the synchronization point.
        case 3:
            ev.type = EV_SYN;
            ev.code = SYN_REPORT;
            break;
        case 4: ev.value = 2; break;
        case 5:
            pollSteps(160);
            assert(!blackOverlay && !global_poweroff_request);
            break;
        default:
            pollSteps(1);
            assert(poweroff_started);
            return 0;
        }
        return sizeof(ev);
    });
    pollSteps(2);

    // A disconnected encoder button must not click a focused widget on
    // release, whichever LVGL timer happens to process the fault first.
    openMenu();
    advance(600);
    for (bool pollFirst : {false, true})
    {
        holdEncoder();
        readKeys([](input_event &) { return 0; });
        if (pollFirst)
            pollControls(nullptr);
        pollSteps(2);
        checkGroup(MODE_MAINMENU, 3);
    }
    key(1);
    checkGroup(MODE_MAINPAGE, 0);
    assert(photos == taken);
    puts("PASS EINTR retry, EOF/error/short read and dropped events cancel stale key gestures");
}

static void checkPoweroff()
{
    const auto taken = photos;
    const auto objects = lv_obj_get_child_cnt(lv_layer_sys());
    for (int attempt = 0; attempt < 20; ++attempt)
    {
        publishKey(KEY_F1, 1);
        pollSteps(3);
        assert(blackOverlay && mycardPower.obj && lbl_power_off_prompt);
        publishKey(KEY_F1, 0);
        pollSteps(32);
        assert(!blackOverlay && !mycardPower.obj && !lbl_power_off_prompt);
        assert(lv_obj_get_child_cnt(lv_layer_sys()) == objects);
    }
    for (bool sampledRelease : {true, false})
    {
        publishKey(KEY_F1, 1);
        pollControls(nullptr);
        pollSteps(159);
        advance(24);
        pollControls(nullptr);
        assert(!global_poweroff_request && blackOverlay);
        assert(lv_obj_get_style_opa(blackOverlay, 0) == 254);
        publishKey(KEY_F1, 0);
        if (sampledRelease)
            pollSteps(1); // Last possible release before the shutdown tick.
        publishKey(KEY_F1, 1);
        pollSteps(1);
        assert(!global_poweroff_request && lv_obj_get_style_opa(blackOverlay, 0) == 0);
        pollSteps(12);
        publishKey(KEY_F1, 0);
        pollSteps(40);
        assert(!global_poweroff_request && !blackOverlay && photos == taken);
    }

    publishKey(KEY_F1, 1);
    pollControls(nullptr);
    assert(!strcmp(lv_label_get_text(lbl_power_off_prompt), "长按 4 秒后关机"));
    advance(1234);
    pollControls(nullptr);
    assert(!strcmp(lv_label_get_text(lbl_power_off_prompt), "长按 3 秒后关机"));
    publishKey(KEY_F1, 2); // Kernel auto-repeat must not restart a genuine hold.
    advance(2765);
    pollControls(nullptr);
    assert(!strcmp(lv_label_get_text(lbl_power_off_prompt), "长按 1 秒后关机"));
    assert(!global_poweroff_request);
    advance(1);
    pollControls(nullptr);
    assert(global_poweroff_request && !strcmp(lv_label_get_text(lbl_power_off_prompt), "正在关机"));
    puts("PASS 20 clean cancellations, distinct presses and a 4-second continuous F1 hold");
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
    display.flush_cb = flushDisplay;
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
    checkUsb();
    checkPower();
    checkInputLoss();
    advance(1200);
    pollControls(nullptr);
    advance(1200);
    checkGroup(MODE_MAINPAGE, 0);
    checkPoweroff();
    lv_group_del(group);
    lv_indev_delete(encoderInput);
    lv_disp_remove(screen);
    assert(chdir("/") == 0 && rmdir(path) == 0);
    puts("PASS menu focus, editing, held Enter, camera and gallery deletion");
}
