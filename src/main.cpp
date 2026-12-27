#include <cerrno>
#include "runtimeStats.h"
#include "my_main.h"
#include "lv_drivers/display/sunxifb.h"

int main()
{
    traceEvent("Application start");
    // Preserve the original one-second grace period on slow boots, but
    // proceed immediately when the board drivers already exist.
    for (int i = 0; i < 40; ++i)
    {
        if (access("/dev/fb0", R_OK | W_OK) == 0 && access("/dev/disp", R_OK | W_OK) == 0 &&
            access("/dev/g2d", R_OK | W_OK) == 0 && access("/dev/ion", R_OK | W_OK) == 0 &&
            access("/dev/input/event0", R_OK) == 0 && access("/dev/input/event2", R_OK) == 0 &&
            access("/dev/ttyS3", R_OK | W_OK) == 0)
            break;
        usleep(25000);
    }
    // Do not let FFmpeg log RTSP URLs containing credentials.
    av_log_set_level(AV_LOG_QUIET);
    if (mkdir(GALLERY_PATH, 0755) != 0 && errno != EEXIST)
        perror("Create gallery");
    if (!HAL::init())
        return 1;
    startGalleryIndex();
    lv_obj_clear_flag(lv_scr_act(), LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(lv_layer_top(), LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(lv_layer_sys(), LV_OBJ_FLAG_SCROLLABLE);
    waitboot_scr_load(lv_scr_act());
    videoPlayer.watchStorage(GALLERY_PATH);
    camera_ui_init();
    switch (settings_source())
    {
    case SettingsSource::Recovered: camera_notice("SETTINGS RECOVERED"); break;
    case SettingsSource::Damaged: camera_notice("SETTINGS RESET"); break;
    case SettingsSource::Unsupported: camera_notice("NEWER SETTINGS FILE"); break;
    case SettingsSource::Unavailable: camera_notice("SETTINGS UNAVAILABLE"); break;
    default: break;
    }
    widget_graph_create();
    widget_graph_updateSettings();
    ui_crosshairs_create();
    cameraWorker.start();
    HAL::lv_loop();

    // No more UI callbacks may enqueue work. Join before asking the STC8 to cut power.
    const bool gallerySaved = stopGallery();
    const bool videoSaved = videoPlayer.stop();
    const bool photoSaved = cameraWorker.stop();
    PowerManager_stop();
    const bool settingsSaved = settings_write(globalSettings);
    sync();
    const bool ok = gallerySaved && videoSaved && photoSaved && settingsSaved;
    if (!ok)
        fprintf(stderr, "Save error: video=%d photo=%d settings=%d gallery=%d\n",
                videoSaved, photoSaved, settingsSaved, gallerySaved);
    if (global_poweroff_request)
    {
        camera_notice(ok ? "Power off" : "SAVE ERROR");
        lv_refr_now(nullptr);
        usleep(ok ? 500000 : 2000000);
        PowerManager_powerOff();
    }
    sunxifb_exit();
    return 0;
}
