#include "myHAL.h"
#include "deviceTools.h"
#include "usbCamera.h"
#include "usbFeed.h"
#include "powerPolicy.h"
#include "lv_drivers/display/sunxifb.h"
#include <unistd.h>
#include <time.h>
#include <sys/time.h>
#include <signal.h>
#include <atomic>
#include <cerrno>
#include <linux/input.h>

void refresh_poweroff_key(uint64_t now); // 处理关机按钮（左侧第一个按钮），位于poweroff.cpp
void refresh_menu_key();     // 左侧第二个按钮，button_2.cpp
void battery_card_check();   // 电池电量刷新，batteryCard.cpp

#define INPUT_DEVICE_ENCODER "/dev/input/event0"
#define INPUT_DEVICE_KEY "/dev/input/event2"

// One atomic snapshot pairs each press with its current level. A wake-up
// must not see the edge but miss the fact that F1 is still down.
static constexpr unsigned heldBit(int i) { return 1u << i; }
static constexpr unsigned eventBit(int i) { return 1u << (4 + i); }
static constexpr unsigned heldMask = 0x0f, inputCancelled = 1u << 8;
static std::atomic<unsigned> keyState{0}; // F1..F3, Enter
bool HAL::key_pressed[3] = {};
bool HAL::key_press_event[4] = {};

int last_encoder_direction = 0; // 记录上次滚动方向，用于在主界面跟踪编码器
current_mode_t current_mode = MODE_MAINPAGE;
bool global_poweroff_request = false;

static pthread_t thread_key, thread_encoder;
static std::atomic<int> encoder_new_move{0};
static bool encoderSampleDown = false; // Last state delivered to LVGL, UI thread only.
static lv_indev_t *encoderInput;
static volatile sig_atomic_t exitRequested = 0;
static PowerPolicy powerPolicy;
static PowerState powerState;
static bool swallowing, wakePending;

bool HAL::screenBlank() { return powerState.screen == ScreenMode::Off; }
bool HAL::lowBattery() { return powerState.warning; }

static void signal_exit(int)
{
    exitRequested = 1;
}

static void publishKey(unsigned code, int value)
{
    if (code != KEY_ENTER && (code < KEY_F1 || code > KEY_F3))
        return;
    const int i = code == KEY_ENTER ? 3 : code - KEY_F1;
    if (value == 1)
        keyState.fetch_or(heldBit(i) | eventBit(i));
    else if (value == 0)
        keyState.fetch_and(~heldBit(i));
    // A repeat (2) is never a new press, including after a queue overflow.
}

template <typename Receive>
static void readKeys(Receive receive)
{
    bool dropped = false;
    input_event ev;
    for (;;)
    {
        const auto n = receive(ev);
        if (n < 0 && errno == EINTR)
            continue;
        if (n != sizeof(ev))
            break;
        if (ev.type == EV_SYN && ev.code == SYN_DROPPED)
        {
            keyState.store(inputCancelled);
            dropped = true;
        }
        else if (ev.type == EV_SYN && ev.code == SYN_REPORT)
            dropped = false;
        else if (!dropped && ev.type == EV_KEY)
            publishKey(ev.code, ev.value);
    }
    // No release can be relied on after EOF, a short read or a device error.
    keyState.store(inputCancelled);
}

// 按键刷新线程
static void *thread_refreshKey(void *)
{
    int fd_key = open(INPUT_DEVICE_KEY, O_RDONLY);
    if (fd_key < 0)
    {
        perror("cannot open keys");
        return NULL;
    }
    readKeys([fd_key](input_event &ev) { return read(fd_key, &ev, sizeof(ev)); });
    close(fd_key);
    return NULL;
}
// 编码器刷新线程
static void *thread_refreshEncoder(void *)
{
    int fd_encoder = open(INPUT_DEVICE_ENCODER, O_RDONLY);
    if (fd_encoder < 0)
    {
        perror("cannot open encoder");
        return NULL;
    }
    struct input_event ev_encoder;
    while (1)
    {
        const auto n = read(fd_encoder, &ev_encoder, sizeof(ev_encoder));
        if (n < 0 && errno == EINTR)
            continue;
        if (n != sizeof(ev_encoder))
            break;
        if (ev_encoder.type == EV_REL)
        {
            encoder_new_move -= ev_encoder.value; // 反转编码器方向
        }
    }
    close(fd_encoder);
    return NULL;
}
// LVGL编码器读取
static void encoder_read(lv_indev_drv_t *, lv_indev_data_t *data)
{
    const int move = encoder_new_move.exchange(0);
    const unsigned keys = keyState.load();
    const bool down = keys & heldBit(3);
    // The encoder driver can run before pollControls. A USB failure can
    // trigger automatic recovery even with a focused Delete button.
    const bool switching = (move || down || encoderSampleDown) &&
                           usb::camera.status().state == device::UsbState::Switching;
    if (powerState.screen != ScreenMode::Normal || swallowing || (keys & inputCancelled) || switching)
    {
        wakePending |= move || down || (keys & eventBit(3));
        if (down || encoderSampleDown)
            lv_indev_wait_release(encoderInput);
        encoderSampleDown = down;
        data->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        data->enc_diff = 0;
        return;
    }
    const bool gallery = current_mode == MODE_GALLERY || current_mode == MODE_GALLERY_MENU;
    const bool manual = gallery || current_mode == MODE_DEVICE_TOOLS;
    data->enc_diff = current_mode != MODE_MAINPAGE && !manual ? move : 0;
    // In the photo editor preserve multiple detents from a fast turn.
    // Gallery navigation still consumes only the sign, as does backlight control.
    if (move != 0)
        last_encoder_direction = manual ? move : (move > 0 ? 1 : -1);
    encoderSampleDown = down;
    data->state = encoderSampleDown ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    // LVGL can process the release before pollControls sees a queued cancel.
    // F2 leaves a menu. In the gallery, F3 and a turn also dismiss Delete.
    const bool cancel = (keys & (heldBit(0) | eventBit(0) | eventBit(1))) ||
                        ((current_mode == MODE_MAINMENU || gallery) && (keys & eventBit(2))) ||
                        (gallery && last_encoder_direction);
    const bool focused = lv_group_get_focused(lv_group_get_default()) != nullptr;
    if (focused ? cancel : encoderSampleDown)
        lv_indev_wait_release(encoderInput);
    // A widget handles Enter on release. Do not replay the same press on a
    // different page if a click (e.g. deleting the last photo) closes it.
    if (encoderSampleDown && focused && (keys & eventBit(3)))
        keyState.fetch_and(~eventBit(3));
}

void HAL::releaseMenuFocus()
{
    // The default group belongs to the active menu. Its widgets can remain
    // on screen for the exit animation, but must stop receiving keys now.
    if (auto *group = lv_group_get_default())
    {
        lv_group_remove_all_objs(group);
        lv_group_set_editing(group, false);
    }
    // The hardware may already be up while LVGL still owns the earlier press.
    if (encoderInput && (encoderSampleDown || (keyState.load() & heldBit(3))))
        lv_indev_wait_release(encoderInput);
}
// 初始化输入设备
static inline void initInputDevices()
{
    /*Initialize and register a input device driver*/
    static lv_indev_drv_t indev_drv;
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_ENCODER;
    indev_drv.read_cb = encoder_read;
    /*Register the driver in LVGL and save the created input device object*/
    encoderInput = lv_indev_drv_register(&indev_drv);
    lv_group_t *group = lv_group_create();
    lv_group_set_default(group);
    lv_indev_set_group(encoderInput, group);
    pthread_create(&thread_key, NULL, thread_refreshKey, NULL);
    pthread_create(&thread_encoder, NULL, thread_refreshEncoder, NULL);
}
static bool updatePower(unsigned keys, uint64_t now)
{
    const bool held = keys & heldMask;
    bool input = wakePending || last_encoder_direction || encoder_new_move.load();
    wakePending = false;
    for (bool event : HAL::key_press_event)
        input |= event;

    const bool wake = (input || held) && powerPolicy.activity(now);
    const bool skip = swallowing || wake || (keys & inputCancelled);
    swallowing = skip && held;
    if (skip)
    {
        for (auto &key : HAL::key_pressed)
            key = false;
        for (auto &event : HAL::key_press_event)
            event = false;
        last_encoder_direction = 0;
        encoder_new_move.exchange(0);
        if (encoderInput && (encoderSampleDown || (keys & heldBit(3))))
            lv_indev_wait_release(encoderInput);
    }
    const auto &s = globalSettings;
    const PowerConfig config{s.dimSeconds, s.offSeconds, s.warnMv, s.shutdownMv};
    const auto battery = PowerManager_monitorBattery(config.warnMv || config.shutdownMv);
    powerState = powerPolicy.update(now, config, battery);
    Backlight_apply(powerState.screen);
    battery_power_status(powerState);
    if (powerState.shutdown)
        global_poweroff_request = true;
    return skip || powerState.shutdown;
}

static bool loadingProfile(bool &profileBusy)
{
    const auto state = profile_poll();
    profileBusy = state == ProfileState::Saving || state == ProfileState::Loading;
    switch (state)
    {
    case ProfileState::Loading:
        return true;
    case ProfileState::Loaded:
        Backlight_set(globalSettings.brightness);
        widget_graph_updateSettings();
        ui_crosshairs_updateVisibility();
        camera_reset_peak();
        cameraWorker.requestSettingsSave(globalSettings);
        camera_notice("SETTINGS RESTORED");
        return true;
    case ProfileState::Failed: camera_save_error("PROFILE ERROR"); break;
    case ProfileState::Saved: camera_notice("PROFILE SAVED"); break;
    default: break;
    }
    return false;
}

static usb::Screen sharedScreen;

static void flushDisplay(lv_disp_drv_t *driver, const lv_area_t *area, lv_color_t *pixels)
{
    static_assert(sizeof(lv_color_t) == 4, "USB screen sharing requires BGRA");
    if (usb::Feed::source(usb::feed.current()) == device::UsbMode::Screen)
        sharedScreen.flush(area->x1, area->y1, lv_area_get_width(area), lv_area_get_height(area),
                           reinterpret_cast<const uint8_t *>(pixels), lv_disp_flush_is_last(driver), monotonicMs());
    sunxifb_flush(driver, area, pixels);
}

static void pollControls(lv_timer_t *)
{
    if (global_poweroff_request || exitRequested)
        return;
    const auto now = monotonicMs();
    const unsigned keys = keyState.fetch_and(heldMask);
    for (int i = 0; i < 3; ++i)
        HAL::key_pressed[i] = keys & heldBit(i);
    for (int i = 0; i < 4; ++i)
        HAL::key_press_event[i] = keys & eventBit(i);
    const bool skip = updatePower(keys, now);
    refresh_poweroff_key(now);
    bool profileBusy = false;
    const bool restoring = loadingProfile(profileBusy);
    auto usbStatus = usb::camera.status();
    camera_usb_status(usbStatus);
    camera_ui_update();
    if (current_mode == MODE_DEVICE_TOOLS && (profileBusy || camera_usb_busy()) &&
        usbStatus.state != device::UsbState::Unsupported &&
        usbStatus.state != device::UsbState::Switching)
        usbStatus.state = device::UsbState::Busy;
    device::updateUsb(usbStatus);
    if (sharedScreen.update(usb::feed.current(), HAL::screenBlank(), now))
    {
        lv_obj_invalidate(lv_scr_act());
        lv_obj_invalidate(lv_layer_top());
        lv_obj_invalidate(lv_layer_sys());
    }
    // Consume the whole input sample during a USB transition. In particular,
    // F3 cannot close the tools and become a recording key on the next tick.
    if (skip || restoring || usbStatus.state == device::UsbState::Switching ||
        HAL::key_pressed[0] || HAL::key_press_event[0])
    {
        last_encoder_direction = 0;
        battery_card_check();
        return;
    }
    if (current_mode == MODE_DEVICE_TOOLS)
    {
        const auto action = device::input(last_encoder_direction, HAL::key_press_event[3],
                                          HAL::key_press_event[1], HAL::key_press_event[2]);
        if (action == device::Action::Save)
            cameraWorker.requestSettingsSave(globalSettings);
        else if (action == device::Action::ResetPeak)
            camera_reset_peak();
        else if (action == device::Action::UsbSwitch)
        {
            const auto request = device::usbRequest();
            if (request.mode == device::UsbMode::Screen &&
                (lv_disp_get_hor_res(nullptr) != 320 || lv_disp_get_ver_res(nullptr) != 240))
            {
                usbStatus.state = device::UsbState::Failed;
                device::updateUsb(usbStatus);
                camera_notice("USB SCREEN NEEDS 320x240");
            }
            else
            {
                usb::camera.request(request);
                const auto result = usb::camera.status();
                camera_usb_status(result);
                device::updateUsb(result);
            }
        }
        else if (action == device::Action::Export)
            camera_export_diagnostics();
        else if (action == device::Action::Backup || action == device::Action::Restore)
        {
            const bool load = action == device::Action::Restore;
            if (profile_start(load))
                camera_notice(load ? "READING PROFILE" : "SAVING PROFILE");
            else
                camera_notice("PROFILE BUSY");
        }
        else if (action == device::Action::Close)
        {
            HAL::releaseMenuFocus();
            current_mode = MODE_MAINPAGE;
        }
        HAL::key_press_event[1] = false;
    }
    // A simultaneous menu request takes precedence over a recording,
    // snapshot or brightness change on the live page.
    else if (current_mode == MODE_MAINPAGE && !HAL::key_press_event[1])
    {
        if (last_encoder_direction)
            Backlight_step(last_encoder_direction);
        if (HAL::key_press_event[2])
            camera_record_toggle_dump_stream();
        else if (HAL::key_press_event[3])
            camera_take_photo_from_stream();
    }
    // F2 is dispatched below by refresh_menu_key(). Never commit an edit
    // or enter a submenu first when Back arrives in the same input sample.
    else if ((current_mode == MODE_GALLERY || current_mode == MODE_GALLERY_MENU) && !HAL::key_press_event[1])
        menu_gallery_loop(false);
    last_encoder_direction = 0;
    refresh_menu_key();
    battery_card_check();
}

// 初始化HAL
bool HAL::init()
{
    static lv_disp_draw_buf_t lv_drawbuf;
    // 软件初始化
    settings_load(); // 读取全局设置项
    lv_init();
    printf("Hello World\n");
    /*Initialize and register a display driver*/
    static lv_disp_drv_t disp_drv;
    static lv_color_t *buf;
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = 320;
    disp_drv.ver_res = 240;
    disp_drv.draw_buf = &lv_drawbuf;
    printf("Running On Device\n");
    uint32_t rotated = LV_DISP_ROT_NONE;

    /*Linux frame buffer device init*/
    if (!sunxifb_init(rotated))
    {
        fprintf(stderr, "Display initialization failed\n");
        sunxifb_exit();
        return false;
    }

    /*A buffer for LittlevGL to draw the screen's content*/
    static uint32_t width, height;
    sunxifb_get_sizes(&width, &height);

    if (!width || !height || width > 32767 || height > 32767 ||
        width > UINT32_MAX / sizeof(lv_color_t) / height)
    {
        sunxifb_exit();
        return false;
    }
    buf = (lv_color_t *)sunxifb_alloc(width * height * sizeof(lv_color_t),
                                      const_cast<char *>("lv_examples"));

    if (buf == NULL)
    {
        sunxifb_exit();
        printf("malloc draw buffer fail\n");
        return false;
    }
    disp_drv.flush_cb = flushDisplay;
    disp_drv.hor_res = width;
    disp_drv.ver_res = height;
    disp_drv.rotated = rotated;
    // LVGL takes a pixel count, not a byte count.
    lv_disp_draw_buf_init(&lv_drawbuf, buf, nullptr, width * height);
    if (!lv_disp_drv_register(&disp_drv))
    {
        void *allocated = buf;
        sunxifb_free(&allocated, const_cast<char *>("lv_examples"));
        sunxifb_exit();
        return false;
    }
    signal(SIGINT, signal_exit);
    signal(SIGTERM, signal_exit);
    PowerManager_init();
    initInputDevices();
    Backlight_init();
    lv_timer_create(pollControls, 25, nullptr);
    return true;
}

void HAL::lv_loop()
{
    while (!global_poweroff_request && !exitRequested)
    {
        const uint32_t next = lv_timer_handler();
        // Wake when LVGL has work, with a 10 ms ceiling for input and shutdown.
        const uint32_t wait = next == 0 ? 1 : (next > 10 ? 10 : next);
        usleep(wait * 1000);
    }
}
