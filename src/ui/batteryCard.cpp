#include "my_main.h"
#include "powerPolicy.h"

extern "C" const lv_img_dsc_t bolt;

namespace {
constexpr int cardX = 250, shownY = -13, hiddenY = -43;
constexpr int width = 56, height = 33;
constexpr char unknown[] = "--.--V";
MyCard card;
lv_obj_t *label, *icon;
lv_obj_t *warningLabel;
uint32_t shownCountdown;
bool expanded;
int16_t shownVoltage;
bool shownCharging;

void createCard()
{
    card.create(lv_layer_sys(), cardX, hiddenY, width, height, LV_ALIGN_TOP_LEFT);
    card.show(CARD_ANIM_NONE);
    lv_obj_clear_flag(card.obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(card.obj, 0, 0);
    lv_obj_set_style_bg_opa(card.obj, LV_OPA_50, 0);
    lv_obj_set_style_border_width(card.obj, 0, 0);
    label = lv_label_create(card.obj);
    lv_label_set_text(label, unknown);
    lv_obj_align(label, LV_ALIGN_BOTTOM_LEFT, 6, -2);
    icon = lv_img_create(card.obj);
    lv_img_set_src(icon, &bolt);
    lv_obj_align(icon, LV_ALIGN_BOTTOM_RIGHT, -5, -3);
    lv_obj_add_flag(icon, LV_OBJ_FLAG_HIDDEN);
    shownVoltage = 0;
    shownCharging = false;
    lv_obj_add_event_cb(card.obj, [](lv_event_t *) {
        card.obj = nullptr;
        expanded = false;
    }, LV_EVENT_DELETE, nullptr);
}
}

void battery_power_status(const PowerState &state)
{
    if (!state.warning || state.shutdown)
    {
        if (warningLabel && !lv_obj_has_flag(warningLabel, LV_OBJ_FLAG_HIDDEN))
            lv_obj_add_flag(warningLabel, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    const bool refresh = !warningLabel || lv_obj_has_flag(warningLabel, LV_OBJ_FLAG_HIDDEN) ||
                         shownCountdown != state.countdown;
    if (!warningLabel)
    {
        warningLabel = lv_label_create(lv_layer_sys());
        lv_obj_set_style_bg_color(warningLabel, lv_color_hex(0x921c16), 0);
        lv_obj_set_style_bg_opa(warningLabel, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_all(warningLabel, 4, 0);
        lv_obj_set_style_text_color(warningLabel, lv_color_white(), 0);
        lv_obj_set_style_text_align(warningLabel, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_add_event_cb(warningLabel, [](lv_event_t *) {
            warningLabel = nullptr;
        }, LV_EVENT_DELETE, nullptr);
    }
    if (refresh)
    {
        shownCountdown = state.countdown;
        lv_obj_align(warningLabel, LV_ALIGN_TOP_MID, 0, state.countdown ? 28 : 3);
        if (state.countdown)
            lv_label_set_text_fmt(warningLabel, "LOW BATTERY   OFF IN %u s\nPress any key to cancel", unsigned(state.countdown));
        else
            lv_label_set_text(warningLabel, "LOW BATTERY");
        lv_obj_clear_flag(warningLabel, LV_OBJ_FLAG_HIDDEN);
    }
    // Opening the advanced panel can cover an unchanged warning on this layer.
    if (lv_obj_get_child(lv_layer_sys(), -1) != warningLabel)
        lv_obj_move_foreground(warningLabel);
}

void battery_card_check()
{
    const bool visible = current_mode == MODE_MAINMENU;
    PowerManager_watchBattery(visible);
    if (expanded != visible)
    {
        expanded = visible;
        if (!card.obj)
            createCard();
        lv_anim_del(card.obj, nullptr);
        card.move(cardX, visible ? shownY : hiddenY);
    }
    if (!visible)
        return;

    int16_t mv;
    bool charging;
    if (!PowerManager_getBattery(mv, charging))
    {
        mv = 0;
        charging = false;
    }
    if (shownVoltage != mv)
    {
        shownVoltage = mv;
        if (mv)
            lv_label_set_text_fmt(label, "%d.%02dV", mv / 1000, mv % 1000 / 10);
        else
            lv_label_set_text(label, unknown);
    }
    if (shownCharging != charging)
    {
        shownCharging = charging;
        card.size(width + (charging ? bolt.header.w : 0), height, false);
        if (charging)
            lv_obj_clear_flag(icon, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(icon, LV_OBJ_FLAG_HIDDEN);
    }
}
