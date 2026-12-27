// Live local MJPEG with real FFmpeg, LVGL and workers. The board-facing
// services are replaced, and all outputs go into an isolated temp directory.
#include "my_main.h"
#include "utils/tiny_jpeg.h"
#include "deviceTools.h"
#include <cassert>
#include <cstring>
#include <fstream>
#include <iterator>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>

settingsStorage_t globalSettings{};
current_mode_t current_mode = MODE_MAINPAGE;
CameraUtils cameraUtils;
bool CameraUtils::checkCameraConnection() { return true; }
bool CameraUtils::setCameraIP() { return true; }
void CameraUtils::initHTTPClient() {}
bool CameraUtils::setCenterMeasure(bool) { return true; }
bool CameraUtils::set4117Cursor(bool, bool) { return true; }
bool CameraUtils::setColorPalette(int value) { return value != 5; }
bool CameraUtils::setDigitalNoiceReduce(int, int, int) { return true; }
bool CameraUtils::setDigitalDetailEnhancement(bool, int) { return true; }
bool CameraUtils::calibrateManually() { return true; }
bool CameraUtils::readJpegWithExtra(const CaptureTarget &, StorageError *) { return false; }
bool settings_write(const settingsStorage_t &) { return true; }
TemperatureSample CameraUtils::getTemperature()
{
    TemperatureSample sample;
    sample.state = TemperatureState::Valid;
    sample.receivedMs = monotonicMs();
    sample.value.maxTemperature = 28.5f;
    sample.value.minTemperature = -1.2f;
    return sample;
}

void waitboot_on_frame() {}
bool galleryIndexBusy() { return false; }
static int filenames;
static bool covered;
bool galleryCoversPreview() { return covered; }
CaptureTarget allocateCaptureTarget() { return ++filenames == 1 ? "video" : "photo"; }
extern lv_obj_t *crosshairs_max_obj;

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

int main()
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
    auto labelIs = [&](const char *text) {
        return !hidden(status) && !strcmp(lv_label_get_text(status), text);
    };
    widget_graph_create();
    widget_graph_updateSettings();
    ui_crosshairs_create();
    cameraWorker.start();
    camera_ui_update();
    assert(labelIs("VIDEO OFFLINE") && hidden(preview));

    videoPlayer.setStatsEnabled(true);
    const int peer = openPeer();
    sendFrames(peer, 1100 * 1024);
    until([] { return uiTemperature.state == TemperatureState::Valid; });
    assert(!hidden(preview) && hidden(status) && !hidden(crosshairs_max_obj));
    const auto session = uiTemperature.session;
    auto *control = lv_obj_get_child(lv_layer_top(), 2);
    auto *alarm = lv_obj_get_child(lv_layer_top(), 4);
    auto *peak = lv_obj_get_child(lv_layer_top(), 5);
    until([&] { return !hidden(alarm) && !hidden(peak); });
    assert(!strcmp(lv_label_get_text(alarm), "HIGH + LOW"));
    assert(!strcmp(lv_label_get_text(peak), "PEAK 28.5 °C"));
    globalSettings.colorPalette = 5;
    until([&] { return !hidden(control) && !strcmp(lv_label_get_text(control), "CFG FAILED"); });
    assert(uiTemperature.state == TemperatureState::Valid);
    globalSettings.colorPalette = 3;
    until([&] { return hidden(control); });
    // Keep receiving MJPEG but stop converting frames behind a full photo.
    current_mode = MODE_GALLERY;
    covered = true;
    until([&] { return videoPlayer.stats().skipped >= 3; });
    assert(hidden(preview) && hidden(status) && !camera_media_busy());
    assert(hidden(alarm) && hidden(peak));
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
    globalSettings.recordTemperature = 0; // Applies only to the next recording.
    current_mode = MODE_DEVICE_TOOLS;
    device::open();
    const auto hiddenFrames = videoPlayer.stats().skipped;
    until([&] { return videoPlayer.stats().skipped >= hiddenFrames + 15; });
    assert(uiTemperature.state != TemperatureState::Valid && !hidden(dot));
    device::input(0, false, false, true);
    current_mode = MODE_MAINPAGE;

    // Hold the socket open. The measurement endpoint still replies immediately.
    until([&] { return labelIs("VIDEO HOLD"); });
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
