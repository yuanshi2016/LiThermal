#include "myHAL.h"
#include "deviceTools.h"
#include "lv_drivers/display/sunxifb.h"
#include <unistd.h>
#include <time.h>
#include <sys/time.h>
#include <signal.h>
#include <atomic>
#include <linux/input.h>

void refresh_poweroff_key(); // 处理关机按钮（左侧第一个按钮），位于poweroff.cpp
void refresh_menu_key();     // 左侧第二个按钮，button_2.cpp
void battery_card_check();   // 电池电量刷新，batteryCard.cpp

#define INPUT_DEVICE_ENCODER "/dev/input/event0"
#define INPUT_DEVICE_KEY "/dev/input/event2"

// Input threads publish events; all LVGL and menu state is owned by the main thread.
static std::atomic<bool> pressed[3]{};
static std::atomic<bool> events[4]{};
bool HAL::key_pressed[3] = {};
bool HAL::key_press_event[4] = {};

int last_encoder_direction = 0; // 记录上次滚动方向，用于在主界面跟踪编码器
current_mode_t current_mode = MODE_MAINPAGE;
bool global_poweroff_request = false;

static pthread_t thread_key, thread_encoder;
static std::atomic<int> encoder_new_move{0};
static std::atomic<bool> encoder_pressed{false};
static bool encoderSampleDown = false; // Last state delivered to LVGL, UI thread only.
static lv_indev_t *encoderInput;
static volatile sig_atomic_t exitRequested = 0;

static void signal_exit(int)
{
    exitRequested = 1;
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
    struct input_event ev_key;
    while (1)
    {
        if (read(fd_key, &ev_key, sizeof(ev_key)) != sizeof(ev_key))
            break;
        if (ev_key.type == EV_KEY)
        {
            if (ev_key.code == KEY_ENTER)
            {
                if (ev_key.value == 1)
                {
                    events[3] = true;
                    encoder_pressed = true;
                }
                else if (ev_key.value == 0)
                    encoder_pressed = false;
            }
            else if (ev_key.code >= KEY_F1 && ev_key.code <= KEY_F3)
            {
                const int i = ev_key.code - KEY_F1;
                pressed[i] = ev_key.value != 0;
                if (ev_key.value == 1)
                    events[i] = true;
            }
        }
    }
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
        if (read(fd_encoder, &ev_encoder, sizeof(ev_encoder)) != sizeof(ev_encoder))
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
static void encoder_read(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    const int move = encoder_new_move.exchange(0);
    const bool gallery = current_mode == MODE_GALLERY || current_mode == MODE_GALLERY_MENU;
    const bool manual = gallery || current_mode == MODE_DEVICE_TOOLS;
    data->enc_diff = current_mode != MODE_MAINPAGE && !manual ? move : 0;
    // In the photo editor preserve multiple detents from a fast turn.
    // Gallery navigation still consumes only the sign, as does backlight control.
    if (move != 0)
        last_encoder_direction = manual ? move : (move > 0 ? 1 : -1);
    encoderSampleDown = encoder_pressed;
    data->state = encoderSampleDown ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    // LVGL can process the release before pollControls sees a queued cancel.
    // F2 leaves a menu. In the gallery, F3 and a turn also dismiss Delete.
    const bool cancel = events[1] || (current_mode == MODE_MAINMENU && events[2]) ||
                        (gallery && (events[2] || last_encoder_direction));
    const bool focused = lv_group_get_focused(lv_group_get_default()) != nullptr;
    if (focused ? cancel : encoderSampleDown)
        lv_indev_wait_release(encoderInput);
    // A widget handles Enter on release. Do not replay the same press on a
    // different page if a click (e.g. deleting the last photo) closes it.
    if (encoderSampleDown && focused)
        events[3] = false;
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
    if (encoderInput && (encoderSampleDown || encoder_pressed))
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
static void pollControls(lv_timer_t *)
{
    if (global_poweroff_request || exitRequested)
        return;
    camera_ui_update();
    for (int i = 0; i < 3; ++i)
        HAL::key_pressed[i] = pressed[i].load();
    for (int i = 0; i < 4; ++i)
        HAL::key_press_event[i] = events[i].exchange(false);
    refresh_poweroff_key();
    if (current_mode == MODE_DEVICE_TOOLS)
    {
        const auto action = device::input(last_encoder_direction, HAL::key_press_event[3],
                                          HAL::key_press_event[1], HAL::key_press_event[2]);
        if (action == device::Action::Save)
            cameraWorker.requestSettingsSave(globalSettings);
        else if (action == device::Action::ResetPeak)
            camera_reset_peak();
        else if (action == device::Action::Close)
        {
            HAL::releaseMenuFocus();
            current_mode = MODE_MAINPAGE;
        }
        HAL::key_press_event[1] = false;
    }
    else if (current_mode == MODE_MAINPAGE)
    {
        if (last_encoder_direction)
            Backlight_step(last_encoder_direction);
        if (HAL::key_press_event[2])
            camera_record_toggle_dump_stream();
        if (HAL::key_press_event[3])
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
    disp_drv.flush_cb = sunxifb_flush;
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
