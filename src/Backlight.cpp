#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
// Linux headers
#include <fcntl.h>   // Contains file controls like O_RDWR
#include <errno.h>   // Error integer and strerror() function
#include <termios.h> // Contains POSIX terminal control definitions
#include <stdint.h>
#include <stdbool.h>
typedef uint32_t u32;
typedef int32_t s32;
#include <sunxi_display2.h>
#include <sys/ioctl.h>
#include "my_main.h"
#include "powerPolicy.h"
static int backlight_fd = -1;
static unsigned long args[4];

int current_backlight = 170;
static const uint8_t gamma_lut[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1,
    1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4,
    4, 4, 5, 5, 5, 5, 6, 6, 6, 7, 7, 7, 8, 8, 8, 9,
    9, 9, 10, 10, 11, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16,
    16, 17, 17, 18, 18, 19, 19, 20, 20, 21, 21, 22, 23, 23, 24, 24,
    25, 26, 26, 27, 28, 28, 29, 30, 30, 31, 32, 32, 33, 34, 35, 35,
    36, 37, 38, 38, 39, 40, 41, 42, 42, 43, 44, 45, 46, 47, 47, 48,
    49, 50, 51, 52, 53, 54, 55, 56, 56, 57, 58, 59, 60, 61, 62, 63,
    64, 65, 66, 67, 68, 69, 70, 71, 73, 74, 75, 76, 77, 78, 79, 80,
    81, 82, 84, 85, 86, 87, 88, 89, 91, 92, 93, 94, 95, 97, 98, 99,
    100, 102, 103, 104, 105, 107, 108, 109, 111, 112, 113, 115, 116, 117, 119, 120,
    121, 123, 124, 126, 127, 128, 130, 131, 133, 134, 136, 137, 139, 140, 142, 143,
    145, 146, 148, 149, 151, 152, 154, 155, 157, 158, 160, 162, 163, 165, 166, 168,
    170, 171, 173, 175, 176, 178, 180, 181, 183, 185, 186, 188, 190, 192, 193, 195,
    197, 199, 200, 202, 204, 206, 207, 209, 211, 213, 215, 217, 218, 220, 222, 224,
    226, 228, 230, 232, 233, 235, 237, 239, 241, 243, 245, 247, 249, 251, 253, 255};
static int Backlight_getCurrent_internal()
{
    int raw;
    args[0] = 0; // 选择fb0(lcd0)
    if (backlight_fd < 0)
        return 170;
    raw = ioctl(backlight_fd, DISP_LCD_GET_BRIGHTNESS, args);
    for (int i = 0; i < 256; ++i)
    {
        if (raw == gamma_lut[i])
            return i;
    }
    return 255;
}

static bool Backlight_setCurrent_internal(int new_backlight)
{
    if (backlight_fd < 0 || new_backlight < 0 || new_backlight > 255)
        return false;
    args[0] = 0;
    args[1] = gamma_lut[new_backlight];
    args[2] = 0;
    return ioctl(backlight_fd, DISP_LCD_SET_BRIGHTNESS, args) >= 0;
}

void ui_brightnessSlider_create();
void ui_brightnessSlider_show(int current_brightness);
static lv_timer_t *brightnessTimer;
static ScreenMode screen = ScreenMode::Normal;

static void refreshBacklight(lv_timer_t *timer)
{
    const int target = powerBrightness(ScreenMode::Normal, globalSettings.brightness);
    if (target != current_backlight)
    {
        current_backlight += target > current_backlight ? 1 : -1;
        Backlight_setCurrent_internal(current_backlight);
        ui_brightnessSlider_show(current_backlight);
    }
    if (target == current_backlight)
        lv_timer_pause(timer);
}

void Backlight_apply(ScreenMode mode)
{
    // A transient driver error on wake must not leave the display dark.
    static bool retry;
    static uint32_t failedAt;
    if (mode == screen && (!retry || lv_tick_elaps(failedAt) < 500))
        return;
    screen = mode;
    // Stop a user-initiated fade before blanking. Wake immediately to the
    // saved setting, without changing it or displaying a brightness slider.
    if (brightnessTimer)
        lv_timer_pause(brightnessTimer);
    current_backlight = powerBrightness(mode, globalSettings.brightness);
    retry = backlight_fd >= 0 && !Backlight_setCurrent_internal(current_backlight);
    if (retry)
        failedAt = lv_tick_get();
}

void Backlight_set(int value)
{
    globalSettings.brightness = value < 0 ? 0 : (value > 255 ? 255 : value);
    if (brightnessTimer && screen == ScreenMode::Normal)
        lv_timer_resume(brightnessTimer);
}

void Backlight_step(int direction)
{
    if (direction)
        Backlight_set(static_cast<int>(globalSettings.brightness) + (direction > 0 ? 8 : -8));
}

void Backlight_init()
{
    backlight_fd = open("/dev/disp", O_RDWR | O_CLOEXEC, 0);
    if (backlight_fd < 0)
    {
        printf("open /dev/disp failed.\n");
        return;
    }
    current_backlight = Backlight_getCurrent_internal();
    ui_brightnessSlider_create();
    brightnessTimer = lv_timer_create(refreshBacklight, 15, nullptr);
    printf("brightness init finished\n");
}
