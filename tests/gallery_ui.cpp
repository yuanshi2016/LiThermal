// Use the real gallery with an in-memory display and a private working directory.
// The translation unit includes the UI so it can drive events without a physical encoder.
#include "my_main.h"
#undef GALLERY_PATH
#define GALLERY_PATH "."
#include "../src/ui/menu/gallery.cpp"
#define TJE_IMPLEMENTATION
#include "utils/tiny_jpeg.h"
#include <cassert>
#include <dirent.h>
#include <fstream>
#include <vector>

bool HAL::key_press_event[4]{};
int last_encoder_direction;
current_mode_t current_mode = MODE_MAINPAGE;
static std::string notice;
void camera_notice(const char *text) { notice = text; }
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
    assert(current_state == GALLERY_STATE_SCANNING);
}

static void openGallery()
{
    show();
    waitFor([] { return current_state == GALLERY_STATE_LIST; });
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
    stopGallery();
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
    reversalAndReplacement();
    cleanupTests(initialDescriptors);
    assert(chdir("/") == 0 && rmdir(path) == 0);
    return 0;
}
