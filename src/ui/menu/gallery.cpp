#include <my_main.h>
#include "thermalReview.h"
#include "utils/thermalFiles.h"
#include "utils/recordingTimeline.h"
#include "utils/srPhoto.h"
#include <cerrno>
#include <condition_variable>
#include <system_error>

extern "C" const lv_img_dsc_t clapperboard;

namespace
{
static_assert(sizeof(lv_color_t) == 4, "Gallery frames are BGRA");
struct SrPixels
{
    // std::make_shared on legacy ARM does not support over-aligned objects.
    uint8_t data[PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE + 31];
    uint8_t *buffer() { return reinterpret_cast<uint8_t *>((uintptr_t(data) + 31) & ~uintptr_t(31)); }
};
struct GalleryFrame
{
    int id;
    bool full, video, ok;
    GalleryCapture capture;
    timeline::Playback playback;
    thermal::PhotoPtr photo;
    std::shared_ptr<SrPixels> sr;
    bool referenceChanged, mediaChanged;
    alignas(32) uint8_t pixels[PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE];
};

// Pass an already checked, regular JPEG/MJPEG file to FFmpeg. In particular, don't
// let a replaced path redirect the decoder to another file, FIFO or playlist.
bool openMedia(VideoCodec &codec, int fd)
{
    if (fd < 0)
        return false;
    uint8_t marker[2];
    bool ok = read(fd, marker, sizeof(marker)) == sizeof(marker) &&
              marker[0] == 0xff && marker[1] == 0xd8;
    if (ok)
    {
        char name[40];
        snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
        ok = codec.open(name);
    }
    close(fd);
    return ok;
}

// Only one request and one decoded frame are retained. The main thread consumes
// the frame before submitting another request. No LVGL calls or UI pointers here.
class GalleryDecoder
{
    struct Request
    {
        int id;
        bool full, advance;
        thermal::PhotoPtr reference;
    };
    std::thread worker;
    std::mutex mutex;
    std::condition_variable wake;
    std::atomic<bool> cancel{false};
    bool pending = false, ready = false, stopping = false;
    Request request{};
    GalleryFrame frame;

    void decode(VideoCodec &codec, timeline::Reader &log, const Request &job)
    {
        frame.id = job.id;
        frame.full = job.full;
        frame.playback = {};
        // At end of a raw MJPEG, reopen and start again at the first complete frame.
        frame.mediaChanged = false;
        bool decoded = job.advance && codec.readFrame();
        if (!decoded && !cancel)
        {
            log.close();
            GalleryCapture next;
            const int fd = openGalleryMedia(GALLERY_PATH, job.id, job.full, next);
            // Reopening on loop must not silently switch to a replacement
            // photo or a different video under the same CAP number.
            frame.mediaChanged = job.advance && !next.sameVideo(frame.capture);
            frame.capture = next;
            if (frame.mediaChanged)
            {
                if (fd >= 0)
                    close(fd);
            }
            else
                decoded = openMedia(codec, fd) && codec.readFrame();
            if (decoded && job.full && next.hasVideo() && !cancel)
                log.open(openGalleryTimeline(GALLERY_PATH, next), next.files[GalleryCapture::Video].st_size);
        }
        frame.video = frame.capture.hasVideo();
        frame.ok = decoded && !cancel && codec.convert(frame.pixels, sizeof(frame.pixels));
        if (!job.full || !frame.video || !frame.ok)
        {
            log.close();
            codec.closeInput();
        }
        else if (log.active())
        {
            const auto encoded = codec.referenceFrame(false);
            if (encoded.packet)
                log.next(encoded.packet->data, encoded.packet->size, frame.playback);
            else
                log.close();
        }

        // Only a full still photo needs a temperature plane. Keep all file
        // access and the previous reference check off the LVGL thread.
        frame.referenceChanged = false;
        if (job.full && frame.ok && !frame.video && !cancel)
        {
            frame.photo = thermal::readPhoto(GALLERY_PATH, frame.capture);
            frame.referenceChanged = job.reference &&
                                     !thermal::matchesMap(GALLERY_PATH, job.reference->source, job.reference->data);
            if (frame.photo && !cancel && frame.capture.files[GalleryCapture::SuperPhoto].st_mode)
            {
                // Missing or mismatched renderings must not prevent RAW review.
                try
                {
                    auto sr = std::make_shared<SrPixels>();
                    const int fd = verifiedSuperPhoto(GALLERY_PATH, frame.capture);
                    if (openMedia(codec, fd) && codec.readFrame() && !cancel &&
                        codec.convert(sr->buffer(), PreviewBytes + AV_INPUT_BUFFER_PADDING_SIZE))
                        frame.sr = std::move(sr);
                }
                catch (const std::bad_alloc &) {}
                codec.closeInput();
            }
        }
    }

    void run()
    {
        VideoCodec codec(cancel);
        timeline::Reader log;
        std::unique_lock<std::mutex> lock(mutex);
        for (;;)
        {
            wake.wait(lock, [this] { return pending || stopping; });
            if (stopping)
                return;
            const Request job = std::move(request);
            pending = false;
            cancel = false;
            lock.unlock();
            frame.photo.reset();
            frame.sr.reset();
            if (job.id < 0)
            {
                log.close();
                codec.closeInput();
            }
            else
                decode(codec, log, job);
            lock.lock();
            ready = !cancel && job.id >= 0;
        }
    }

public:
    bool start()
    {
        if (!worker.joinable())
        {
            try
            {
                worker = std::thread(&GalleryDecoder::run, this);
            }
            catch (const std::system_error &)
            {
                return false;
            }
        }
        return true;
    }

    void submit(int id, bool full = false, bool advance = false, thermal::PhotoPtr reference = {})
    {
        std::lock_guard<std::mutex> lock(mutex);
        cancel = true;
        ready = false;
        request = {id, full, advance, std::move(reference)};
        pending = true;
        wake.notify_one();
    }

    const GalleryFrame *poll()
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!ready)
            return nullptr;
        ready = false;
        return &frame;
    }

    void stop()
    {
        if (!worker.joinable())
            return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            cancel = true;
            wake.notify_one();
        }
        worker.join();
        frame.photo.reset();
        frame.sr.reset();
        request.reference.reset();
    }
};

GalleryDecoder decoder;
thermal::Review review;
lv_timer_t *indexTimer = nullptr;
lv_timer_t *frameTimer = nullptr;
bool haveIndex = false;
bool userSelected = false;
int pendingDelete = -1;
bool deleteFailed = false;
uint32_t deleteFailedAt;
lv_obj_t *fullscreen = nullptr;
lv_obj_t *srHint = nullptr;
std::shared_ptr<SrPixels> srImage;
bool showingSr = false;
lv_obj_t *frameTemperatures = nullptr;
lv_obj_t *deleteButton = nullptr;
bool dirty[5];
GalleryCapture displayed[5];
int requestedId = -1;
uint32_t lastFrameAt;
uint32_t nextFrameDelay = 40;
bool playing = false;

static lv_obj_t *image_obj[5];
static lv_color_t canvas_buffer[5][240 * 180];
static lv_color_t canvas_fullscreen_buffer[PreviewWidth * PreviewHeight];
static int image_src_id[5];
lv_obj_t *lbl_fileid = NULL;
static int totalImages = 0;
static int centerImageID = 0; // 当前屏幕中间显示的图像在数组中的位置
typedef enum
{
    GALLERY_STATE_CLOSED,
    GALLERY_STATE_SCANNING,
    GALLERY_STATE_LIST,
    GALLERY_STATE_FULLSCREEN,
    GALLERY_STATE_MENU,
    GALLERY_STATE_DELETING,
} gallery_state_t;
#define GALLERY_CARD_SHOW_Y -13
#define GALLERY_CARD_HIDE_Y -43
gallery_state_t current_state = GALLERY_STATE_CLOSED;
MyCard card_gallery;

static int image_pointer_left = 0; // 左边第一个的位置
static int image_spare_left = 0;   // 左边空闲出的控件个数
static const int image_pos_x_lut[4] = {20, 25, 35, 50};
static const int image_pos_y_lut[4] = {12, 8, 4, 0};
static const int image_fly_delay_lut[4] = {150, 100, 50, 0};
#define GALLERY_POS_RIGHT_X 400

static int centerObject()
{
    return (image_pointer_left + 3 - image_spare_left) % 5;
}

static void image_obj_render(int slot)
{
    // Clear the previous occupant immediately. A bad or missing file must never
    // display someone else's photo under the newly selected file number.
    memset(canvas_buffer[slot], 0, sizeof(canvas_buffer[slot]));
    lv_obj_invalidate(image_obj[slot]);
    displayed[slot].id = -1;
    dirty[slot] = image_src_id[slot] >= 0;
}

static void drawThumbnail(int slot, const GalleryFrame &frame)
{
    auto *canvas = lv_obj_get_child(image_obj[slot], 0);
    displayed[slot] = frame.capture;
    dirty[slot] = false;
    if (!frame.ok)
    {
        // A background card may become the selected card much later.
        lv_draw_label_dsc_t label;
        lv_draw_label_dsc_init(&label);
        label.color = lv_color_white();
        label.align = LV_TEXT_ALIGN_CENTER;
        lv_canvas_draw_text(canvas, 0, 80, 240, &label, "IMAGE ERROR");
        return;
    }
    lv_img_dsc_t src{};
    src.header.w = PreviewWidth;
    src.header.h = PreviewHeight;
    src.header.cf = LV_IMG_CF_TRUE_COLOR;
    src.data_size = PreviewBytes;
    src.data = frame.pixels;
    lv_draw_img_dsc_t draw;
    lv_draw_img_dsc_init(&draw);
    draw.antialias = false;
    draw.zoom = (240 * 256) / PreviewWidth;
    lv_canvas_draw_img(canvas, 0, 0, &src, &draw);
    if (frame.video)
    {
        draw.zoom = 256;
        lv_canvas_draw_img(canvas, 10, 10, &clapperboard, &draw);
    }
}

static void full_screen_hide()
{
    review.leave();
    decoder.submit(-1);
    requestedId = -1;
    playing = false;
    if (fullscreen)
        lv_obj_del(fullscreen);
    fullscreen = nullptr;
    srHint = nullptr;
    srImage.reset();
    showingSr = false;
    frameTemperatures = nullptr;
    current_state = GALLERY_STATE_LIST;
}

static void rescanGallery();

static void showFrameTemperature(const timeline::Playback &frame)
{
    if (!frame.valid)
    {
        if (frameTemperatures)
            lv_obj_add_flag(frameTemperatures, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (!frameTemperatures)
    {
        frameTemperatures = lv_label_create(fullscreen);
        lv_obj_set_style_bg_color(frameTemperatures, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(frameTemperatures, LV_OPA_70, 0);
        lv_obj_set_style_pad_all(frameTemperatures, 3, 0);
        lv_obj_set_style_text_font(frameTemperatures, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(frameTemperatures, lv_color_white(), 0);
        lv_obj_align(frameTemperatures, LV_ALIGN_BOTTOM_MID, 0, -3);
    }
    const auto &v = frame.value;
    char text[64];
    snprintf(text, sizeof(text), "MAX %.1f   AVG %.1f   MIN %.1f C",
             v.maxTemperature, v.averageTemperature, v.minTemperature);
    if (strcmp(text, lv_label_get_text(frameTemperatures)))
        lv_label_set_text(frameTemperatures, text);
    lv_obj_clear_flag(frameTemperatures, LV_OBJ_FLAG_HIDDEN);
}

static void updateGalleryFrame(lv_timer_t *)
{
    if (const auto *frame = decoder.poll())
    {
        requestedId = -1;
        if (frame->full && current_state == GALLERY_STATE_FULLSCREEN)
        {
            if (!frame->ok)
            {
                const bool changed = frame->mediaChanged;
                full_screen_hide();
                if (changed)
                {
                    rescanGallery();
                    camera_notice("MEDIA CHANGED");
                }
                else
                    camera_notice("MEDIA ERROR");
                return;
            }
            memcpy(canvas_fullscreen_buffer, frame->pixels, PreviewBytes);
            if (!fullscreen)
            {
                lastFrameAt = lv_tick_get();
                fullscreen = lv_canvas_create(lv_layer_top());
                lv_canvas_set_buffer(fullscreen, canvas_fullscreen_buffer, PreviewWidth, PreviewHeight, LV_IMG_CF_TRUE_COLOR);
                lv_obj_center(fullscreen);
                lv_obj_fade_in(fullscreen, 300, 0);
                if (!frame->video)
                {
                    review.present(fullscreen, frame->capture, frame->photo, frame->referenceChanged);
                    if (frame->sr)
                    {
                        srImage = frame->sr;
                        srHint = lv_label_create(fullscreen);
                        lv_label_set_text(srHint, "TURN: SHOW SR");
                        lv_obj_set_style_bg_color(srHint, lv_color_hex(0x0b1721), 0);
                        lv_obj_set_style_bg_opa(srHint, LV_OPA_80, 0);
                        lv_obj_set_style_pad_all(srHint, 3, 0);
                        lv_obj_set_style_text_color(srHint, lv_color_hex(0xffcc71), 0);
                        lv_obj_align(srHint, LV_ALIGN_TOP_LEFT, 5, 5);
                    }
                }
            }
            lv_obj_invalidate(fullscreen);
            playing = frame->video;
            if (playing)
            {
                nextFrameDelay = frame->playback.delayMs;
                showFrameTemperature(frame->playback);
            }
        }
        else if (!frame->full)
        {
            for (int i = 0; i < 5; ++i)
                if (dirty[i] && image_src_id[i] == frame->id)
                    drawThumbnail(i, *frame);
        }
    }

    if (current_state == GALLERY_STATE_FULLSCREEN)
    {
        if (playing && requestedId < 0 && lv_tick_elaps(lastFrameAt) >= nextFrameDelay)
        {
            requestedId = image_src_id[centerObject()];
            // Keep the recorded clock across ordinary decode/timer jitter.
            // A long stall starts a fresh interval instead of a burst of frames.
            lastFrameAt += nextFrameDelay;
            if (lv_tick_elaps(lastFrameAt) > 250)
                lastFrameAt = lv_tick_get();
            decoder.submit(requestedId, true, true);
        }
        return;
    }

    // Always prioritize the selected card, dropping work superseded by rotation.
    for (int i = 0; i < 4 - image_spare_left; ++i)
    {
        const int slot = (centerObject() + 5 - i) % 5;
        if (!dirty[slot])
            continue;
        if (requestedId != image_src_id[slot])
        {
            requestedId = image_src_id[slot];
            decoder.submit(requestedId);
        }
        return;
    }
}

static void image_obj_create(int selected)
{
    image_pointer_left = image_spare_left;
    for (int i = 3; i >= 0; --i)
        image_src_id[i] = i < image_spare_left ? -1 : i == 3 ? selected : getPrevImage(image_src_id[i + 1]);
    image_src_id[4] = -1;
    for (int i = 0; i < 5; ++i)
    {
        auto *obj = image_obj[i] = lv_obj_create(lv_layer_top());
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(obj, 240, 180);
        lv_obj_align(obj, LV_ALIGN_LEFT_MID, i == 4 ? GALLERY_POS_RIGHT_X : image_pos_x_lut[i],
                     i == 4 ? 0 : image_pos_y_lut[i]);
        lv_obj_set_style_opa(obj, 0, 0);
        lv_obj_set_style_clip_corner(obj, true, 0);
        auto *canvas = lv_canvas_create(obj);
        lv_canvas_set_buffer(canvas, canvas_buffer[i], 240, 180, LV_IMG_CF_TRUE_COLOR);
        lv_obj_center(canvas);
        image_obj_render(i);
        if (i < 4 && i >= image_spare_left)
            lv_anim_fly_up(obj, MY_FLY_ANIM_DEFAULT_HEIGHT, MY_FLY_UP_ANIM_DEFAULT_TIME, image_fly_delay_lut[i]);
    }
}

static void image_obj_slide_left()
{
    if (totalImages < 2)
        return;
    const int spare = (centerObject() + 1) % 5;
    auto *obj = image_obj[spare];
    lv_anim_del(obj, nullptr);
    lv_obj_set_style_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_transform_angle(obj, 0, 0);
    lv_obj_set_pos(obj, GALLERY_POS_RIGHT_X, 0);
    lv_obj_move_foreground(obj);
    lv_anim_move(obj, image_pos_x_lut[3], 0);
    image_src_id[spare] = getNextImage(image_src_id[centerObject()]);
    image_obj_render(spare);
    centerImageID = centerImageID == totalImages ? 1 : centerImageID + 1;
    lv_label_set_text_fmt(lbl_fileid, "%d/%d", centerImageID, totalImages);

    for (int i = 1; i < 4 - image_spare_left; ++i)
    {
        const int pos = i - 1 + image_spare_left;
        lv_anim_move(image_obj[(image_pointer_left + i) % 5], image_pos_x_lut[pos], image_pos_y_lut[pos],
                     MY_MOVE_ANIM_DEFAULT_TIME, image_fly_delay_lut[i]);
    }
    lv_anim_del(image_obj[image_pointer_left], nullptr);
    lv_obj_fade_out(image_obj[image_pointer_left], MY_MOVE_ANIM_DEFAULT_TIME, 0);
    image_pointer_left = (image_pointer_left + 1) % 5;
}

static void image_obj_slide_right(bool deleting)
{
    if (!deleting && totalImages < 2)
        return;
    const int spare = (image_pointer_left + 4) % 5;
    if (!deleting || totalImages >= 4)
    {
        auto *obj = image_obj[spare];
        lv_anim_del(obj, nullptr);
        lv_obj_set_style_opa(obj, 0, 0);
        lv_obj_set_style_transform_angle(obj, 0, 0);
        lv_obj_set_pos(obj, image_pos_x_lut[image_spare_left], image_pos_y_lut[image_spare_left]);
        lv_obj_move_background(obj);
        lv_obj_fade_in(obj, MY_MOVE_ANIM_DEFAULT_TIME, 0);
        image_src_id[spare] = getPrevImage(image_src_id[image_pointer_left]);
        image_obj_render(spare);
    }
    centerImageID = centerImageID == 1 ? totalImages : centerImageID - 1;
    lv_label_set_text_fmt(lbl_fileid, "%d/%d", centerImageID, totalImages);
    for (int i = 0; i < 3 - image_spare_left; ++i)
    {
        const int pos = i + 1 + image_spare_left;
        lv_anim_move(image_obj[(image_pointer_left + i) % 5], image_pos_x_lut[pos], image_pos_y_lut[pos],
                     MY_MOVE_ANIM_DEFAULT_TIME, image_fly_delay_lut[pos - 1]);
    }
    if (deleting)
    {
        image_src_id[centerObject()] = -1;
        dirty[centerObject()] = false;
        lv_my_anim_fall_down(image_obj[centerObject()], MY_POP_FALL_ANIM_DEFAULT_TIME, 0, false);
    }
    else
        lv_anim_move(image_obj[centerObject()], GALLERY_POS_RIGHT_X, 0);
    if (deleting && totalImages < 4)
        image_spare_left = 4 - totalImages;
    else
        image_pointer_left = spare;
}

static void closeDeleteButton()
{
    if (deleteButton)
    {
        HAL::releaseMenuFocus();
        lv_obj_del(deleteButton);
    }
    deleteButton = nullptr;
    current_state = GALLERY_STATE_LIST;
}

static void releaseGalleryCards()
{
    if (frameTimer)
    {
        lv_timer_del(frameTimer);
        frameTimer = nullptr;
        decoder.submit(-1);
        requestedId = -1;
        for (auto &obj : image_obj)
        {
            // All five canvases exist even if the gallery has just one picture.
            lv_obj_del(obj);
            obj = nullptr;
        }
    }
}

static void rescanGallery()
{
    releaseGalleryCards();
    current_state = GALLERY_STATE_SCANNING;
    lv_label_set_text(lbl_fileid, "Scanning...");
    startGalleryIndex();
}

static void stopIndexTimer();

static void menu_gallery_hide()
{
    // Cancel an optional refresh immediately. A first index or a confirmed
    // delete keeps running for the camera even after the user presses Back.
    if (haveIndex && pendingDelete < 0)
        stopIndexTimer();
    releaseGalleryCards();
    card_gallery.move(0, GALLERY_CARD_HIDE_Y);
    lv_obj_del_delayed(card_gallery.obj, MY_MOVE_ANIM_DEFAULT_TIME);
    card_gallery.obj = nullptr;
    lbl_fileid = nullptr;
    current_state = GALLERY_STATE_CLOSED;
    current_mode = MODE_MAINPAGE;
}

static void updateIndex(lv_timer_t *);

static bool enableIndexTimer()
{
    if (!indexTimer)
        indexTimer = lv_timer_create(updateIndex, 5, nullptr);
    else
    {
        lv_timer_set_period(indexTimer, 5);
        lv_timer_reset(indexTimer);
    }
    return indexTimer != nullptr;
}

static void stopIndexTimer()
{
    if (indexTimer)
        lv_timer_del(indexTimer);
    indexTimer = nullptr;
    cancelGalleryScan();
}

static void reportDeleteError()
{
    deleteFailed = true;
    deleteFailedAt = lv_tick_get();
    if (current_state == GALLERY_STATE_CLOSED)
        startGalleryIndex();
    else
        rescanGallery();
    camera_save_error("DELETE ERROR");
}

static void createDeleteButton()
{
    current_state = GALLERY_STATE_MENU;
    auto *button = deleteButton = lv_btn_create(image_obj[centerObject()]);
    lv_obj_set_size(button, 70, 40);
    lv_obj_align(button, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0xf44336), 0);
    lv_obj_t *label = lv_label_create(button);
    lv_obj_set_style_text_font(label, &ui_font_ali24, 0);
    lv_label_set_text(label, "删除");
    lv_obj_set_align(label, LV_ALIGN_RIGHT_MID);
    lv_obj_fade_in(button, 300, 0);
    lv_group_focus_obj(button);
    lv_obj_add_event_cb(button, [](lv_event_t *e) {
        if (e->target != deleteButton || current_state != GALLERY_STATE_MENU)
            return;
        if (!e->target->user_data)
        {
            lv_label_set_text(lv_obj_get_child(e->target, 0), "确认删除");
            lv_anim_size(e->target, 120, 40);
            e->target->user_data = e->target;
            return;
        }
        closeDeleteButton();
        const auto &shown = displayed[centerObject()];
        if (!enableIndexTimer() || !queueGalleryDelete(shown))
        {
            reportDeleteError();
            return;
        }
        pendingDelete = shown.id;
        current_state = GALLERY_STATE_DELETING;
        lv_label_set_text(lbl_fileid, "Deleting...");
    }, LV_EVENT_CLICKED, nullptr);
}

static bool showCards(int selected = -1)
{
    totalImages = getTotalImages();
    if (!totalImages || !decoder.start())
        return false;
    frameTimer = lv_timer_create(updateGalleryFrame, 5, nullptr);
    if (!frameTimer)
        return false;
    centerImageID = getImagePosition(selected);
    if (!centerImageID)
    {
        centerImageID = totalImages;
        selected = getPrevImage(-1);
    }
    image_spare_left = totalImages < 4 ? 4 - totalImages : 0;
    image_obj_create(selected);
    lv_obj_move_foreground(card_gallery.obj);
    lv_label_set_text_fmt(lbl_fileid, "%d/%d", centerImageID, totalImages);
    current_state = GALLERY_STATE_LIST;
    return true;
}

static void finishDelete(bool ok)
{
    const int deleted = pendingDelete;
    pendingDelete = -1;
    stopIndexTimer();
    if (!ok)
    {
        reportDeleteError();
        return;
    }
    deleteFailed = false;
    review.forget(deleted);
    if (current_state == GALLERY_STATE_SCANNING)
    {
        // The user backed out and reopened the album while deletion was running.
        startGalleryIndex();
        return;
    }
    if (current_state != GALLERY_STATE_DELETING)
        return;
    totalImages = getTotalImages();
    if (!totalImages)
        menu_gallery_hide();
    else
    {
        current_state = GALLERY_STATE_LIST;
        image_obj_slide_right(true);
    }
}

static void updateIndex(lv_timer_t *timer)
{
    // A collision can request a rescan from the camera page. Don't discard an
    // in-flight writer's reservation before its first file has appeared.
    if (global_poweroff_request ||
        (haveIndex && current_state == GALLERY_STATE_CLOSED && camera_media_busy()))
    {
        lv_timer_set_period(timer, 50);
        return;
    }

    // Never replace a list underneath a fullscreen photo or a modal control.
    if (current_state == GALLERY_STATE_FULLSCREEN || current_state == GALLERY_STATE_MENU)
        return;
    if (!galleryIndexBusy())
        queueGalleryScan(GALLERY_PATH, startGalleryIndex);
    const GalleryWork result = pollGalleryWork();
    if (result == GalleryWork::Pending)
    {
        lv_timer_set_period(timer, 5);
        return;
    }
    if (pendingDelete >= 0)
    {
        finishDelete(result == GalleryWork::Deleted);
        return;
    }
    haveIndex = result == GalleryWork::Updated || result == GalleryWork::Unchanged;
    if (haveIndex)
        stopIndexTimer();
    else
        lv_timer_set_period(timer, 3000); // A card unavailable at boot may become ready later.

    if (current_state == GALLERY_STATE_CLOSED)
        return;
    const bool cached = current_state == GALLERY_STATE_LIST;
    if (cached && result == GalleryWork::Unchanged)
        return;
    const int selected = cached && userSelected ? image_src_id[centerObject()] : -1;
    releaseGalleryCards();
    if (!haveIndex || !showCards(selected))
    {
        camera_notice(haveIndex && !getTotalImages() ? "GALLERY EMPTY" : "GALLERY ERROR");
        menu_gallery_hide();
    }
}
} // namespace

bool galleryCoversPreview()
{
    // Leave live video on during the fade so the previous frame is not
    // replaced by a black background halfway through the transition.
    return fullscreen && (review.visible() || lv_obj_get_style_opa(fullscreen, 0) == LV_OPA_COVER);
}

void startGalleryIndex()
{
    if (galleryIndexBusy())
        return;
    if (!enableIndexTimer())
    {
        camera_notice("GALLERY ERROR");
        if (current_state == GALLERY_STATE_SCANNING)
            menu_gallery_hide();
        return;
    }
    queueGalleryScan(GALLERY_PATH, startGalleryIndex);
}

bool stopGallery()
{
    stopIndexTimer();
    if (current_state == GALLERY_STATE_FULLSCREEN)
        full_screen_hide();
    if (current_state == GALLERY_STATE_MENU)
        closeDeleteButton();
    if (current_state != GALLERY_STATE_CLOSED)
        menu_gallery_hide();
    const bool csvSaved = review.stop();
    decoder.stop();
    const bool deleted = stopGalleryWork() && !(deleteFailed && lv_tick_elaps(deleteFailedAt) < 2000);
    deleteFailed = false;
    pendingDelete = -1;
    return csvSaved && deleted;
}

void menu_gallery_show()
{
    if (current_state != GALLERY_STATE_CLOSED)
        return;
    current_state = GALLERY_STATE_SCANNING;
    HAL::key_press_event[2] = HAL::key_press_event[3] = false;
    card_gallery.create(lv_layer_top(), 0, GALLERY_CARD_HIDE_Y, 140, 33, LV_ALIGN_TOP_MID);
    card_gallery.show(CARD_ANIM_NONE);
    card_gallery.move(0, GALLERY_CARD_SHOW_Y);
    lv_obj_clear_flag(card_gallery.obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(card_gallery.obj, 128, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(card_gallery.obj, 0, 0);
    lbl_fileid = lv_label_create(card_gallery.obj);
    lv_obj_set_align(lbl_fileid, LV_ALIGN_TOP_MID);
    lv_label_set_text(lbl_fileid, "Scanning...");
    userSelected = false;
    startGalleryIndex();
    // Let the decoder open the selected cover immediately from the last good
    // index. The fresh listing will reconcile any additions and removals.
    if (current_state == GALLERY_STATE_SCANNING && haveIndex && pendingDelete < 0 && getTotalImages())
        showCards();
}

void menu_gallery_loop(bool back)
{
    const int direction = last_encoder_direction;
    const bool menu = HAL::key_press_event[2];
    const bool enter = HAL::key_press_event[3];
    last_encoder_direction = 0;
    HAL::key_press_event[2] = HAL::key_press_event[3] = false;

    switch (current_state)
    {
    case GALLERY_STATE_CLOSED:
        return;
    case GALLERY_STATE_SCANNING:
    case GALLERY_STATE_DELETING:
        if (back)
            menu_gallery_hide();
        return;
    case GALLERY_STATE_FULLSCREEN:
        if (fullscreen && !playing && review.input(GALLERY_PATH, direction, enter, back, menu))
            return;
        if (direction && !enter && !menu && !back && srImage && srHint && fullscreen)
        {
            showingSr = !showingSr;
            void *pixels = showingSr ? static_cast<void *>(srImage->buffer()) : canvas_fullscreen_buffer;
            lv_canvas_set_buffer(fullscreen, pixels, PreviewWidth, PreviewHeight, LV_IMG_CF_TRUE_COLOR);
            lv_label_set_text(srHint, showingSr ? "SR / TURN: JPEG" : "TURN: SHOW SR");
            lv_obj_invalidate(fullscreen);
            return;
        }
        if (menu && !back)
        {
            camera_notice(playing ? "NO RAW DATA" : "IMAGE LOADING");
            return;
        }
        if (back || enter)
            full_screen_hide();
        return;
    case GALLERY_STATE_MENU:
        if (back || menu || direction)
            closeDeleteButton();
        if (back || menu || !direction)
            return;
        break;
    case GALLERY_STATE_LIST:
        if (back)
        {
            menu_gallery_hide();
            return;
        }
        if (menu)
        {
            if (review.exporting())
                camera_notice("CSV BUSY");
            else if (galleryIndexBusy())
                camera_notice("GALLERY SCANNING");
            else if (dirty[centerObject()])
                camera_notice("IMAGE LOADING");
            else
                createDeleteButton();
            return;
        }
        if (enter)
        {
            userSelected = true;
            current_state = GALLERY_STATE_FULLSCREEN;
            requestedId = image_src_id[centerObject()];
            lastFrameAt = lv_tick_get();
            decoder.submit(requestedId, true, false, review.baseline());
            return;
        }
        break;
    }
    if (direction)
        userSelected = true;
    if (direction > 0)
        image_obj_slide_right(false);
    else if (direction < 0)
        image_obj_slide_left();
}
