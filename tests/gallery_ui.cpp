// Use the real gallery with an in-memory display and a private working directory.
// The translation unit includes the UI so it can drive events without a physical encoder.
#include "my_main.h"
#include "thermalPanel.h"
#include <algorithm>
#include <cstring>
#undef GALLERY_PATH
#define GALLERY_PATH "."
#include "../src/ui/menu/gallery.cpp"
#define TJE_IMPLEMENTATION
#include "utils/tiny_jpeg.h"
#include <cassert>
#include <dirent.h>
#include <fstream>
#include <vector>
#include <atomic>
#include <cstdarg>
#include <fcntl.h>
#include <sys/syscall.h>

// Arm a single storage operation from the UI thread. Keep the worker inside the
// call while real LVGL timers, rotations, Back and another album visit run.
static std::atomic<bool> pauseOpen{false}, pauseDelete{false}, blocked{false}, failDelete{false};
static std::atomic<bool> pauseCoverMove{false};
static const auto uiThread = std::this_thread::get_id();

static void blockWorker()
{
    assert(std::this_thread::get_id() != uiThread);
    blocked = true;
    while (blocked)
        usleep(500);
}

extern "C" int openat(int dir, const char *path, int flags, ...)
{
    mode_t mode = 0;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE)
    {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    if ((flags & O_DIRECTORY) && !strcmp(path, ".") && pauseOpen.exchange(false))
        blockWorker();
    return static_cast<int>(syscall(SYS_openat, dir, path, flags, mode));
}

extern "C" int unlinkat(int dir, const char *name, int flags) noexcept(noexcept(::unlinkat(dir, name, flags)))
{
    if (pauseDelete.exchange(false))
    {
        assert(!flags);
        blockWorker();
    }
    if (failDelete.exchange(false))
    {
        errno = EROFS;
        return -1;
    }
    return static_cast<int>(syscall(SYS_unlinkat, dir, name, flags));
}

extern "C" int renameat2(int from, const char *name, int to, const char *dest, unsigned flags) noexcept
{
    if (!strcmp(name, "CAP00057.jpeg") && pauseCoverMove.exchange(false))
        blockWorker();
    return static_cast<int>(syscall(SYS_renameat2, from, name, to, dest, flags));
}

bool global_poweroff_request = false;
bool HAL::key_press_event[4]{};
void HAL::releaseMenuFocus() { lv_group_remove_all_objs(lv_group_get_default()); }
int last_encoder_direction;
current_mode_t current_mode = MODE_MAINPAGE;
static std::string notice;
void camera_notice(const char *text) { notice = text; }
void camera_save_error(const char *text) { notice = text; }
static bool writerBusy;
bool camera_media_busy() { return writerBusy; }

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

static void tick()
{
    lv_timer_handler();
    usleep(2000);
}

template<class Condition>
static void waitFor(Condition done)
{
    const uint32_t start = lv_tick_get();
    while (!done())
    {
        assert(lv_tick_elaps(start) < 10000);
        tick();
    }
}

static int descriptorCount()
{
    DIR *dir = opendir("/proc/self/fd");
    assert(dir);
    int count = 0;
    while (readdir(dir))
        ++count;
    closedir(dir);
    return count;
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

static void save(const char *path, const std::string &bytes)
{
    std::ofstream out(path, std::ios::binary);
    out << bytes;
    assert(out.good());
}

static void show()
{
    current_mode = MODE_GALLERY;
    menu_gallery_show();
    assert(current_state == GALLERY_STATE_SCANNING || current_state == GALLERY_STATE_LIST);
}

static void openGallery()
{
    show();
    waitFor([] { return current_state == GALLERY_STATE_LIST && !galleryIndexBusy(); });
}

static void back() { menu_gallery_loop(true); }
static int selected() { return image_src_id[centerObject()]; }
static void ready() { waitFor([] { return !dirty[centerObject()]; }); }
static int thumbColor() { return canvas_buffer[centerObject()][120 + 90 * 240].ch.red; }
static int fullColor() { return canvas_fullscreen_buffer[160 + 120 * PreviewWidth].ch.red; }

static void rotate(int direction)
{
    last_encoder_direction = direction;
    menu_gallery_loop(false);
}

static void press(int key)
{
    HAL::key_press_event[key] = true;
    menu_gallery_loop(false);
}

static void startDelete()
{
    ready();
    press(2);
    assert(current_state == GALLERY_STATE_MENU && deleteButton);
    lv_event_send(deleteButton, LV_EVENT_CLICKED, nullptr);
    assert(deleteButton);
}

static void finishDelete()
{
    lv_event_send(deleteButton, LV_EVENT_CLICKED, nullptr);
    assert(!deleteButton);
    waitFor([] { return current_state != GALLERY_STATE_DELETING; });
}

static void confirmDelete()
{
    startDelete();
    finishDelete();
}

static void bootAndPlayback()
{
    startGalleryIndex();
    assert(galleryIndexBusy());
    show();
    back();
    assert(current_mode == MODE_MAINPAGE && galleryIndexBusy());
    waitFor([] { return !galleryIndexBusy(); });
    assert(getTotalImages() == 0);
    show();
    waitFor([] { return current_mode == MODE_MAINPAGE; });
    assert(notice == "GALLERY EMPTY");
    puts("PASS gallery boot scan, early return and empty album");

    // GALLERY_PATH is "." here. Changing its underlying directory simulates a card swap.
    assert(mkdir("replacement", 0700) == 0 && chdir("replacement") == 0);
    save("CAP00018.jpeg", jpeg(144));
    writerBusy = true;
    assert(!allocateNewFilename() && galleryIndexBusy());
    updateIndex(indexTimer);
    assert(galleryIndexBusy() && getTotalImages() == 0);
    writerBusy = false;
    waitFor([] { return !galleryIndexBusy(); });
    assert(getTotalImages() == 1 && getLastImageID() == 19);
    const char *next = allocateNewFilename();
    assert(next && std::string(next) == "./CAP00019");
    assert(unlink("CAP00018.jpeg") == 0 && chdir("..") == 0 && rmdir("replacement") == 0);
    assert(!allocateNewFilename() && galleryIndexBusy());
    waitFor([] { return !galleryIndexBusy(); });
    assert(getTotalImages() == 0 && getLastImageID() == 0);
    puts("PASS gallery allocation triggers a batched rescan on directory replacement");

    // Each JPEG has a distinct gray level. Check actual decoded pixels after navigation.
    save("CAP00000.jpeg", jpeg(32, 160, 120));
    save("CAP00000.raw", "data");
    save("CAP00001.jpeg", jpeg(64));
    save("CAP00002.jpeg", jpeg(96));
    save("CAP00003.jpeg", jpeg(128));
    save("CAP00004.jpeg", jpeg(160));
    save("CAP00005.jpeg", jpeg(192, 160, 120));
    save("CAP00005.mjpeg", jpeg(192) + jpeg(32) + jpeg(240));
    save("CAP00006.mjpeg", "orphan");
    save("CAP00007.raw", "orphan");
    save("CAP00001.jpeg.bak", "keep");
    show();
    back();
    assert(!galleryIndexBusy() && getTotalImages() == 0);

    openGallery();
    assert(totalImages == 6 && selected() == 5);
    ready();
    assert(std::abs(thumbColor() - 192) < 5);
    press(3);
    waitFor([] { return fullscreen && playing; });
    press(2);
    assert(!review.visible() && notice == "NO RAW DATA");
    assert(std::abs(fullColor() - 192) < 5);
    waitFor([] { return fullColor() < 50; });
    waitFor([] { return fullColor() > 220; });
    waitFor([] { return std::abs(fullColor() - 192) < 5; });
    back();
    assert(!fullscreen);
    rotate(-1);
    ready();
    assert(selected() == 0 && std::abs(thumbColor() - 32) < 5);
    press(3);
    waitFor([] { return fullscreen && !playing; });
    assert(std::abs(fullColor() - 32) < 5);
    press(2);
    assert(!review.visible() && notice == "RAW UNAVAILABLE");
    press(3);
    puts("PASS gallery 160x120 covers, still photos and looping 320x240 MJPEG");
}

static void navigationAndDeletion()
{
    for (int i = 0; i < 65; ++i)
    {
        rotate(i % 3 == 0 ? -1 : 1);
        if (i % 2 == 0)
            tick();
    }
    ready();
    assert(std::abs(thumbColor() - 32 * (selected() + 1)) < 5);
    for (int i = 0; i < 9; ++i)
    {
        press(3);
        back();
        rotate(-1);
    }
    ready();
    assert(std::abs(thumbColor() - 32 * (selected() + 1)) < 5);
    puts("PASS gallery rapid navigation and cancelled decode requests");

    for (int i = 0; i < 6 && selected() != 3; ++i)
        rotate(1);
    assert(selected() == 3 && mkdir("CAP00003.raw", 0700) == 0);
    confirmDelete();
    assert(totalImages == 6 && current_state == GALLERY_STATE_SCANNING && notice == "DELETE ERROR");
    assert(rmdir("CAP00003.raw") == 0);
    waitFor([] { return current_state == GALLERY_STATE_LIST; });
    while (totalImages)
    {
        const int before = totalImages, target = selected();
        confirmDelete();
        assert(totalImages == before - 1);
        if (totalImages)
        {
            assert(selected() != target);
            ready();
            assert(std::abs(thumbColor() - 32 * (selected() + 1)) < 5);
        }
    }
    assert(current_mode == MODE_MAINPAGE);
    assert(unlink("CAP00001.jpeg.bak") == 0 && unlink("CAP00006.mjpeg") == 0 && unlink("CAP00007.raw") == 0);
    puts("PASS gallery deletion errors, exact groups and removing the last photo");
}

static void slowStorage()
{
    save("CAP00008.jpeg", jpeg(32));
    save("CAP00016.jpeg", jpeg(64));
    save("CAP00032.jpeg", jpeg(96));
    openGallery();
    ready();
    back();

    // Change the visible set without changing its size. Do not run the frame
    // timer until the scan thread is inside openat so it cannot hit the gate.
    assert(unlink("CAP00008.jpeg") == 0);
    save("CAP00048.jpeg", jpeg(128));
    pauseOpen = true;
    show();
    assert(galleryIndexBusy() && current_state == GALLERY_STATE_LIST && selected() == 32);
    updateIndex(indexTimer);
    for (int i = 0; i < 5000 && !blocked; ++i)
        usleep(1000);
    assert(blocked);
    ready();
    assert(std::abs(thumbColor() - 96) < 5);
    press(2);
    assert(!deleteButton && notice == "GALLERY SCANNING");
    back();
    assert(current_mode == MODE_MAINPAGE && !galleryIndexBusy() && getLastImageID() == 33);
    const auto reserved = allocateCaptureTarget();
    assert(reserved && reserved.base == "./CAP00033");
    show();
    updateIndex(indexTimer);
    rotate(1);
    ready();
    assert(selected() == 16 && std::abs(thumbColor() - 64) < 5);
    blocked = false;
    waitFor([] { return !galleryIndexBusy(); });
    ready();
    assert(selected() == 16 && totalImages == 3 && centerImageID == 1);
    assert(getLastImageID() == 49 && getImagePosition(8) == 0 && getImagePosition(48) == 3);
    back();
    openGallery();
    ready();
    assert(selected() == 48 && std::abs(thumbColor() - 128) < 5);
    puts("PASS cached covers, responsive Back, cancelled scan and changed external set with preserved selection");

    startDelete();
    pauseDelete = true;
    lv_event_send(deleteButton, LV_EVENT_CLICKED, nullptr);
    waitFor([] { return blocked.load(); });
    assert(current_state == GALLERY_STATE_DELETING && galleryIndexBusy());
    rotate(1);
    press(3);
    assert(selected() == 48 && !fullscreen && !deleteButton);
    back();
    assert(current_mode == MODE_MAINPAGE && !allocateCaptureTarget());
    show();
    assert(current_state == GALLERY_STATE_SCANNING);
    blocked = false;
    waitFor([] { return current_state == GALLERY_STATE_LIST && !galleryIndexBusy(); });
    assert(totalImages == 2 && selected() == 32 && access("CAP00048.jpeg", F_OK));
    failDelete = true;
    confirmDelete();
    assert(notice == "DELETE ERROR" && access("CAP00032.jpeg", F_OK) == 0);
    waitFor([] { return current_state == GALLERY_STATE_LIST && !galleryIndexBusy(); });
    assert(totalImages == 2 && selected() == 32);
    confirmDelete();
    confirmDelete();
    assert(current_mode == MODE_MAINPAGE);
    puts("PASS pending delete blocks duplicate input, survives Back and reentry, read-only failure rescans");
}

static void concurrentReplacement()
{
    save("CAP00057.jpeg", jpeg(88));
    save("CAP00057.raw", "original");
    openGallery();
    startDelete();
    pauseCoverMove = true;
    notice.clear();
    lv_event_send(deleteButton, LV_EVENT_CLICKED, nullptr);
    waitFor([] { return blocked.load(); });
    // The RAW has already moved. Replace the JPEG after its last public
    // identity check and immediately before the kernel moves it.
    assert(access("CAP00057.raw", F_OK) != 0 && access("CAP00057.jpeg", F_OK) == 0);
    save("incoming", jpeg(208));
    assert(rename("incoming", "CAP00057.jpeg") == 0);
    blocked = false;
    waitFor([] { return current_state == GALLERY_STATE_LIST && !galleryIndexBusy(); });
    ready();
    std::string contents;
    assert(std::ifstream("CAP00057.raw") >> contents && contents == "original");
    assert(notice == "DELETE ERROR" && selected() == 57 && std::abs(thumbColor() - 208) < 5);
    back();
    assert(unlink("CAP00057.raw") == 0);

    // A new JPEG arriving while unlinkat is paused must survive. The
    // worker now unlinks only its staged inode, then refreshes the index.
    openGallery();
    startDelete();
    pauseDelete = true;
    notice.clear();
    lv_event_send(deleteButton, LV_EVENT_CLICKED, nullptr);
    waitFor([] { return blocked.load(); });
    assert(access("CAP00057.jpeg", F_OK) != 0 && !allocateCaptureTarget());
    save("CAP00057.jpeg", jpeg(160));
    blocked = false;
    waitFor([] { return current_state == GALLERY_STATE_LIST && !galleryIndexBusy(); });
    ready();
    assert(notice == "DELETE ERROR" && totalImages == 1 && selected() == 57);
    assert(std::abs(thumbColor() - 160) < 5);
    confirmDelete();
    assert(current_mode == MODE_MAINPAGE);
    puts("PASS concurrent replacement at final move and public JPEG re-created immediately before unlink");
}

static void waitMs(uint32_t delay)
{
    const auto start = lv_tick_get();
    waitFor([=] { return lv_tick_elaps(start) >= delay; });
}

static void reversalAndReplacement()
{
    save("CAP00019.jpeg", jpeg(96));
    save("CAP00076.jpeg", jpeg(128));
    save("CAP00076.raw", "old");
    openGallery();
    waitMs(MY_FLY_UP_ANIM_DEFAULT_TIME + 200);
    for (int direction : {-1, 1})
    {
        rotate(direction);
        waitMs(35); // Reverse before the 100 ms delayed move of the old front card.
        rotate(-direction);
        waitMs(MY_MOVE_ANIM_DEFAULT_TIME + 200);
        assert(selected() == 76 && centerImageID == 2 && totalImages == 2);
        const auto *front = image_obj[centerObject()];
        const auto *behind = image_obj[image_pointer_left];
        assert(lv_obj_get_style_x(front, 0) == 50 && lv_obj_get_style_y(front, 0) == 0);
        assert(lv_obj_get_style_x(behind, 0) == 35 && lv_obj_get_style_y(behind, 0) == 4);
        assert(lv_obj_get_style_opa(front, 0) == LV_OPA_COVER);
        assert(lv_obj_get_style_opa(behind, 0) == LV_OPA_COVER);
    }
    puts("PASS gallery two-card reversal ends at distinct target positions");

    ready();
    assert(std::abs(thumbColor() - 128) < 5);
    startDelete();
    save("incoming", jpeg(192));
    assert(rename("incoming", "CAP00076.jpeg") == 0);
    finishDelete();
    assert(current_state == GALLERY_STATE_SCANNING && notice == "DELETE ERROR");
    waitFor([] { return current_state == GALLERY_STATE_LIST; });
    ready();
    assert(totalImages == 2 && selected() == 76 && std::abs(thumbColor() - 192) < 5);
    assert(access("CAP00076.raw", F_OK) == 0);

    startDelete();
    save("incoming", "new");
    assert(rename("incoming", "CAP00076.raw") == 0);
    finishDelete();
    assert(current_state == GALLERY_STATE_SCANNING && notice == "DELETE ERROR");
    waitFor([] { return current_state == GALLERY_STATE_LIST; });
    ready();
    assert(totalImages == 2 && selected() == 76 && access("CAP00076.raw", F_OK) == 0);
    confirmDelete();
    assert(totalImages == 1 && selected() == 19);
    confirmDelete();
    assert(current_mode == MODE_MAINPAGE);
    puts("PASS gallery stale JPEG and companion confirmations rejected and thumbnails refreshed");
}

static std::string rawPlane(float value)
{
    std::string bytes(thermal::RawBytes, '\0');
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    for (size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = char((bits >> (8 * (i % 4))) & 255);
    return bytes;
}

static void openStill(int id)
{
    openGallery();
    ready();
    assert(selected() == id);
    press(3);
    waitFor([] { return fullscreen && !playing; });
}

static void turnRight(int steps)
{
    for (int i = 0; i < steps; ++i)
        rotate(1);
}

static void videoReplacement()
{
    save("CAP00039.jpeg", jpeg(72));
    save("CAP00039.mjpeg", jpeg(72) + jpeg(80));
    openGallery();
    ready();
    press(3);
    waitFor([] { return fullscreen && playing; });
    // Simulate replacing a video with a still while FFmpeg has it open.
    save("CAP00039.raw", rawPlane(21));
    assert(unlink("CAP00039.mjpeg") == 0);
    waitFor([] { return !fullscreen && current_state == GALLERY_STATE_LIST; });
    assert(!playing && !review.visible() && notice == "MEDIA CHANGED");
    ready();
    press(3);
    waitFor([] { return fullscreen && !playing; });
    press(2);
    assert(review.visible());
    back();
    back();
    confirmDelete();
    assert(current_mode == MODE_MAINPAGE);
    puts("PASS looping video replacement triggers a rescan and a fresh still with RAW controls");
}

static void timedVideo()
{
    const std::string frames[] = {jpeg(56), jpeg(124), jpeg(220)};
    save("CAP00046.jpeg", frames[0]);
    save("CAP00046.mjpeg", frames[0] + frames[1] + frames[2]);
    save("CAP00046.csv", "keep");
    CaptureTarget target("CAP00046");
    assert(target.pin(openStorageDirectory(".")));
    timeline::Writer log;
    assert(log.open(target));
    uint64_t space = 1024 * 1024 * 64;
    const uint64_t times[] = {1000, 1180, 1420};
    for (int i = 0; i < 3; ++i)
    {
        timeline::Moment moment;
        moment.session = moment.sample.session = 4;
        moment.receivedMs = times[i];
        moment.sample.sequence = i + 1;
        moment.sample.receivedMs = times[i] - 5;
        moment.sample.state = i == 1 ? TemperatureState::Frozen : TemperatureState::Valid;
        moment.sample.value = {float(33 + i), -3.f, 20.f, {0, .5f}, {1.f, .25f}};
        assert(log.append(moment, reinterpret_cast<const uint8_t *>(frames[i].data()), frames[i].size(), space));
    }
    assert(log.finish());

    openGallery();
    ready();
    press(3);
    waitFor([] { return fullscreen && playing; });
    assert(nextFrameDelay == 180 && std::abs(fullColor() - 56) < 5);
    assert(frameTemperatures && strstr(lv_label_get_text(frameTemperatures), "MAX 33.0"));
    auto start = lastFrameAt;
    waitFor([] { return fullColor() > 100; });
    assert(lv_tick_elaps(start) >= 180 && nextFrameDelay == 240);
    assert(std::abs(fullColor() - 124) < 5 && lv_obj_has_flag(frameTemperatures, LV_OBJ_FLAG_HIDDEN));
    waitFor([] { return fullColor() > 200; });
    assert(lv_tick_elaps(start) >= 420 && !lv_obj_has_flag(frameTemperatures, LV_OBJ_FLAG_HIDDEN));
    assert(strstr(lv_label_get_text(frameTemperatures), "MAX 35.0"));
    waitFor([] { return fullColor() < 80; });
    assert(nextFrameDelay == 180 && strstr(lv_label_get_text(frameTemperatures), "MAX 33.0"));
    back();
    assert(!frameTemperatures);
    startDelete();
    save("replacement", "broken log");
    assert(rename("replacement", "CAP00046.t.csv") == 0);
    finishDelete();
    assert(notice == "DELETE ERROR" && access("CAP00046.mjpeg", F_OK) == 0);
    waitFor([] { return current_state == GALLERY_STATE_LIST && !galleryIndexBusy(); });
    ready();
    press(3);
    waitFor([] { return fullscreen && playing; });
    assert(nextFrameDelay == 40 && !frameTemperatures);
    waitFor([] { return fullColor() > 200; });
    assert(nextFrameDelay == 40 && !frameTemperatures);
    back();
    confirmDelete();
    assert(access("CAP00046.t.csv", F_OK) != 0 && unlink("CAP00046.csv") == 0);
    assert(current_mode == MODE_MAINPAGE);
    puts("PASS timed MJPEG, exact-frame values, hidden frozen samples, damaged log fallback and safe group deletion");
}

static void superPhotos()
{
    const auto original = jpeg(64), raw = rawPlane(24.5f), view = jpeg(210);
    std::vector<uint8_t> tagged(view.begin(), view.end());
    assert(tagSuperPhoto(tagged, raw, original));
    std::string display(tagged.begin(), tagged.end());
    for (int damaged = 0; damaged < 4; ++damaged)
    {
        save("CAP00047.jpeg", damaged == 1 ? jpeg(112) : original);
        save("CAP00047.raw", damaged == 2 ? rawPlane(30) : raw);
        if (damaged == 3)
            display[display.size() / 2] ^= 1;
        save("CAP00047.sr.jpg", display);
        openStill(47);
        assert(!showingSr && std::abs(fullColor() - (damaged == 1 ? 112 : 64)) < 5);
        const auto *first = lv_canvas_get_img(fullscreen)->data;
        rotate(-1);
        if (!damaged)
        {
            assert(srImage && srHint && showingSr);
            const auto *shown = lv_canvas_get_img(fullscreen)->data;
            assert(first != shown);
            assert(std::abs(reinterpret_cast<const lv_color_t *>(shown)[160 + 120 * PreviewWidth].ch.red - 210) < 5);
            rotate(1);
            assert(!showingSr && lv_canvas_get_img(fullscreen)->data == first);
            rotate(1);
        }
        else
            assert(!srImage && !srHint && !showingSr && lv_canvas_get_img(fullscreen)->data == first);
        press(2);
        assert(review.visible());
        back();
        back();
        assert(!srImage && !srHint && !showingSr);
        confirmDelete();
        assert(current_mode == MODE_MAINPAGE);
        for (auto name : {"CAP00047.jpeg", "CAP00047.raw", "CAP00047.sr.jpg"})
            assert(access(name, F_OK) != 0);
    }
    puts("PASS SR toggle, RAW review, same-name source replacement, damaged display and group deletion");
}

static void comparePhotos()
{
    // Keep the reference across the trip back to the camera. The second
    // image does not exist yet when the first one is selected.
    save("CAP00041.jpeg", jpeg(64));
    openStill(41);
    press(2);
    assert(!review.visible() && notice == "NO RAW DATA");
    back();
    back();

    save("CAP00041.raw", rawPlane(20.25f));
    openStill(41);
    press(2);
    assert(review.visible() && !review.baseline() && galleryCoversPreview());
    press(3);
    turnRight(2);
    assert(thermal::panelRegion().x == 66);
    press(2); // F3 closes without committing an unfinished edit.
    assert(!review.visible() && fullscreen);
    press(2);
    assert(review.visible() && thermal::panelRegion().x == 64);
    press(3); // Edit X and commit a non-default position.
    turnRight(1);
    press(3);
    assert(thermal::panelRegion().x == 65);
    turnRight(4);
    press(3); // Set ref.
    assert(review.baseline() && review.baseline()->source.id == 41);
    back();
    assert(!review.visible() && fullscreen);
    back();
    back();
    assert(current_mode == MODE_MAINPAGE && review.baseline() && !galleryCoversPreview());

    save("CAP00042.jpeg", jpeg(96));
    save("CAP00042.raw", rawPlane(27.75f));
    openStill(42);
    press(2);
    assert(review.visible() && thermal::panelRegion().x == 65);
    turnRight(5);
    press(3); // Explicitly confirm a matched view before computing a delta.
    assert(!thermal::panelComparing());
    press(3);
    assert(thermal::panelComparing());
    rotate(1);
    press(3); // Export.
    assert(review.exporting());
    press(3);
    assert(notice == "CSV BUSY");
    back();
    back();
    press(2); // No delete confirmation while the export is being finalized.
    assert(!deleteButton && notice == "CSV BUSY");
    back();
    assert(current_mode == MODE_MAINPAGE);
    waitFor([] { return !review.exporting(); });
    const char *csv = "ThermalCSV/CAP00042-0001.csv";
    assert(notice.find("CAP00042-0001.csv") != std::string::npos);
    std::ifstream in(csv, std::ios::binary);
    const std::string body(std::istreambuf_iterator<char>(in), {});
    assert(std::count(body.begin(), body.end(), '\n') == 32 * 24 + 1);
    assert(body.find("CAP00042,CAP00041,65,48,27.75,20.25,7.5\r\n") != std::string::npos);
    assert(body.find("CAP00042,CAP00041,96,71,27.75,20.25,7.5\r\n") != std::string::npos);
    in.close();
    puts("PASS matched ROI, 7.5 C delta, export after leaving gallery and duplicate press");

    // A new file bearing an old name cannot silently become the baseline.
    save("replacement", rawPlane(44));
    assert(rename("replacement", "CAP00041.raw") == 0);
    openStill(42);
    assert(!review.baseline() && notice == "REFERENCE CHANGED");
    press(2);
    assert(review.visible() && !thermal::panelComparing());
    rotate(-1); // Zones
    rotate(-1); // Export, skipping unavailable reference actions.
    save("replacement", rawPlane(99));
    assert(rename("replacement", "CAP00042.raw") == 0);
    press(3);
    waitFor([] { return !review.exporting(); });
    assert(notice == "CSV ERROR" && access("ThermalCSV/CAP00042-0002.csv", F_OK) != 0);
    back();
    back();
    back();

    openStill(42);
    press(2);
    turnRight(4);
    press(3);
    assert(review.baseline());
    back();
    back();
    confirmDelete();
    assert(!review.baseline());
    confirmDelete();
    assert(current_mode == MODE_MAINPAGE);
    assert(unlink(csv) == 0 && rmdir("ThermalCSV") == 0);
    puts("PASS changed reference invalidation, replaced photo export refused, CSV survives source deletion");
}

static void stopDuringExport()
{
    save("CAP00043.jpeg", jpeg(80));
    save("CAP00043.raw", rawPlane(-12.5f));
    for (int order = 0; order < 4; ++order)
    {
        const bool success = order == 0;
        if (!success)
            save("ThermalCSV", "ordinary file"); // Directory cannot be created.
        openStill(43);
        press(2);
        assert(review.visible() && !review.baseline());
        rotate(-1); // Zones
        rotate(-1); // Export
        press(3);
        assert(review.exporting());
        if (order == 2)
        {
            global_poweroff_request = true;
            waitMs(120); // Completion timer must leave a pending error for stop().
            assert(review.exporting());
        }
        if (order == 3)
        {
            waitFor([] { return !review.exporting(); });
            assert(notice == "CSV ERROR"); // Power key after the timer but before refresh.
        }
        assert(review.stop() == success && !review.exporting() && !review.visible());
        global_poweroff_request = false;
        assert(review.stop()); // A single error is only reported once.
        if (success)
        {
            assert(unlink("ThermalCSV/CAP00043-0001.csv") == 0);
            assert(rmdir("ThermalCSV") == 0);
        }
        else
            assert(unlink("ThermalCSV") == 0);
        back();
        back();
    }
    assert(unlink("CAP00043.jpeg") == 0 && unlink("CAP00043.raw") == 0);
    puts("PASS shutdown joins a pending CSV and preserves storage failures across the final UI tick");
}

static void cleanupTests(int initialDescriptors)
{
    save("CAP00019.jpeg", "bad");
    openGallery();
    ready();
    // An error label on a cleared canvas replaces the previous image.
    int lit = 0;
    for (const auto &pixel : canvas_buffer[centerObject()])
        if (pixel.ch.red)
            ++lit;
    assert(lit > 0 && lit < 240 * 30);
    press(3);
    waitFor([] { return current_state == GALLERY_STATE_LIST; });
    assert(notice == "MEDIA ERROR");
    confirmDelete();
    assert(current_mode == MODE_MAINPAGE);

    save("CAP00000.jpeg", jpeg(56));
    for (int i = 0; i < 30; ++i)
    {
        openGallery();
        if (i % 2)
        {
            ready();
            assert(std::abs(thumbColor() - 56) < 5);
        }
        if (i % 3 == 0)
        {
            press(3);
            back();
        }
        back();
        assert(current_mode == MODE_MAINPAGE);
    }
    waitFor([] { return lv_obj_get_child_cnt(lv_layer_top()) == 0; });
    assert(descriptorCount() == initialDescriptors);
    openGallery();
    press(3);
    assert(stopGallery());
    assert(descriptorCount() == initialDescriptors);
    waitFor([] { return lv_obj_get_child_cnt(lv_layer_top()) == 0; });
    assert(unlink("CAP00000.jpeg") == 0);
    puts("PASS gallery invalid media, 30 visits, LVGL cleanup, file descriptors and shutdown");
}

int main()
{
    av_log_set_level(AV_LOG_ERROR);
    char path[] = "/tmp/lithermal-gallery-ui-XXXXXX";
    assert(mkdtemp(path) && chdir(path) == 0);
    initDisplay();
    const int initialDescriptors = descriptorCount();
    bootAndPlayback();
    navigationAndDeletion();
    slowStorage();
    concurrentReplacement();
    reversalAndReplacement();
    videoReplacement();
    timedVideo();
    superPhotos();
    comparePhotos();
    stopDuringExport();
    cleanupTests(initialDescriptors);
    assert(chdir("/") == 0 && rmdir(path) == 0);
    return 0;
}
