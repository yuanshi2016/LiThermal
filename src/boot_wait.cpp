#include "my_main.h"
#include "cameraConfig.h"
#include "lottie_jsons.h"

extern "C" const lv_img_dsc_t bootlogo_full;
static lv_obj_t *bootLayer;

// Called on the LVGL thread after the preview consumes a decoded frame.
void waitboot_on_frame()
{
    if (bootLayer)
        lv_obj_del(bootLayer);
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
    lv_obj_add_event_cb(bootLayer, [](lv_event_t *) { bootLayer = nullptr; },
                        LV_EVENT_DELETE, nullptr);

    auto *waiting = lv_rlottie_create_from_raw(bootLayer, 260, 120, lottie_stage1_json);
    if (waiting)
        lv_obj_center(waiting);
    auto *logo = lv_img_create(bootLayer);
    lv_img_set_src(logo, &bootlogo_full);
    lv_obj_center(logo);
    lv_obj_fade_out(logo, 500, 0);
    lv_obj_del_delayed(logo, 500);

    // Limit animation work on a disconnected device. The offline indicator and
    // background reconnect loop are independent of this purely visual timeout.
    lv_obj_del_delayed(bootLayer, 8000);
}
