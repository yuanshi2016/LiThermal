#include "my_main.h"
#include "cameraConfig.h"
#include "lottie_jsons.h"

extern "C" const lv_img_dsc_t bootlogo_full;
namespace
{
lv_obj_t *bootLayer, *progress, *animation;
enum class Stage { Usb, Server, Stream, Ready };
Stage stage;

void showAnimation(const char *json)
{
    if (animation)
        lv_obj_del(animation);
    animation = lv_rlottie_create_from_raw(bootLayer, 260, 120, json);
    if (!animation)
        return;
    lv_obj_align(animation, LV_ALIGN_CENTER, 0, -20);
    lv_obj_move_background(animation); // Keep the fading logo above the animation.
    if (stage == Stage::Ready)
    {
        // The final segment of the original transition shows the green Idle panel.
        lv_rlottie_set_current_frame(animation, 90);
        lv_rlottie_set_play_mode(animation, LV_RLOTTIE_CTRL_PAUSE);
    }
}
}

// All widget changes stay on the LVGL thread. The bar shows milestones,
// never a countdown that might delay connecting or presenting a frame.
bool waitboot_update(VideoLink link, bool firstFrame)
{
    if (!bootLayer || stage == Stage::Ready)
        return false;
    const Stage next = firstFrame ? Stage::Ready :
                       link == VideoLink::StreamOpen ? Stage::Stream :
                       link == VideoLink::OpeningStream ? Stage::Server : Stage::Usb;
    if (stage == next)
        return true;
    const Stage previous = stage;
    stage = next;
    if (stage == Stage::Ready)
    {
        showAnimation(lottie_connecting_json);
        lv_bar_set_value(progress, 100, LV_ANIM_ON);
        // Preview is already being faded in above this layer over 500 ms.
        lv_obj_del_delayed(bootLayer, 450);
        return false;
    }
    if (stage == Stage::Usb)
        showAnimation(lottie_stage1_json);
    else if (previous == Stage::Usb)
        showAnimation(lottie_stage2_json);
    lv_bar_set_value(progress, stage == Stage::Usb ? 12 : stage == Stage::Server ? 58 : 86, LV_ANIM_ON);
    return true;
}

bool waitboot_start_video()
{
    // The video worker owns usb0 detection, address configuration and retries.
    const auto &config = cameraConfig();
    if (!config.valid())
    {
        fprintf(stderr, "Camera configuration error: %s\n", config.error);
        return false;
    }
    videoPlayer.start(config.rtspUrl());
    return true;
}

void waitboot_scr_load(lv_obj_t *parent)
{
    if (bootLayer)
        return;
    bootLayer = lv_obj_create(parent);
    lv_obj_remove_style_all(bootLayer);
    lv_obj_set_size(bootLayer, PreviewWidth, PreviewHeight);
    lv_obj_center(bootLayer);
    lv_obj_clear_flag(bootLayer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(bootLayer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(bootLayer, [](lv_event_t *) { bootLayer = progress = animation = nullptr; },
                        LV_EVENT_DELETE, nullptr);

    stage = Stage::Usb;
    showAnimation(lottie_stage1_json);
    progress = lv_bar_create(bootLayer);
    lv_obj_set_size(progress, 220, 6);
    lv_obj_align(progress, LV_ALIGN_CENTER, 0, 70);
    lv_obj_set_style_bg_color(progress, lv_color_hex(0x087cbf), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(progress, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(progress, lv_color_hex(0x11e6ff), LV_PART_INDICATOR);
    lv_obj_set_style_anim_time(progress, 200, 0);
    lv_bar_set_value(progress, 12, LV_ANIM_OFF);
    auto *logo = lv_img_create(bootLayer);
    lv_img_set_src(logo, &bootlogo_full);
    lv_obj_center(logo);
    lv_obj_fade_out(logo, 500, 0);
    lv_obj_del_delayed(logo, 500);

    // Allow a cold TB4117 to bring up USB and RTSP. After this UI-only
    // timeout the normal offline label takes over while retries continue.
    lv_obj_del_delayed(bootLayer, 30000);
}
