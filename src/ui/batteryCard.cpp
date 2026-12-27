#include "my_main.h"

extern "C" const lv_img_dsc_t bolt;

namespace {
constexpr int cardX = 250, shownY = -13, hiddenY = -43;
constexpr int width = 56, height = 33;
constexpr char unknown[] = "--.--V";
MyCard card;
lv_obj_t *label, *icon;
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
