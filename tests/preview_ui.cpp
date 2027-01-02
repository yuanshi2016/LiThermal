// Live local MJPEG with real FFmpeg, LVGL and workers. The board-facing
// services are replaced, and all outputs go into an isolated temp directory.
#include "my_main.h"
#include "utils/tiny_jpeg.h"
#include "deviceTools.h"
#include "diagnosticLog.h"
#include "lv_drivers/display/sunxifb.h"
#include <cassert>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <dirent.h>
#include <cstring>
#include <fstream>
#include <iterator>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>

settingsStorage_t globalSettings{};
current_mode_t current_mode = MODE_MAINPAGE;
CameraUtils cameraUtils;
bool CameraUtils::checkCameraConnection() { return true; }
bool CameraUtils::setCameraIP() { return true; }
void CameraUtils::initHTTPClient() {}
bool CameraUtils::readPlane(std::string &, const std::atomic<bool> &) { return false; }
bool CameraUtils::setCenterMeasure(bool) { return true; }
bool CameraUtils::set4117Cursor(bool, bool) { return true; }
bool CameraUtils::setColorPalette(int value) { return value != 5; }
bool CameraUtils::setDigitalNoiceReduce(int, int, int) { return true; }
bool CameraUtils::setDigitalDetailEnhancement(bool, int) { return true; }
bool CameraUtils::calibrateManually() { return true; }
bool CameraUtils::readJpegWithExtra(const CaptureTarget &, StorageError *, PhotoBurst *) { return false; }
bool settings_write(const settingsStorage_t &) { return true; }
TemperatureSample CameraUtils::getTemperature()
{
    TemperatureSample sample;
    sample.state = TemperatureState::Valid;
    sample.receivedMs = monotonicMs();
    sample.value.maxTemperature = 28.5f;
    sample.value.minTemperature = -1.2f;
    sample.value.MaxTemperaturePoint = {.05f, .15f};
    return sample;
}

static bool booting;
static VideoLink lastLink;
bool waitboot_update(VideoLink link, bool frameReady)
{
    lastLink = link;
    if (frameReady)
        booting = false;
    return booting;
}
static bool indexing;
bool galleryIndexBusy() { return indexing; }
static int filenames;
static bool covered, blanked, batteryWarning, failTarget;
bool HAL::screenBlank() { return blanked; }
bool HAL::lowBattery() { return batteryWarning; }
sunxifb_stats_t sunxifb_get_stats() { return {}; }
bool galleryCoversPreview() { return covered; }
static bool stress;
static std::string clipName(int n) { return "clip" + std::to_string(n); }
CaptureTarget allocateCaptureTarget()
{
    if (failTarget)
        return {};
    if (stress)
        return clipName(++filenames);
    return ++filenames == 1 ? "video" : "photo";
}
extern lv_obj_t *crosshairs_max_obj, *crosshairs_label_max;

template<class F>
static void until(F condition)
{
    const auto start = monotonicMs();
    for (;;)
    {
        camera_ui_update();
        lv_timer_handler();
        if (condition())
            return;
        assert(monotonicMs() - start < 15000);
        usleep(10000);
    }
}

static bool hidden(lv_obj_t *obj) { return lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN); }

static bool shows(lv_obj_t *obj, const char *text)
{
    return obj && lv_obj_check_type(obj, &lv_label_class) && !hidden(obj) &&
           !strcmp(lv_label_get_text(obj), text);
}

static void checkSeparate(lv_obj_t *indicator, lv_obj_t *other)
{
    lv_obj_update_layout(indicator);
    lv_obj_update_layout(other);
    lv_area_t a{}, b{};
    lv_obj_get_coords(indicator, &a);
    lv_obj_get_coords(other, &b);
    assert(!hidden(indicator) && !hidden(other));
    assert(a.x1 >= 0 && a.x2 < PreviewWidth && a.y1 >= 0 && a.y2 < PreviewHeight);
    assert(a.x2 < b.x1 || b.x2 < a.x1 || a.y2 < b.y1 || b.y2 < a.y1);
}

static void checkSleepingFailure()
{
    blanked = true;
    camera_ui_update();
    camera_save_error("PHOTO ERROR");
    auto *message = lv_obj_get_child(lv_layer_sys(), -1);
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));
    assert(camera_recent_save_error());
    blanked = false;
    camera_ui_update();
    camera_notice("PROFILE SAVED");
    assert(camera_recent_save_error() && shows(message, "PHOTO ERROR"));
    puts("PASS failure survives sleep and takes precedence over ordinary notices after wake");
}

static void checkMenuGraph(lv_timer_t *timer)
{
    auto *card = lv_obj_get_child(lv_scr_act(), 1);
    auto *chart = lv_obj_get_child(card, 0);
    assert(lv_obj_check_type(chart, &lv_chart_class));
    auto *series = lv_chart_get_series_next(chart, nullptr);
    const auto *values = lv_chart_get_y_array(chart, series);
    const int count = lv_chart_get_point_count(chart);
    const auto start = [&] { return lv_chart_get_x_start_point(chart, series); };
    until([&] { return values[(start() + count - 1) % count] != LV_CHART_POINT_NONE; });
    const int gap = start();
    const int last = (gap + count - 1) % count;
    const auto saved = values[last];
    for (auto mode : {MODE_MAINMENU, MODE_SYSTEM_SETTINGS})
    {
        current_mode = mode;
        camera_ui_update();
        widget_graph_updateSettings();
        assert(timer->paused);
        lv_timer_ready(timer);
        lv_timer_handler();
        camera_ui_update();
        assert(start() == (gap + 1) % count && values[gap] == LV_CHART_POINT_NONE);
        assert(values[last] == saved);
    }
    current_mode = MODE_CAMERA_SETTINGS;
    camera_ui_update();
    assert(!timer->paused);
    current_mode = MODE_MAINPAGE;
    until([] { return uiTemperature.state == TemperatureState::Valid; });
    puts("PASS main and system menus keep chart history with one break, live settings resume it");
}

static void checkErrorLayer()
{
    failTarget = true;
    camera_record_toggle_dump_stream();
    failTarget = false;
    auto *system = lv_layer_sys();
    auto *recording = lv_obj_get_child(system, -1);
    assert(shows(recording, "REC ERROR") && !camera_media_busy() && !filenames);
    camera_save_error("SETTINGS ERROR");
    auto *message = lv_obj_get_child(system, -1);
    camera_notice("SAVING DIAGNOSTICS");
    assert(shows(message, "SETTINGS ERROR"));
    // Simulate F3 opening the opaque tools panel after the camera's UI tick,
    // followed by the battery poll placing its cancellation prompt on top.
    current_mode = MODE_DEVICE_TOOLS;
    device::open();
    auto *tools = lv_obj_get_child(system, -1);
    auto *battery = lv_label_create(system);
    lv_label_set_text(battery, "LOW BATTERY   OFF IN 15 s\nPress any key to cancel");
    lv_obj_set_style_pad_all(battery, 4, 0);
    lv_obj_align(battery, LV_ALIGN_TOP_MID, 0, 28);
    batteryWarning = true;
    for (int i = 0; i < 5; ++i)
    {
        camera_ui_update();
        assert(lv_obj_get_child(system, -1) == battery);
        assert(lv_obj_get_index(recording) > lv_obj_get_index(tools));
        assert(lv_obj_get_index(message) > lv_obj_get_index(tools));
        assert(shows(recording, "REC ERROR") && shows(message, "SETTINGS ERROR"));
    }
    camera_save_error("PHOTO ERROR\nREAD ONLY");
    assert(lv_obj_get_child(system, -1) == battery && shows(message, "PHOTO ERROR\nREAD ONLY"));
    lv_obj_update_layout(system);
    lv_area_t prompt{}, rec{}, center{};
    lv_obj_get_coords(battery, &prompt);
    lv_obj_get_coords(recording, &rec);
    lv_obj_get_coords(message, &center);
    assert(prompt.y2 < rec.y1 && rec.y2 < center.y1);
    batteryWarning = false;
    lv_obj_del(battery);
    device::input(0, false, false, true);
    current_mode = MODE_MAINPAGE;
    until([] { return uiTemperature.state == TemperatureState::Valid; });
    puts("PASS tool entry preserves simultaneous recording and save errors below the battery prompt");
}

static int openPeer()
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(address);
    assert(bind(listener, reinterpret_cast<sockaddr *>(&address), size) == 0);
    assert(listen(listener, 1) == 0);
    assert(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &size) == 0);
    const auto url = "tcp://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
    videoPlayer.start(url);
    pollfd waiting{listener, POLLIN, 0};
    assert(poll(&waiting, 1, 2000) == 1);
    int peer = accept(listener, nullptr, nullptr);
    assert(peer >= 0);
    close(listener);
    return peer;
}

static void initDisplay()
{
    lv_init();
    static lv_color_t pixels[PreviewWidth * PreviewHeight];
    static lv_disp_draw_buf_t draw;
    static lv_disp_drv_t driver;
    lv_disp_draw_buf_init(&draw, pixels, nullptr, PreviewWidth * PreviewHeight);
    lv_disp_drv_init(&driver);
    driver.hor_res = PreviewWidth;
    driver.ver_res = PreviewHeight;
    driver.draw_buf = &draw;
    driver.flush_cb = [](lv_disp_drv_t *d, const lv_area_t *, lv_color_t *) { lv_disp_flush_ready(d); };
    assert(lv_disp_drv_register(&driver));
    lv_group_set_default(lv_group_create());
}


static std::string jpeg(uint8_t gray, int width = PreviewWidth, int height = PreviewHeight)
{
    std::string result;
    std::vector<uint8_t> pixels(width * height * 3, gray);
    const auto append = [](void *out, void *data, int size) {
        static_cast<std::string *>(out)->append(static_cast<char *>(data), size);
    };
    assert(tje_encode_with_func(append, &result, 3, width, height, 3, pixels.data()));
    return result;
}
static void sendFrames(int peer, size_t bytes)
{
    const auto seed = jpeg(72);
    std::string stream;
    while (stream.size() < bytes)
        stream += seed;
    size_t offset = 0;
    while (offset < stream.size())
    {
        ssize_t n = send(peer, stream.data() + offset, stream.size() - offset, MSG_NOSIGNAL);
        assert(n > 0);
        offset += n;
    }
}

// Optional real-time stress run using the same loopback preview fixture.
static int openFiles()
{
    DIR *dir = opendir("/proc/self/fd");
    assert(dir);
    int count = 0;
    while (const auto *entry = readdir(dir))
        count += entry->d_name[0] != '.';
    assert(!closedir(dir));
    return count - 1; // Exclude the inventory descriptor itself.
}

static unsigned long residentKiB()
{
    unsigned long pages, resident;
    std::ifstream stat("/proc/self/statm");
    assert(stat >> pages >> resident);
    return resident * (sysconf(_SC_PAGESIZE) / 1024);
}

static void verifyClip(int n)
{
    const auto base = clipName(n);
    std::atomic<bool> end{false};
    VideoCodec codec(end);
    const auto video = base + ".mjpeg";
    struct stat info;
    assert(!stat(video.c_str(), &info) && codec.open(video.c_str()));
    timeline::Reader log;
    assert(log.open(open((base + ".t.csv").c_str(), O_RDONLY), info.st_size));
    unsigned frames = 0, valid = 0;
    while (codec.readFrame())
    {
        timeline::Playback frame;
        auto packet = codec.referenceFrame(false);
        assert(packet.packet && log.next(packet.packet->data, packet.packet->size, frame));
        ++frames;
        valid += frame.valid;
    }
    assert(frames && valid && !log.active());
    printf("clip=%d decoded=%u valid=%u\n", n, frames, valid);
    codec.closeInput();
    log.close();
    assert(!unlink((base + ".jpeg").c_str()) && !unlink(video.c_str()) &&
           !unlink((base + ".t.csv").c_str()));
}

static void soak(int peer, int minutes)
{
    using namespace std::chrono;
    globalSettings.recordTemperature = 1;
    videoPlayer.watchStorage(".");
    // Raw TCP lacks RTSP's stream description. Seed the format probe before
    // starting the rate-limited source, then drain the backlog before timing.
    sendFrames(peer, 1100 * 1024);
    const auto a = jpeg(72), b = jpeg(164);
    std::atomic<bool> done{false};
    std::thread sendStream([&] {
        auto next = steady_clock::now();
        for (uint32_t i = 0; !done; ++i)
        {
            const auto &frame = (i & 1u) ? a : b;
            size_t offset = 0;
            while (offset < frame.size())
            {
                const auto bytes = send(peer, frame.data() + offset, frame.size() - offset, MSG_NOSIGNAL);
                assert(bytes > 0);
                offset += bytes;
            }
            next += milliseconds(40);
            std::this_thread::sleep_until(next);
        }
    });
    until([] { return uiTemperature.state == TemperatureState::Valid; });
    const auto warm = steady_clock::now() + seconds(9);
    while (steady_clock::now() < warm)
    {
        camera_ui_update();
        lv_timer_handler();
        usleep(25000);
    }
    puts("minute,decoded,converted,hidden,delivered,replaced,reconnects,delivery_p95_us,rss_kib,fds");
    fflush(stdout);
    std::vector<uint64_t> delays;
    delays.reserve(1600);
    auto next = steady_clock::now();
    auto initial = videoPlayer.stats();
    auto old = initial;
    for (int minute = 0; minute < minutes; ++minute)
    {
        delays.clear();
        const auto before = old;
        for (int tick = 0; tick < 2400; ++tick)
        {
            if (tick == 400 || tick == 800)
                camera_record_toggle_dump_stream();
            blanked = tick >= 520 && tick < 640;
            if (tick == 1600)
            {
                current_mode = MODE_DEVICE_TOOLS;
                device::open();
            }
            if (tick == 1720)
            {
                device::input(0, false, false, true);
                current_mode = MODE_MAINPAGE;
            }
            globalSettings.imageContrast = tick >= 1000 && tick < 1400 ? 65 : 50;
            globalSettings.previewSR = tick >= 1200 && tick < 2200;
            globalSettings.previewTemporal = globalSettings.previewSR ? 2 : 0;
            globalSettings.previewSpatial = globalSettings.previewSharpness =
                globalSettings.previewLocalContrast = globalSettings.previewSR;
            camera_ui_update();
            lv_timer_handler();
            const auto stats = videoPlayer.stats();
            if (stats.delivered > old.delivered)
                delays.push_back(stats.deliveryUs - old.deliveryUs);
            old = stats;
            next += milliseconds(25);
            std::this_thread::sleep_until(next);
        }
        assert(!delays.empty() && !camera_media_busy() && !camera_recent_save_error());
        assert(old.srSkipped > before.srSkipped && old.srMerged == before.srMerged);
        std::sort(delays.begin(), delays.end());
        printf("%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%lu,%d\n", minute + 1,
               (unsigned long long)(old.decoded - before.decoded),
               (unsigned long long)(old.converted - before.converted),
               (unsigned long long)(old.skipped - before.skipped),
               (unsigned long long)(old.delivered - before.delivered),
               (unsigned long long)(old.replaced - before.replaced),
               (unsigned long long)(old.reconnects - before.reconnects),
               (unsigned long long)delays[(delays.size() * 95 - 1) / 100], residentKiB(), openFiles());
        fflush(stdout);
    }
    done = true;
    sendStream.join();
    assert(videoPlayer.stop() && cameraWorker.stop() && diagnosticLog.stop());
    close(peer);
    assert(old.decoded > initial.decoded && old.skipped > initial.skipped && filenames == minutes);
    for (int n = 1; n <= minutes; ++n)
        verifyClip(n);
    puts("PASS loopback 25 Hz preview, recording, blank, menu, tone and temperature playback");
}

int main(int argc, char **argv)
{
    av_log_set_level(AV_LOG_ERROR);
    char path[] = "/tmp/lithermal-live-ui-XXXXXX";
    assert(mkdtemp(path) && chdir(path) == 0);
    initDisplay();
    globalSettings.enableMaxValueDisplay = globalSettings.enableGraph = 1;
    globalSettings.preserveUI = 1;
    globalSettings.imageBrightness = globalSettings.imageContrast = 50;
    globalSettings.highLimitC = 28;
    globalSettings.lowLimitC = 0;
    globalSettings.enableHighAlarm = globalSettings.enableLowAlarm = globalSettings.showPeak = 1;
    camera_ui_init();
    auto *preview = lv_obj_get_child(lv_scr_act(), 0);
    auto *status = lv_obj_get_child(lv_layer_top(), 0);
    auto *dot = lv_obj_get_child(lv_layer_top(), 1);
    auto *sharing = lv_obj_get_child(lv_layer_top(), 6);
    auto labelIs = [&](const char *text) {
        return !hidden(status) && !strcmp(lv_label_get_text(status), text);
    };
    widget_graph_create();
    auto *graphTimer = lv_timer_get_next(nullptr);
    assert(graphTimer && graphTimer->period == 40);
    widget_graph_updateSettings();
    ui_crosshairs_create();
    cameraWorker.start();
    booting = true;
    camera_ui_update();
    assert(hidden(status) && lastLink == VideoLink::WaitingForUsb);
    booting = false;
    camera_ui_update();
    assert(labelIs("VIDEO OFFLINE") && hidden(preview) && hidden(sharing));
    assert(lv_obj_get_style_text_color(status, LV_PART_MAIN).full == lv_color_white().full);
    if (argc == 1)
        checkSleepingFailure();

    videoPlayer.setStatsEnabled(true);
    const int peer = openPeer();
    if (argc == 3 && !strcmp(argv[1], "--soak"))
    {
        char *tail = nullptr;
        const auto minutes = strtol(argv[2], &tail, 10);
        assert(tail && !*tail && minutes >= 1 && minutes <= 120);
        stress = true;
        soak(peer, int(minutes));
        assert(chdir("/") == 0 && rmdir(path) == 0);
        return 0;
    }
    assert(argc == 1);
    sendFrames(peer, 1100 * 1024);
    until([] { return uiTemperature.state == TemperatureState::Valid; });
    assert(lastLink == VideoLink::StreamOpen);
    assert(!hidden(preview) && hidden(status) && !hidden(crosshairs_max_obj));
    const auto session = uiTemperature.session;
    auto *control = lv_obj_get_child(lv_layer_top(), 2);
    auto *alarm = lv_obj_get_child(lv_layer_top(), 4);
    auto *peak = lv_obj_get_child(lv_layer_top(), 5);
    until([&] { return !hidden(alarm) && !hidden(peak); });
    assert(!strcmp(lv_label_get_text(alarm), "HIGH + LOW"));
    assert(!strcmp(lv_label_get_text(peak), "PEAK 28.5 °C"));
    using device::UsbMode;
    using device::UsbState;
    indexing = true;
    assert(camera_usb_busy());
    indexing = false;
    assert(!camera_usb_busy());
    camera_usb_status({UsbMode::Mtp, UsbState::Switching});
    camera_take_photo_from_stream();
    camera_record_toggle_dump_stream();
    camera_export_diagnostics();
    assert(!filenames && camera_media_busy());
    camera_usb_status({UsbMode::Mtp, UsbState::RestoreFailed});
    camera_ui_update();
    assert(shows(sharing, "MTP ERROR") && !camera_usb_busy());
    camera_usb_status({UsbMode::Module, UsbState::Waiting});
    camera_ui_update();
    assert(shows(sharing, "USB"));
    camera_usb_status({UsbMode::Enhanced, UsbState::Streaming, true});
    camera_ui_update();
    assert(shows(sharing, "USB+TEMP"));
    camera_usb_status({UsbMode::Screen, UsbState::Connected});
    camera_ui_update();
    assert(shows(sharing, "USB SCREEN"));
    camera_usb_status({UsbMode::Screen, UsbState::Streaming, true, 125});
    globalSettings.colorPalette = 5;
    until([&] { return !hidden(control) && !strcmp(lv_label_get_text(control), "CFG FAILED"); });
    assert(uiTemperature.state == TemperatureState::Valid);
    assert(shows(sharing, "SCREEN+TEMP"));
    for (auto *other : {control, alarm, peak, crosshairs_label_max})
        checkSeparate(sharing, other);
    globalSettings.colorPalette = 3;
    until([&] { return hidden(control); });
    checkMenuGraph(graphTimer);
    checkErrorLayer();
    // Keep receiving MJPEG but stop converting frames behind a full photo.
    current_mode = MODE_GALLERY;
    covered = true;
    const auto galleryBefore = videoPlayer.stats().skipped;
    until([&] { return videoPlayer.stats().skipped >= galleryBefore + 3; });
    assert(hidden(preview) && hidden(status) && !camera_media_busy());
    assert(hidden(alarm) && hidden(peak) && hidden(sharing) && graphTimer->paused);
    const auto before = videoPlayer.stats();
    for (int i = 0; i < 4; ++i)
    {
        camera_ui_update();
        usleep(10000);
    }
    assert(videoPlayer.stats().converted == before.converted);
    current_mode = MODE_MAINPAGE;
    covered = false;
    camera_ui_update();
    assert(!labelIs("VIDEO HOLD"));
    until([] { return uiTemperature.state == TemperatureState::Valid; });
    assert(uiTemperature.session == session && !hidden(preview));
    puts("PASS configuration failure feedback and invisible preview suppression");
    globalSettings.recordTemperature = 1;
    camera_record_toggle_dump_stream();
    until([&] { return !hidden(dot); });
    assert(shows(sharing, "SCREEN+TEMP"));
    checkSeparate(sharing, dot);
    globalSettings.recordTemperature = 0; // Applies only to the next recording.
    current_mode = MODE_DEVICE_TOOLS;
    device::open();
    const auto hiddenFrames = videoPlayer.stats().skipped;
    until([&] { return videoPlayer.stats().skipped >= hiddenFrames + 15; });
    assert(uiTemperature.state != TemperatureState::Valid && !hidden(dot) && hidden(sharing) && graphTimer->paused);
    widget_graph_updateSettings(); // A profile restore cannot restart a covered chart.
    assert(graphTimer->paused);
    device::input(0, false, false, true);
    current_mode = MODE_MAINPAGE;
    blanked = true;
    const auto beforeSleep = videoPlayer.stats();
    until([&] { return videoPlayer.stats().skipped >= beforeSleep.skipped + 12; });
    assert(hidden(preview) && !hidden(dot) && videoPlayer.stats().converted == beforeSleep.converted);
    assert(hidden(sharing));
    assert(graphTimer->paused);
    blanked = false;
    until([&] { return !hidden(preview); });
    assert(!graphTimer->paused);
    camera_export_diagnostics();

    // Hold the socket open. The measurement endpoint still replies immediately.
    until([&] { return labelIs("VIDEO HOLD"); });
    checkSeparate(sharing, status);
    assert(hidden(preview) && hidden(crosshairs_max_obj) && hidden(alarm) && hidden(peak));
    assert(uiTemperature.state != TemperatureState::Valid);
    camera_record_toggle_dump_stream();
    until([] { return !camera_media_busy(); });
    assert(hidden(dot) && labelIs("VIDEO HOLD"));
    camera_take_photo_from_stream();
    camera_record_toggle_dump_stream();
    assert(filenames == 1 && !camera_media_busy());

    const auto resume = monotonicMs();
    sendFrames(peer, 128 * 1024);
    until([] { return uiTemperature.state == TemperatureState::Valid; });
    assert(session == uiTemperature.session && uiTemperature.receivedMs >= resume);
    assert(!hidden(preview) && !hidden(crosshairs_max_obj) && hidden(status));
    camera_take_photo_from_stream();
    until([] { return !camera_media_busy(); });
    assert(filenames == 2);
    camera_usb_status({});
    camera_ui_update();
    assert(hidden(sharing));
    puts("PASS USB switch blocks media, active sharing keeps photo/recording and privacy status");

    // Simulate a blocked UI that misses the entire gap. The HTTP client
    // keeps sampling in the meantime. Its results need a new epoch.
    // Drain the buffered frames without running LVGL. On slower CPUs the
    // backlog alone may take longer than the preview timeout to decode.
    const auto deadline = monotonicMs() + 12000;
    auto stalled = videoPlayer.poll();
    while (stalled.fresh(monotonicMs()))
    {
        assert(monotonicMs() < deadline);
        usleep(10000);
        stalled = videoPlayer.poll();
    }
    assert(stalled.session == session);
    sendFrames(peer, 128 * 1024);
    auto resumed = videoPlayer.poll();
    while (!resumed.newFrame)
    {
        assert(monotonicMs() < deadline && resumed.session == session);
        usleep(5000);
        resumed = videoPlayer.poll();
    }
    assert(resumed.session == session && resumed.continuousSinceMs != stalled.continuousSinceMs);
    // Our direct poll consumed the new front buffer. Point LVGL at it before
    // resuming rendering, just as the UI would after its own poll.
    lv_img_dsc_t front{};
    front.header.w = PreviewWidth;
    front.header.h = PreviewHeight;
    front.header.cf = LV_IMG_CF_TRUE_COLOR;
    front.data_size = PreviewBytes;
    front.data = resumed.newFrame;
    lv_img_set_src(preview, &front);
    camera_ui_update();
    assert(!hidden(preview) && uiTemperature.state != TemperatureState::Valid);
    const auto afterGap = monotonicMs();
    until([] { return uiTemperature.state == TemperatureState::Valid; });
    assert(uiTemperature.session == session && uiTemperature.receivedMs >= afterGap);
    close(peer);
    until([&] { return labelIs("VIDEO OFFLINE"); });
    assert(hidden(preview) && hidden(crosshairs_max_obj) && hidden(alarm) && hidden(peak));
    assert(videoPlayer.stop() && cameraWorker.stop());
    assert(!camera_recent_save_error());
    camera_notice("PROFILE SAVED");
    assert(shows(lv_obj_get_child(lv_layer_sys(), -1), "PROFILE SAVED"));
    camera_save_error("SYNTHETIC SAVE ERROR");
    auto *error = lv_obj_get_child(lv_layer_sys(), -1);
    camera_notice("Power off");
    assert(camera_recent_save_error() && shows(error, "SYNTHETIC SAVE ERROR"));
    camera_save_error("SAVE ERROR");
    assert(shows(error, "SAVE ERROR"));
    assert(diagnosticLog.stop());
    std::ifstream report("DIAG0001.TXT");
    assert(report);
    std::string summary{std::istreambuf_iterator<char>(report), {}};
    assert(summary.find("video_session=") != std::string::npos &&
           summary.find("tcp://") == std::string::npos && summary.find("28.500000") == std::string::npos);
    report.close();
    assert(unlink("DIAG0001.TXT") == 0);
    std::ifstream timeline("video.t.csv");
    assert(timeline);
    std::string log{std::istreambuf_iterator<char>(timeline), {}};
    assert(log.find("frame,elapsed_ms,") == 0 && log.find(",valid,28.500000,-1.200000,") != std::string::npos);
    timeline.close();
    puts("PASS temperature timeline stays enabled through hidden menus and next-clip setting changes");
    for (const char *file : {"photo.jpeg", "video.jpeg", "video.mjpeg", "video.t.csv"})
    {
        struct stat info{};
        assert(stat(file, &info) == 0 && info.st_size > 0 && unlink(file) == 0);
    }
    assert(chdir("/") == 0 && rmdir(path) == 0);
    puts("PASS video hold, hidden readings, stop during stall, same-session resume and photo");
    return 0;
}
