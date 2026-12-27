#pragma once
#include "my_main.h"
namespace HAL
{
    extern bool key_pressed[3];
    extern bool key_press_event[4];          //  包括Enter
    void releaseMenuFocus();
    bool screenBlank();
    bool lowBattery();
    bool init();
    void lv_loop();
} // namespace HAL

typedef enum {
    MODE_MAINPAGE,
    MODE_MAINMENU,
    MODE_GALLERY,
    MODE_GALLERY_MENU,
    MODE_CAMERA_SETTINGS,
    MODE_SYSTEM_SETTINGS,
    MODE_DEVICE_TOOLS,
}current_mode_t;
extern current_mode_t current_mode;         // 当前设备所处模式
extern int last_encoder_direction;          // 相册和高级设置保留旋钮步数，主界面只取方向
