#include <cerrno>
#include <cstring>
#include "usbCamera.h"
#include "usbGuard.h"
#include "runtimeStats.h"
#include "bootPolicy.h"
#include "diagnosticLog.h"
#include "my_main.h"
#include "lv_drivers/display/sunxifb.h"

int main(int argc, char **argv)
{
    if (argc > 1 && !std::strcmp(argv[1], "--usb-watch"))
    {
        if (argc != 3 || !argv[2][0] || argv[2][1])
            return 1;
        // No HAL, input devices, camera connection or file writes in the guard.
        _exit(usb::Guard::watch(argv[2][0]-'0'));
    }
    const auto start = monotonicMs();
    boot::options("/mnt/UDISK");
    startupBegin(start);
    traceEvent("Application start");
    // Never log a camera URL, even while the display is still initializing.
    av_log_set_level(AV_LOG_QUIET);
    const auto launch = monotonicMs();
    const bool connecting = waitboot_start_video();
    if (connecting)
        startupMark(StartupStage::VideoStarted, launch);
    if (boot::awaitDrivers(boot::drivers, [](unsigned ms) { usleep(ms * 1000); }))
        startupMark(StartupStage::DriversReady, monotonicMs());
    if (mkdir(GALLERY_PATH, 0755) != 0 && errno != EEXIST)
        perror("Create gallery");
    if (!HAL::init())
    {
        videoPlayer.stop();
        return 1;
    }
    startupMark(StartupStage::HalReady, monotonicMs());
    startGalleryIndex();
    lv_obj_clear_flag(lv_scr_act(), LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(lv_layer_top(), LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(lv_layer_sys(), LV_OBJ_FLAG_SCROLLABLE);
    if (connecting)
        waitboot_scr_load(lv_scr_act());
    videoPlayer.watchStorage(GALLERY_PATH);
    camera_ui_init();
    switch (settings_source())
    {
    case SettingsSource::Recovered: camera_notice("SETTINGS RECOVERED\nLOW-V SHUTDOWN OFF"); break;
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
    // A worker may have handed its error to the last UI tick immediately
    // before shutdown. Keep it even if the screen has not refreshed yet.
    const bool recentError = camera_recent_save_error();
    const bool usbRestored = usb::camera.stop();
    if (!usbRestored)
        std::fprintf(stderr, "USB restore failed, reboot to return to MTP\n");
    const bool gallerySaved = stopGallery();
    const bool videoSaved = videoPlayer.stop();
    const bool photoSaved = cameraWorker.stop();
    PowerManager_stop();
    const bool logsSaved = diagnosticLog.stop();
    const bool profileSaved = profile_finish();
    const bool settingsSaved = settings_write(globalSettings);
    sync();
    const bool ok = !recentError && gallerySaved && videoSaved && photoSaved && settingsSaved && logsSaved && profileSaved;
    if (!ok)
        fprintf(stderr, "Save error: video=%d photo=%d settings=%d gallery=%d diagnostics=%d profile=%d recent=%d\n",
                videoSaved, photoSaved, settingsSaved, gallerySaved, logsSaved, profileSaved, recentError);
    if (global_poweroff_request)
    {
        if (ok)
            camera_notice("Power off");
        else
            camera_save_error("SAVE ERROR");
        lv_refr_now(nullptr);
        usleep(ok ? 500000 : 2000000);
        PowerManager_powerOff();
    }
    sunxifb_exit();
    return 0;
}
