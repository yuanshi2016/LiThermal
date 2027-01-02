#include "my_main.h"
#include "cameraConfig.h"
#include "deviceTools.h"
#include "diagnosticLog.h"
#include "lv_drivers/display/sunxifb.h"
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

// Recording and timeline failures have independent rows. On the shared row
// an ordinary status must not replace a save failure before it can be read.
struct Notice
{
    lv_obj_t *label;
    uint64_t until;
    bool failure, deferred;

    bool failed(uint64_t now) const { return failure && (deferred || now < until); }

    void raise()
    {
        // The power poll puts an active battery prompt last on the system
        // layer. Leave that slot alone, including during the shutdown timer.
        lv_obj_move_to_index(label, HAL::lowBattery() ? -2 : -1);
    }

    void show(const char *text, bool error = false)
    {
        const auto now = monotonicMs();
        if (!error && failed(now))
            return;
        lv_label_set_text(label, text);
        lv_obj_clear_flag(label, LV_OBJ_FLAG_HIDDEN);
        raise();
        failure = error;
        deferred = HAL::screenBlank();
        until = now + 2000;
    }

    void update(uint64_t now, bool hold, bool openedTools)
    {
        if (!until)
            return;
        if (hold)
            deferred = true;
        else if (deferred)
        {
            // Give the user the full reading time after wake or finalization.
            deferred = false;
            until = now + 2000;
        }
        else if (now >= until)
        {
            until = 0;
            lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
            return;
        }
        // Tools can open later in the same input tick as a failed write.
        // Reorder once on entry, never on every preview or battery update.
        if (openedTools)
            raise();
    }
};
static Notice notice{}, recordingNotice{}, timelineNotice{};

bool camera_recent_save_error()
{
    const auto now = monotonicMs();
    return notice.failed(now) || recordingNotice.failed(now) || timelineNotice.failed(now);
}

static lv_obj_t *makeLabel(lv_obj_t *parent, lv_align_t align, int y)
{
    auto *label = lv_label_create(parent);
    lv_obj_set_style_bg_color(label, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(label, LV_OPA_80, 0);
    // Top and system layers do not inherit the screen theme's text color.
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_style_pad_all(label, 3, 0);
    lv_obj_align(label, align, 0, y);
    lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
    return label;
}


static lv_obj_t *controlLabel, *storageLabel, *alarmLabel, *peakLabel, *usbLabel;
static device::UsbStatus usbStatus;

void camera_usb_status(const device::UsbStatus &status)
{
    usbStatus = status;
}

static bool usbSwitching() { return usbStatus.state == device::UsbState::Switching; }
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
    if (lv_obj_has_flag(label, LV_OBJ_FLAG_HIDDEN))
        lv_obj_clear_flag(label, LV_OBJ_FLAG_HIDDEN);
}

static void updateUsbIndicator(bool live)
{
    using device::UsbMode;
    using device::UsbState;
    const bool screen = usbStatus.mode == UsbMode::Screen;
    const bool failed = usbStatus.state == UsbState::RestoreFailed || usbStatus.state == UsbState::Failed;
    if (!live || (!failed && !usbSwitching() && usbStatus.mode == UsbMode::Mtp))
    {
        indicate(usbLabel, "");
        return;
    }

    // Keep the privacy warning visible even before the host starts reading.
    // FPS belongs in the tools page, not in a constantly changing overlay.
    const char *text = screen ? (usbStatus.temperature ? "SCREEN+TEMP" : "USB SCREEN") :
                              (usbStatus.temperature ? "USB+TEMP" : "USB");
    if (failed)
        text = usbStatus.state == UsbState::RestoreFailed ? "MTP ERROR" : "USB ERROR";
    else if (usbSwitching())
        text = "USB...";
    indicate(usbLabel, text);
    const bool streaming = usbStatus.state == UsbState::Streaming && !usbStatus.blank;
    const auto color = lv_color_hex(failed || screen ? 0xff937f : streaming ? 0x8cead5 : 0xffca84);
    if (lv_obj_get_style_text_color(usbLabel, LV_PART_MAIN).full != color.full)
        lv_obj_set_style_text_color(usbLabel, color, 0);

    // Reserve a 100x21 slot below the top status row or above the bottom
    // one. Give temperature labels room on either side of their markers.
    static unsigned corner;
    const auto &t = uiTemperature.value;
    auto penalty = [&](unsigned index) {
        const bool right = index & 1, bottom = index & 2;
        auto near = [&](const auto &p) {
            return (bottom ? p.positionY >= .55f : p.positionY <= .40f) &&
                   (right ? p.positionX >= .40f : p.positionX <= .60f);
        };
        if (uiTemperature.state == TemperatureState::Valid &&
            ((globalSettings.enableMaxValueDisplay && near(t.MaxTemperaturePoint)) ||
             (globalSettings.enableMinValueDisplay && near(t.MinTemperaturePoint))))
            return 2;
        const auto graph = globalSettings.graphPos;
        return int(globalSettings.enableGraph && (graph >= 2) == bottom &&
                   (globalSettings.graphSize || (graph == 1 || graph == 2) == right));
    };
    auto best = corner;
    auto score = penalty(best);
    for (unsigned i = 0; i < 4 && score; ++i)
    {
        const auto candidate = penalty(i);
        if (candidate < score)
        {
            best = i;
            score = candidate;
        }
    }
    if (corner != best)
    {
        corner = best;
        lv_obj_set_pos(usbLabel, corner & 1 ? 216 : 4, corner & 2 ? 176 : 26);
    }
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
    // The middle notice can use two lines for a filename or recovery status.
    constexpr int noticeSpacing = 34;
    notice.label = makeLabel(lv_layer_sys(), LV_ALIGN_CENTER, 0);
    recordingNotice.label = makeLabel(lv_layer_sys(), LV_ALIGN_CENTER, -noticeSpacing);
    timelineNotice.label = makeLabel(lv_layer_sys(), LV_ALIGN_CENTER, noticeSpacing);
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
    usbLabel = indicator(LV_ALIGN_TOP_LEFT, 4);
    lv_obj_set_y(usbLabel, 26);
}

void camera_notice(const char *text)
{
    notice.show(text);
}

void camera_save_error(const char *text)
{
    notice.show(text, true);
}

static DiagnosticSnapshot diagnostics;
static bool exporting;

void camera_export_diagnostics()
{
    if (usbSwitching())
        return;
    diagnostics.boot = startupStats();
    diagnostics.system = systemStats(monotonicMs());
    if (exporting)
        camera_notice("DIAGNOSTICS BUSY");
    else if ((exporting = diagnosticLog.requestExport(diagnostics)))
        camera_notice("SAVING DIAGNOSTICS");
    else
        camera_save_error("DIAGNOSTICS ERROR");
}

static void updateDiagnostics(const VideoStatus &previous, const CameraEvents &events, uint64_t now,
                              bool visible, bool fresh)
{
    using Event = DiagnosticEvent;
    static const uint64_t started = now;
    static bool stalled, low, requested;
    static StorageError lastStorage;
    static CameraControlState lastControl;
    const bool record = device::statsRequested();
    if (record != requested)
    {
        requested = record;
        videoPlayer.setStatsEnabled(record || runtimeStatsEnabled());
    }

    const auto display = sunxifb_get_stats();
    if (display.cache_failures != diagnostics.cacheFailures || display.blit_failures != diagnostics.blitFailures ||
        display.pan_failures != diagnostics.panFailures || display.dropped != diagnostics.dropped)
        diagnosticLog.record(Event::DisplayFailed);
    if (video.session != previous.session)
    {
        if (previous.session)
            diagnosticLog.record(Event::VideoDisconnected);
        if (video.session)
            diagnosticLog.record(Event::VideoConnected);
    }
    // A deliberately hidden panel also resets frameMs.
    const bool hold = visible && video.session && video.frameMs && !fresh;
    if (hold && !stalled)
        diagnosticLog.record(Event::VideoStalled);
    stalled = hold;
    if (events.sampling.frozen > diagnostics.sampling.frozen)
        diagnosticLog.record(Event::SampleFrozen);
    if (events.sampling.failures > diagnostics.sampling.failures)
        diagnosticLog.record(Event::SampleFailed);
    if (events.control != lastControl && events.control == CameraControlState::Failed)
        diagnosticLog.record(Event::ControlFailed);
    lastControl = events.control;
    if (events.photoSaved)
        diagnosticLog.record(Event::PhotoSaved);
    if (events.photoFailed)
        diagnosticLog.record(Event::PhotoFailed);
    if (events.calibrationFailed)
        diagnosticLog.record(Event::CalibrationFailed);
    if (events.settingsFailed)
        diagnosticLog.record(Event::SettingsFailed);
    if (video.recordingDisplay() != previous.recordingDisplay())
    {
        switch (video.recordingDisplay())
        {
        case RecordState::Recording: diagnosticLog.record(Event::RecordingStarted); break;
        case RecordState::Saved: diagnosticLog.record(Event::RecordingSaved); break;
        case RecordState::Starting:
        case RecordState::Idle:
        case RecordState::Stopping: break;
        default: diagnosticLog.record(Event::RecordingFailed); break;
        }
    }
    if (video.timelineError || (video.storage.error != lastStorage && video.storage.error != StorageError::None))
        diagnosticLog.record(Event::StorageFailed);
    lastStorage = video.storage.error;
    if (!low && HAL::lowBattery())
        diagnosticLog.record(Event::LowBattery);
    low = HAL::lowBattery();
    diagnostics.uptimeMs = now - started;
    diagnostics.videoSession = video.session;
    diagnostics.sampling = events.sampling;
    diagnostics.storage = video.storage;
    diagnostics.flips = display.flips;
    diagnostics.cacheFailures = display.cache_failures;
    diagnostics.blitFailures = display.blit_failures;
    diagnostics.panFailures = display.pan_failures;
    diagnostics.cpuFallbacks = display.cpu_fallbacks;
    diagnostics.dropped = display.dropped;
    if (requested || runtimeStatsEnabled() || diagnostics.video.enabled)
    {
        diagnostics.boot = startupStats();
        diagnostics.system = systemStats(now);
        diagnostics.video = videoPlayer.stats();
        device::refreshMetrics(diagnostics, now);
    }
    if (exporting)
    {
        const auto status = diagnosticLog.status();
        if (status.state == DiagnosticExport::Failed || status.state == DiagnosticExport::Saved)
        {
            exporting = false;
            if (status.state == DiagnosticExport::Saved)
                camera_notice(status.filename);
            else
                camera_save_error("DIAGNOSTICS ERROR");
        }
    }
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
        recordingNotice.show("REC STOPPED - BUFFER FULL", true);
        break;
    case RecordState::StorageFull:
        recordingNotice.show("REC STOPPED - LOW SPACE", true);
        break;
    case RecordState::StorageReadOnly:
        recordingNotice.show("REC - READ ONLY", true);
        break;
    case RecordState::StorageChanged:
        recordingNotice.show("REC - STORAGE CHANGED", true);
        break;
    case RecordState::Error:
        recordingNotice.show("REC ERROR", true);
        break;
    case RecordState::Interrupted:
        recordingNotice.show("REC STOPPED - VIDEO LOST", true);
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
    videoPlayer.setPreviewQuality(device::previewQuality(globalSettings));
    const bool blank = HAL::screenBlank();
    const bool hidePreview = blank || galleryCoversPreview() || device::coversPreview();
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
    const bool booting = waitboot_update(video.link, fresh && video.newFrame);
    if (fresh && video.newFrame)
    {
        if (video.session != previous.session)
            traceEvent("First preview frame delivered to LVGL");
        image.data = video.newFrame;
        lv_img_set_src(preview, &image);
        static bool firstDelivery = true;
        if (firstDelivery)
        {
            firstDelivery = false;
            startupMark(StartupStage::Preview, monotonicMs());
        }
        lv_obj_clear_flag(preview, LV_OBJ_FLAG_HIDDEN);
        if (!previous.session)
            lv_obj_fade_in(preview, 500, 0);
        lv_obj_invalidate(preview);
    }
    if (!fresh && !lv_obj_has_flag(preview, LV_OBJ_FLAG_HIDDEN))
        lv_obj_add_flag(preview, LV_OBJ_FLAG_HIDDEN);

    static bool inTools;
    const bool openedTools = !inTools && current_mode == MODE_DEVICE_TOOLS;
    inTools = current_mode == MODE_DEVICE_TOOLS;
    notice.update(now, blank, openedTools);
    timelineNotice.update(now, blank, openedTools);
    recordingNotice.update(now, blank || video.stoppingError != RecordState::Idle, openedTools);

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
    const bool sampleForDisplay = (live || (!covered && device::metricsVisible())) && fresh && !gap;
    uiTemperature = cameraWorker.update(video.session, sampleForDisplay, globalSettings, events, logRecording);
    if (logRecording)
        videoPlayer.setTemperature(events.recordingSample);
    if (gap || !fresh || (uiTemperature.state != TemperatureState::Idle &&
                          uiTemperature.receivedMs < video.continuousSinceMs))
        uiTemperature = {};
    if (uiTemperature.state == TemperatureState::Valid &&
        (previousTemperature.state != TemperatureState::Valid || previousTemperature.session != video.session))
    {
        startupMark(StartupStage::Temperature, monotonicMs());
        traceEvent("Temperature valid");
    }
    monitor.update(uiTemperature, video.session, monotonicMs(), globalSettings);
    updateIndicators(events, live, now);
    updateUsbIndicator(live);
    updateDiagnostics(previous, events, now, !covered, fresh);
    if (video.timelineError)
    {
        logRecording = false;
        timelineNotice.show("TEMP LOG ERROR", true);
    }
    if (events.photoSaved)
    {
        flash();
        switch (events.detail)
        {
        case PhotoDetail::Enhanced: camera_notice("SR + RAW SAVED"); break;
        case PhotoDetail::LowDetail: camera_notice("ORIGINAL - FLAT"); break;
        case PhotoDetail::Motion: camera_notice("ORIGINAL - MOTION"); break;
        case PhotoDetail::NoShift: camera_notice("ORIGINAL - NO SHIFT"); break;
        case PhotoDetail::Invalid: camera_notice("ORIGINAL - NO SR"); break;
        case PhotoDetail::Unavailable: camera_notice("ORIGINAL SAVED"); break;
        case PhotoDetail::WriteFailed: camera_save_error("SR SAVE ERROR"); break;
        default: break;
        }
    }
    if (events.photoFailed && events.settingsFailed)
        camera_save_error("SAVE ERROR");
    else if (events.photoFailed)
        camera_save_error(events.photoOutOfMemory ? "PHOTO - LOW MEMORY" : photoError(events.photoError));
    else if (events.settingsFailed)
        camera_save_error("SETTINGS ERROR");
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
            status = booting ? "" : "VIDEO OFFLINE";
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
    return usbSwitching() || cameraWorker.capturePending() || video.recording == RecordState::Starting ||
           video.recording == RecordState::Recording || video.recording == RecordState::Stopping;
}

bool camera_usb_busy()
{
    // A confirmed gallery deletion can outlive the gallery itself.
    return exporting || camera_media_busy() || galleryIndexBusy();
}

static bool canCapture()
{
    if (usbSwitching() || !video.fresh(monotonicMs()))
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
            camera_save_error("SNAPSHOT ERROR");
            return;
        }
    }
    const auto base = allocateCaptureTarget();
    const bool enhanced = globalSettings.photoSR && !globalSettings.preserveUI;
    if (!base || !cameraWorker.capture(base, std::move(pixels), enhanced))
    {
        if (galleryIndexBusy())
            camera_notice("GALLERY SCANNING");
        else
            camera_save_error("PHOTO ERROR");
    }
    else if (enhanced)
        camera_notice("SR CAPTURE...");
}
catch (const std::bad_alloc &)
{
    camera_save_error("PHOTO - LOW MEMORY");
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
            recordingNotice.show("REC ERROR", true);
    }
}
catch (const std::bad_alloc &)
{
    recordingNotice.show("REC - LOW MEMORY", true);
}
