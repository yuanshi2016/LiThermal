#include "my_main.h"

static void doPoweroff()
{
    printf("Poweroff!\n");
    global_poweroff_request = true;
}
static bool poweroff_started = false;
static MyCard mycardPower;
static lv_obj_t *blackOverlay = NULL;
static lv_obj_t *lbl_power_off_prompt = NULL;
static void lv_ui_poweroff()
{
    if (blackOverlay != NULL)
        return;
    blackOverlay = lv_obj_create(lv_layer_sys());
    mycardPower.create(lv_layer_sys());
    lv_obj_set_style_border_width(blackOverlay, 0, 0);
    lv_obj_set_style_radius(blackOverlay, 0, 0);
    lv_obj_set_size(blackOverlay, 320, 240);
    lv_obj_set_style_opa(blackOverlay, 0, 0);
    lv_obj_set_style_bg_color(blackOverlay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_color(mycardPower.obj, lv_color_hex(0x000000), 0);
    lv_obj_clear_flag(mycardPower.obj, LV_OBJ_FLAG_SCROLLABLE);
    lbl_power_off_prompt = lv_label_create(mycardPower.obj);
    lv_obj_set_style_text_font(lbl_power_off_prompt, &ui_font_chinese16, 0);
    lv_obj_center(lbl_power_off_prompt);
    mycardPower.show(CARD_ANIM_NONE);
    mycardPower.move(10, 10, false);
    lv_obj_move_foreground(mycardPower.obj);
    lv_obj_move_background(blackOverlay);
}

void refresh_poweroff_key(uint64_t now)
{
    // Use the monotonic time of the current input snapshot. Animation
    // progress cannot authorize shutdown, even if a timer ran late.
    constexpr uint64_t holdMs = 4000;
    static uint64_t changedAt;
    if (HAL::key_pressed[0])
    {
        // A release and a fresh press may both have arrived between polls.
        if (!poweroff_started || HAL::key_press_event[0])
        {
            poweroff_started = true;
            changedAt = now;
            lv_ui_poweroff();
            mycardPower.size(140, 40);
        }
        const auto elapsed = now - changedAt;
        if (elapsed >= holdMs)
        {
            lv_obj_set_style_opa(blackOverlay, LV_OPA_COVER, 0);
            lv_label_set_text(lbl_power_off_prompt, "正在关机");
            lv_obj_fade_out(mycardPower.obj, 500, 0);
            doPoweroff();
            return;
        }
        lv_obj_set_style_opa(blackOverlay, elapsed * LV_OPA_COVER / holdMs, 0);
        const int seconds = (holdMs - elapsed + 999) / 1000;
        lv_label_set_text_fmt(lbl_power_off_prompt, "长按 %d 秒后关机", seconds);
        return;
    }
    if (!blackOverlay)
        return;
    if (poweroff_started)
    {
        poweroff_started = false;
        changedAt = now;
        mycardPower.size(0, 0);
    }
    const int opacity = lv_obj_get_style_opa(blackOverlay, 0);
    lv_obj_set_style_opa(blackOverlay, opacity > 8 ? opacity - 8 : 0, 0);
    if (opacity <= 8 && now - changedAt >= MY_SIZE_ANIM_DEFAULT_TIME)
    {
        lv_obj_del(blackOverlay);
        blackOverlay = nullptr;
        mycardPower.del(CARD_ANIM_NONE);
        lbl_power_off_prompt = nullptr;
    }
}
