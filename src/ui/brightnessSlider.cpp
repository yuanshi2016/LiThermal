#include "my_main.h"

// 主界面滚动滚轮为调节亮度
// 亮度稳定后暂停刷新，隐藏计时器只在调节时运行。
static lv_obj_t *ui_brightnessSlider = NULL;
#define UI_BRIGHTNESSBAR_Y -60
#define UI_BRIGHTNESSBAR_X_HIDE 50
#define UI_BRIGHTNESSBAR_X_SHOW -10
#define UI_BRIGHTNESSBAR_HEIGHT_HIDE 60
#define UI_BRIGHTNESSBAR_HEIGHT_SHOW 102
static lv_timer_t *hideTimer;
static bool expanded;

void ui_brightnessSlider_create()
{
    if (ui_brightnessSlider != NULL)
        return;

    ui_brightnessSlider = lv_bar_create(lv_layer_sys());
    lv_bar_set_range(ui_brightnessSlider, 0, 255);
    lv_bar_set_value(ui_brightnessSlider, 75, LV_ANIM_OFF);
    lv_bar_set_start_value(ui_brightnessSlider, 0, LV_ANIM_OFF);
    lv_obj_set_width(ui_brightnessSlider, 40);
    lv_obj_set_height(ui_brightnessSlider, UI_BRIGHTNESSBAR_HEIGHT_SHOW);
    lv_obj_set_x(ui_brightnessSlider, UI_BRIGHTNESSBAR_X_HIDE);
    lv_obj_set_y(ui_brightnessSlider, UI_BRIGHTNESSBAR_Y);
    lv_obj_set_align(ui_brightnessSlider, LV_ALIGN_RIGHT_MID);
    lv_obj_set_style_radius(ui_brightnessSlider, 8, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ui_brightnessSlider, lv_color_hex(0xFFE99A), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui_brightnessSlider, 80, LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_set_style_radius(ui_brightnessSlider, 0, LV_PART_INDICATOR | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ui_brightnessSlider, lv_color_hex(0xFFFFFF), LV_PART_INDICATOR | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui_brightnessSlider, 255, LV_PART_INDICATOR | LV_STATE_DEFAULT);

    lv_obj_t *ui_Label4 = lv_label_create(ui_brightnessSlider);
    lv_obj_set_x(ui_Label4, 0);
    lv_obj_set_y(ui_Label4, -8);
    lv_obj_set_align(ui_Label4, LV_ALIGN_BOTTOM_MID);
    lv_label_set_text(ui_Label4, "");
    lv_obj_set_style_text_color(ui_Label4, lv_color_hex(0x000000), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_opa(ui_Label4, 200, 0);
    lv_obj_set_style_text_font(ui_Label4, &ui_font_fontawesome16, LV_PART_MAIN | LV_STATE_DEFAULT);

    hideTimer = lv_timer_create([](lv_timer_t *timer) {
        lv_timer_pause(timer);
        expanded = false;
        lv_anim_move(ui_brightnessSlider, UI_BRIGHTNESSBAR_X_HIDE, UI_BRIGHTNESSBAR_Y);
        lv_anim_size(ui_brightnessSlider, 40, UI_BRIGHTNESSBAR_HEIGHT_HIDE);
    }, 1000, nullptr);
    lv_timer_pause(hideTimer);
}

void ui_brightnessSlider_show(int current_brightness)
{
    if (!expanded)
    {
        expanded = true;
        lv_anim_move(ui_brightnessSlider, UI_BRIGHTNESSBAR_X_SHOW, UI_BRIGHTNESSBAR_Y);
        lv_anim_size(ui_brightnessSlider, 40, UI_BRIGHTNESSBAR_HEIGHT_SHOW);
    }
    lv_bar_set_value(ui_brightnessSlider, current_brightness, LV_ANIM_OFF);
    lv_timer_reset(hideTimer);
    lv_timer_resume(hideTimer);
}
