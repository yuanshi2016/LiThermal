#include "my_main.h"
#include "cameraConfig.h"
#include "deviceTools.h"
#include "thermalMonitor.h"
#include "lottie_rec.h"
#include "runtimeStats.h"
#include <cstdio>
#include <cstring>

static_assert(sizeof(lv_color_t) == 4, "The camera preview uses BGRA pixels");
TemperatureSample uiTemperature;
static VideoStatus video{};
static bool logRecording;
static lv_img_dsc_t image{};
static lv_obj_t *preview, *statusLabel, *recDot, *recAnimation;

// A late photo/settings event must not replace a recording failure before
// the next display refresh. Both messages fit on separate lines.
struct Notice
{
    lv_obj_t *label;
    uint64_t until;

    void show(const char *text)
    {
        lv_label_set_text(label, text);
        lv_obj_clear_flag(label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(label);
        until = monotonicMs() + 2000;
    }

    void expire(uint64_t now)
    {
        if (until && now >= until)
        {
            until = 0;
            lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
        }
    }
};
static Notice notice{}, recordingNotice{}, timelineNotice{};

static lv_obj_t *makeLabel(lv_obj_t *parent, lv_align_t align, int y)
{
    auto *label = lv_label_create(parent);
    lv_obj_set_style_bg_color(label, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(label, LV_OPA_80, 0);
    lv_obj_set_style_pad_all(label, 3, 0);
    lv_obj_align(label, align, 0, y);
    lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
    return label;
}


static lv_obj_t *controlLabel, *storageLabel, *alarmLabel, *peakLabel;
static ThermalMonitor monitor;
void camera_reset_peak() { monitor.resetPeak(); }
static CameraControlState controlState = CameraControlState::Idle;

static lv_obj_t *indicator(lv_align_t alignment, int x)
{
    auto *label = makeLabel(lv_layer_top(), alignment, 4);
    lv_obj_set_x(label, x);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(0xffca84), 0);
    return label;
}

static void indicate(lv_obj_t *label, const char *text)
{
    if (!*text)
    {
        if (!lv_obj_has_flag(label, LV_OBJ_FLAG_HIDDEN))
            lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (strcmp(lv_label_get_text(label), text))
        lv_label_set_text(label, text);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_HIDDEN);
}

static const char *photoError(StorageError error)
{
    switch (error)
    {
    case StorageError::Full: return "STORAGE FULL";
    case StorageError::ReadOnly: return "STORAGE READ ONLY";
    case StorageError::Changed: return "STORAGE CHANGED";
    default: return "PHOTO ERROR";
    }
}

static void updateIndicators(const CameraEvents &events, bool live, uint64_t now)
{
    static uint64_t pendingSince;
    if (events.control != controlState)
    {
        controlState = events.control;
        pendingSince = now;
    }
    const char *control = "";
    if (live && video.session)
    {
        if (controlState == CameraControlState::Failed)
            control = "CFG FAILED";
        else if (controlState == CameraControlState::Retrying)
            control = "CFG RETRY";
        else if (controlState == CameraControlState::Pending && now - pendingSince > 500)
            control = "CFG PENDING";
    }
    indicate(controlLabel, control);

    const char *warning = "";
    char peak[36]{};
    if (live)
    {
        if (monitor.high() || monitor.low())
            warning = monitor.high() && monitor.low() ? "HIGH + LOW" : monitor.high() ? "HIGH TEMP" : "LOW TEMP";
        if (monitor.hasPeak())
            snprintf(peak, sizeof(peak), "PEAK %.1f °C", double(monitor.peak()));
    }
    indicate(alarmLabel, warning);
    indicate(peakLabel, peak);

    const auto &space = video.storage;
    char text[32]{};
    if (live && space.checkedMs && now - space.checkedMs < 15000)
    {
        if (space.error == StorageError::ReadOnly)
            strcpy(text, "READ ONLY");
        else if (space.error == StorageError::Full)
            strcpy(text, "STORAGE FULL");
        else if (space.error != StorageError::None)
            strcpy(text, "CHECK STORAGE");
        else if (space.estimateValid && video.recording == RecordState::Recording)
        {
            const uint64_t left = space.remainingSeconds;
            if (left < 60)
                snprintf(text, sizeof(text), "~%u s left", unsigned(left));
            else
                snprintf(text, sizeof(text), "~%llu min left", (unsigned long long)(left / 60));
        }
        else if (space.availableBytes < 16 * 1024 * 1024)
            snprintf(text, sizeof(text), "%u MiB free", unsigned(space.availableBytes >> 20));
    }
    indicate(storageLabel, text);
}

void camera_ui_init()
{
    image.header.w = PreviewWidth;
    image.header.h = PreviewHeight;
    image.header.cf = LV_IMG_CF_TRUE_COLOR;
    image.data_size = PreviewBytes;
    preview = lv_img_create(lv_scr_act());
    lv_obj_center(preview);
    lv_obj_add_flag(preview, LV_OBJ_FLAG_HIDDEN);
    statusLabel = makeLabel(lv_layer_top(), LV_ALIGN_BOTTOM_MID, -3);
    notice.label = makeLabel(lv_layer_sys(), LV_ALIGN_CENTER, 0);
    recordingNotice.label = makeLabel(lv_layer_sys(), LV_ALIGN_CENTER, -30);
    timelineNotice.label = makeLabel(lv_layer_sys(), LV_ALIGN_CENTER, 30);
    recDot = lv_obj_create(lv_layer_top());
    lv_obj_set_size(recDot, 9, 9);
    lv_obj_align(recDot, LV_ALIGN_TOP_RIGHT, -8, 8);
    lv_obj_set_style_radius(recDot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(recDot, 0, 0);
    lv_obj_set_style_bg_color(recDot, lv_color_hex(0xff0000), 0);
    lv_obj_add_flag(recDot, LV_OBJ_FLAG_HIDDEN);
    controlLabel = indicator(LV_ALIGN_TOP_LEFT, 4);
    storageLabel = indicator(LV_ALIGN_TOP_RIGHT, -21);
    alarmLabel = indicator(LV_ALIGN_TOP_MID, 0);
    lv_obj_set_y(alarmLabel, 26);
    lv_obj_set_style_bg_color(alarmLabel, lv_color_hex(0xa72e22), 0);
    lv_obj_set_style_text_color(alarmLabel, lv_color_white(), 0);
    peakLabel = indicator(LV_ALIGN_TOP_MID, 0);
    lv_obj_set_style_text_color(peakLabel, lv_color_hex(0x8cead5), 0);
}

void camera_notice(const char *text)
{
    notice.show(text);
}

static void flash()
{
    auto *mask = lv_obj_create(lv_scr_act());
    lv_obj_set_size(mask, PreviewWidth, PreviewHeight);
    lv_obj_set_style_border_width(mask, 0, 0);
    lv_obj_set_style_bg_color(mask, globalSettings.useBlackFlashBang ? lv_color_black() : lv_color_white(), 0);
    lv_obj_set_style_radius(mask, 0, 0);
    lv_obj_set_style_opa(mask, 128, 0);
    lv_obj_fade_out(mask, 300, 0);
    lv_obj_del_delayed(mask, 300);
}

static void showRecording(RecordState state)
{
    if (recAnimation)
        lv_obj_del(recAnimation);
    lv_obj_add_flag(recDot, LV_OBJ_FLAG_HIDDEN);
    switch (state)
    {
    case RecordState::Recording:
        recAnimation = lv_rlottie_create_from_raw(lv_layer_top(), 200, 200, lottie_rec);
        if (recAnimation)
        {
            lv_obj_center(recAnimation);
            lv_rlottie_set_play_mode(recAnimation, LV_RLOTTIE_CTRL_PLAY);
            lv_obj_add_event_cb(recAnimation, [](lv_event_t *) { recAnimation = nullptr; },
                                LV_EVENT_DELETE, nullptr);
            lv_obj_del_delayed(recAnimation, 5000);
        }
        lv_obj_clear_flag(recDot, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(recDot);
        break;
    case RecordState::Saved:
        flash();
        break;
    case RecordState::BufferFull:
        recordingNotice.show("REC STOPPED - BUFFER FULL");
        break;
    case RecordState::StorageFull:
        recordingNotice.show("REC STOPPED - LOW SPACE");
        break;
    case RecordState::StorageReadOnly:
        recordingNotice.show("REC - READ ONLY");
        break;
    case RecordState::StorageChanged:
        recordingNotice.show("REC - STORAGE CHANGED");
        break;
    case RecordState::Error:
        recordingNotice.show("REC ERROR");
        break;
    case RecordState::Interrupted:
        recordingNotice.show("REC STOPPED - VIDEO LOST");
        break;
    default:
        break;
    }
}

void camera_ui_update()
{
    static bool covered;
    static uint64_t visibleAt;
    unsigned brightness, contrast;
    device::previewTone(globalSettings, brightness, contrast);
    videoPlayer.setPreviewTone(brightness, contrast);
    const bool hidePreview = galleryCoversPreview() || device::coversPreview();
    if (covered != hidePreview)
    {
        covered = hidePreview;
        videoPlayer.setPreviewVisible(!covered);
        if (!covered)
            visibleAt = monotonicMs();
    }
    const auto previous = video;
    video = videoPlayer.poll();
    const uint64_t now = monotonicMs();
    const bool fresh = video.fresh(now);
    if (fresh && video.newFrame)
    {
        if (video.session != previous.session)
            traceEvent("First preview frame delivered to LVGL");
        waitboot_on_frame();
        image.data = video.newFrame;
        lv_img_set_src(preview, &image);
        lv_obj_clear_flag(preview, LV_OBJ_FLAG_HIDDEN);
        if (!previous.session)
            lv_obj_fade_in(preview, 500, 0);
        lv_obj_invalidate(preview);
    }
    if (!fresh && !lv_obj_has_flag(preview, LV_OBJ_FLAG_HIDDEN))
        lv_obj_add_flag(preview, LV_OBJ_FLAG_HIDDEN);

    notice.expire(now);
    timelineNotice.expire(now);
    if (video.stoppingError == RecordState::Idle)
        recordingNotice.expire(now);

    const bool live = !covered && (current_mode == MODE_MAINPAGE || current_mode == MODE_CAMERA_SETTINGS);
    CameraEvents events;
    // Never paint current HTTP data over a stalled RTSP frame. A short gap
    // can also occur entirely between two UI ticks, without a reconnection.
    const bool gap = video.session && video.session == previous.session &&
                     video.continuousSinceMs != previous.continuousSinceMs;
    const auto previousTemperature = uiTemperature;
    // Latch the setting at Start. Opening a menu must not interrupt a clip.
    if (video.recording != RecordState::Starting && video.recording != RecordState::Recording)
        logRecording = false;
    uiTemperature = cameraWorker.update(video.session, live && fresh && !gap, globalSettings, events, logRecording);
    if (logRecording)
        videoPlayer.setTemperature(events.recordingSample);
    if (gap || !fresh || (uiTemperature.state != TemperatureState::Idle &&
                          uiTemperature.receivedMs < video.continuousSinceMs))
        uiTemperature = {};
    if (uiTemperature.state == TemperatureState::Valid &&
        (previousTemperature.state != TemperatureState::Valid || previousTemperature.session != video.session))
        traceEvent("Temperature valid");
    monitor.update(uiTemperature, video.session, monotonicMs(), globalSettings);
    updateIndicators(events, live, now);
    if (video.timelineError)
    {
        logRecording = false;
        timelineNotice.show("TEMP LOG ERROR");
    }
    if (events.photoSaved)
        flash();
    if (events.photoFailed && events.settingsFailed)
        camera_notice("SAVE ERROR");
    else if (events.photoFailed)
        camera_notice(events.photoOutOfMemory ? "PHOTO - LOW MEMORY" : photoError(events.photoError));
    else if (events.settingsFailed)
        camera_notice("SETTINGS ERROR");
    else if (events.calibrationFailed)
        camera_notice("CALIBRATION ERROR");

    // Warn immediately while packets drain, without repeating the same
    // notice at completion. A later write failure supersedes the warning.
    if (video.recordingDisplay() != previous.recordingDisplay())
        showRecording(video.recordingDisplay());

    const char *status = "";
    if (live)
    {
        if (!cameraConfig().valid())
            status = "CAMERA CONFIG ERROR";
        else if (!video.session)
            status = "VIDEO OFFLINE";
        else if (!fresh)
            status = now - visibleAt >= PreviewTimeoutMs ? "VIDEO HOLD" : "";
        else if (uiTemperature.state == TemperatureState::Frozen)
            status = "TEMP HOLD";
        else if (uiTemperature.state == TemperatureState::Stale)
            status = "TEMP --";
    }
    static std::string lastStatus;
    if (lastStatus != status)
    {
        lastStatus = status;
        if (*status)
        {
            lv_label_set_text(statusLabel, status);
            lv_obj_clear_flag(statusLabel, LV_OBJ_FLAG_HIDDEN);
        }
        else
            lv_obj_add_flag(statusLabel, LV_OBJ_FLAG_HIDDEN);
    }
    ui_crosshairs_updatePos();
    widget_graph_check_visibility();
}

bool camera_media_busy()
{
    return cameraWorker.capturePending() || video.recording == RecordState::Starting ||
           video.recording == RecordState::Recording || video.recording == RecordState::Stopping;
}

static bool canCapture()
{
    if (!video.fresh(monotonicMs()))
        return false;
    if (galleryIndexBusy())
    {
        camera_notice("GALLERY SCANNING");
        return false;
    }
    return true;
}

void camera_take_photo_from_stream() try
{
    if (!canCapture() || cameraWorker.capturePending())
        return;
    std::vector<uint8_t> pixels;
    if (globalSettings.preserveUI)
    {
        pixels.resize(PreviewBytes);
        lv_img_dsc_t capture{};
        if (lv_snapshot_take_to_buf(lv_scr_act(), LV_IMG_CF_TRUE_COLOR, &capture,
                                    pixels.data(), pixels.size()) != LV_RES_OK ||
            capture.header.w != PreviewWidth || capture.header.h != PreviewHeight)
        {
            camera_notice("SNAPSHOT ERROR");
            return;
        }
    }
    const auto base = allocateCaptureTarget();
    if (!base || !cameraWorker.capture(base, std::move(pixels)))
        camera_notice(galleryIndexBusy() ? "GALLERY SCANNING" : "PHOTO ERROR");
}
catch (const std::bad_alloc &)
{
    camera_notice("PHOTO - LOW MEMORY");
}

void camera_record_toggle_dump_stream() try
{
    if (video.recording == RecordState::Recording || video.recording == RecordState::Starting)
    {
        videoPlayer.stopRecording();
        video.recording = RecordState::Stopping;
        showRecording(video.recording);
    }
    else if (video.recording != RecordState::Stopping && canCapture())
    {
        if (videoPlayer.startRecording(allocateCaptureTarget(), globalSettings.recordTemperature))
        {
            logRecording = globalSettings.recordTemperature;
            video.recording = RecordState::Starting;
        }
        else if (galleryIndexBusy())
            camera_notice("GALLERY SCANNING");
        else
            recordingNotice.show("REC ERROR");
    }
}
catch (const std::bad_alloc &)
{
    recordingNotice.show("REC - LOW MEMORY");
}
