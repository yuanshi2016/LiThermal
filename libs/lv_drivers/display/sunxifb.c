/**
 * @file sunxifb.c
 *
 */

/*********************
 *      INCLUDES
 *********************/
#include "sunxifb.h"
#if USE_SUNXIFB

#include <stdlib.h>
#include <unistd.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>

#ifdef LV_USE_SUNXIFB_DEBUG
#include <sys/time.h>
#endif /* LV_USE_SUNXIFB_DEBUG */

#ifdef USE_SUNXIFB_G2D
#include "sunximem.h"
#include "sunxig2d.h"
#endif /* USE_SUNXIFB_G2D */

/*********************
 *      DEFINES
 *********************/
#ifndef SUNXIFB_PATH
#define SUNXIFB_PATH  "/dev/fb0"
#endif

/**********************
 *      TYPEDEFS
 **********************/

/**********************
 *      STRUCTURES
 **********************/

/**********************
 *  STATIC PROTOTYPES
 **********************/

/**********************
 *  STATIC VARIABLES
 **********************/
static struct fb_var_screeninfo vinfo;
static struct fb_fix_screeninfo finfo;
static char *fbp = 0;
static size_t screensize = 0;
static int fbfd = -1;
static void *fb_mapping;
static uint32_t fbp_w;
static uint32_t fbp_h;
static uint32_t fbp_line_length;
static sunxifb_stats_t stats;

#ifdef USE_SUNXIFB_DOUBLE_BUFFER
#define FBIO_CACHE_SYNC         0x4630
#define FBIO_ENABLE_CACHE       0x4631
#define FBIO_GET_IONFD          0x4632
#define FBIO_GET_PHY_ADDR       0x4633
#define FBIOGET_DMABUF          _IOR('F', 0x21, struct fb_dmabuf_export)

struct sunxifb_info {
    char *screenfbp[2];
    uint32_t fbnum;
    uint32_t fbindex; /* Next back page, never the current scanout page. */
    volatile bool dbuf_en;
    bool cached, pan_unknown;
#ifdef USE_SUNXIFB_G2D
#ifdef USE_SUNXIFB_G2D_ROTATE
    g2d_blt_flags_h rotated;
    char *rotatefbp;
    uintptr_t rotatefbp_phy;
    uint32_t rotatefbp_w;
    uint32_t rotatefbp_h;
#endif /* USE_SUNXIFB_G2D_ROTATE */
#endif /* USE_SUNXIFB_G2D */
};

static struct sunxifb_info sinfo;

static void note_failure(uint64_t *count, const char *operation)
{
    /* Persistent errors must not flood the console at display refresh rate. */
    ++*count;
    if ((*count & (*count - 1)) == 0)
        perror(operation);
}
#endif /* USE_SUNXIFB_DOUBLE_BUFFER */

/**********************
 *      MACROS
 **********************/

/**********************
 *   GLOBAL FUNCTIONS
 **********************/
sunxifb_stats_t sunxifb_get_stats(void)
{
    return stats;
}

bool sunxifb_init(uint32_t rotated) {
    if (fbfd >= 0)
        return false;
    memset(&stats, 0, sizeof(stats));
#ifdef USE_SUNXIFB_DOUBLE_BUFFER
    memset(&sinfo, 0, sizeof(sinfo));
#endif
    // Open the file for reading and writing
    fbfd = open(SUNXIFB_PATH, O_RDWR);
    if (fbfd == -1) {
        perror("Error: cannot open framebuffer device");
        return false;
    }

    // Get fixed screen information
    if (ioctl(fbfd, FBIOGET_FSCREENINFO, &finfo) == -1) {
        perror("Error reading fixed information");
        return false;
    }

    // Get variable screen information
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vinfo) == -1) {
        perror("Error reading variable information");
        return false;
    }

    // The flush path copies LVGL pixels verbatim, with no color conversion.
    // A packed 24-bit framebuffer cannot accept a row of 32-bit pixels.
    if (vinfo.bits_per_pixel != sizeof(lv_color_t) * 8 ||
        finfo.line_length % sizeof(lv_color_t) != 0) {
        fprintf(stderr, "Framebuffer and LVGL pixel formats differ\n");
        return false;
    }
    if (!vinfo.xres || !vinfo.yres || !finfo.line_length ||
        (uint64_t)vinfo.yoffset + vinfo.yres > finfo.smem_len / finfo.line_length ||
        (uint64_t)vinfo.xoffset + vinfo.xres > finfo.line_length / sizeof(lv_color_t)) {
        fprintf(stderr, "Invalid framebuffer dimensions\n");
        return false;
    }

#ifdef USE_SUNXIFB_DOUBLE_BUFFER
    /* Extra physical memory alone does not imply two pannable pages. */
    sinfo.dbuf_en = vinfo.xoffset == 0 &&
            (vinfo.yoffset == 0 || vinfo.yoffset == vinfo.yres) &&
            vinfo.yres <= vinfo.yres_virtual / 2 &&
            vinfo.yres <= finfo.smem_len / finfo.line_length / 2;
    sinfo.fbnum = sinfo.dbuf_en ? 2 : 1;
#ifdef USE_SUNXIFB_CACHE
    if (sinfo.dbuf_en) {
        uintptr_t args[2] = { 1, 0 };
        sinfo.cached = ioctl(fbfd, FBIO_ENABLE_CACHE, args) >= 0;
        if (!sinfo.cached)
            note_failure(&stats.cache_failures, "FBIO_ENABLE_CACHE");
    }
#endif /* USE_SUNXIFB_CACHE */
#endif

    // Figure out the size of the screen in bytes
    screensize = finfo.smem_len; //finfo.line_length * vinfo.yres;

    // Map the device to memory
    fbp = (char*) mmap(0, screensize, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd,
            0);
    if (fbp == MAP_FAILED) {
        fbp = NULL;
        perror("Error: failed to map framebuffer device to memory");
        return false;
    }

    fb_mapping = fbp;
    printf("wh=%dx%d, vwh=%dx%d, bpp=%d, rotated=%d\n", vinfo.xres, vinfo.yres,
            vinfo.xres_virtual, vinfo.yres_virtual, vinfo.bits_per_pixel,
            rotated);

    fbp_w = vinfo.xres;
    fbp_h = vinfo.yres;
    fbp_line_length = finfo.line_length;

#ifdef USE_SUNXIFB_DOUBLE_BUFFER
    if (sinfo.fbnum > 1) {
        printf("Turn on double buffering.\n");

        sinfo.screenfbp[0] = fbp;
        sinfo.screenfbp[1] = fbp + finfo.line_length * vinfo.yres;

        sinfo.fbindex = vinfo.yoffset == 0;
        fbp = sinfo.screenfbp[sinfo.fbindex];

#ifdef USE_SUNXIFB_G2D
        printf("Turn on 2d hardware acceleration.\n");

        if (!sunxifb_g2d_init(vinfo.bits_per_pixel) || !sunxifb_mem_init())
            return false;

#ifdef USE_SUNXIFB_G2D_ROTATE
        printf("Turn on 2d hardware acceleration rotate.\n");

        sinfo.rotatefbp = sunxifb_mem_alloc(finfo.line_length * vinfo.yres, "sunxifb_rotate");
        if (sinfo.rotatefbp == NULL) {
            perror("Error: cannot malloc rotate buffer");
            return false;
        }

        fbp = sinfo.rotatefbp;
        memset(fbp, 0, finfo.line_length * vinfo.yres);
        sinfo.rotatefbp_phy = (uintptr_t) sunxifb_mem_get_phyaddr(
                sinfo.rotatefbp);

        if (!sinfo.rotatefbp_phy) {
            fprintf(stderr, "Cannot map rotation buffer for G2D\n");
            return false;
        }

        switch (rotated) {
        case LV_DISP_ROT_90:
            sinfo.rotated = G2D_ROT_270;
            sinfo.rotatefbp_w = vinfo.yres;
            sinfo.rotatefbp_h = vinfo.xres;
            fbp_w = vinfo.yres;
            fbp_h = vinfo.xres;
            break;
        case LV_DISP_ROT_180:
            sinfo.rotated = G2D_ROT_180;
            sinfo.rotatefbp_w = vinfo.xres;
            sinfo.rotatefbp_h = vinfo.yres;
            break;
        case LV_DISP_ROT_270:
            sinfo.rotated = G2D_ROT_90;
            sinfo.rotatefbp_w = vinfo.yres;
            sinfo.rotatefbp_h = vinfo.xres;
            fbp_w = vinfo.yres;
            fbp_h = vinfo.xres;
            break;
        default:
            sinfo.rotated = G2D_ROT_0;
            sinfo.rotatefbp_w = vinfo.xres;
            sinfo.rotatefbp_h = vinfo.yres;
            break;
        }
        /* G2D treats the source as a packed image even on a padded LCD. */
        fbp_line_length = fbp_w * sizeof(lv_color_t);
#endif /* USE_SUNXIFB_G2D_ROTATE */
#endif /* USE_SUNXIFB_G2D */
    }
#else
    memset(fbp, 0, screensize);
#endif /* USE_SUNXIFB_DOUBLE_BUFFER */
    return true;
}

void sunxifb_exit(void) {
    if (fbfd < 0)
        return;
#ifdef USE_SUNXIFB_DOUBLE_BUFFER
#ifdef USE_SUNXIFB_CACHE
    uintptr_t args[2] = { 0, 0 };
    if (sinfo.cached && ioctl(fbfd, FBIO_ENABLE_CACHE, args) < 0) {
        perror("Error: FBIO_ENABLE_CACHE fail");
    }
#endif /* USE_SUNXIFB_CACHE */

#ifdef USE_SUNXIFB_G2D
    sunxifb_g2d_deinit();

#ifdef USE_SUNXIFB_G2D_ROTATE
    if (sinfo.rotatefbp)
        sunxifb_mem_free((void **) &sinfo.rotatefbp, "sunxifb_rotate");
#endif /* USE_SUNXIFB_G2D_ROTATE */
    sunxifb_mem_deinit();
#endif /* USE_SUNXIFB_G2D */
#endif /* USE_SUNXIFB_DOUBLE_BUFFER */
    if (fb_mapping) {
        munmap(fb_mapping, screensize);
        fb_mapping = NULL;
    }
    close(fbfd);
    fbfd = -1;
    fbp = NULL;
}

#ifdef USE_SUNXIFB_DOUBLE_BUFFER
static bool sync_page(unsigned page)
{
#ifdef USE_SUNXIFB_CACHE
    if (sinfo.cached) {
        uintptr_t args[2] = {(uintptr_t)sinfo.screenfbp[page], finfo.line_length * vinfo.yres};
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (ioctl(fbfd, FBIO_CACHE_SYNC, args) >= 0)
                return true;
            note_failure(&stats.cache_failures, "FBIO_CACHE_SYNC");
        }
        return false;
    }
#else
    (void)page;
#endif
    return true;
}

/* A failed pan may still have reached the controller. Do not write another
 * physical page until the kernel has confirmed which one is visible. */
static bool resolve_front(void)
{
    if (!sinfo.pan_unknown)
        return true;
    struct fb_var_screeninfo current;
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &current) < 0 ||
        current.xres != vinfo.xres || current.yres != vinfo.yres ||
        current.xres_virtual != vinfo.xres_virtual || current.yres_virtual != vinfo.yres_virtual ||
        current.bits_per_pixel != vinfo.bits_per_pixel || current.xoffset ||
        (current.yoffset && current.yoffset != vinfo.yres))
        return false;
#ifndef USE_SUNXIFB_G2D_ROTATE
    const bool page_changed = current.yoffset != vinfo.yoffset;
#endif
    vinfo.yoffset = current.yoffset;
    sinfo.fbindex = !current.yoffset;
    sinfo.pan_unknown = false;
#ifndef USE_SUNXIFB_G2D_ROTATE
    fbp = sinfo.screenfbp[sinfo.fbindex];
    if (page_changed)
        memcpy(fbp, sinfo.screenfbp[!sinfo.fbindex], finfo.line_length * vinfo.yres);
#endif
    return true;
}

static bool flip_page(unsigned page)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        struct fb_var_screeninfo next = vinfo;
        next.yoffset = page * vinfo.yres;
        if (ioctl(fbfd, FBIOPAN_DISPLAY, &next) >= 0) {
            vinfo.yoffset = page * vinfo.yres;
            sinfo.fbindex = !page;
            return true;
        }
        note_failure(&stats.pan_failures, "FBIOPAN_DISPLAY");
        sinfo.pan_unknown = true;
        if (!resolve_front())
            return false;
        if (sinfo.fbindex != page)
            return true; /* Switched despite the error. Never switch back here. */
    }
    return false;
}

static bool present_frame(void)
{
    if (!resolve_front())
        return false;
    const unsigned page = sinfo.dbuf_en ? sinfo.fbindex : !sinfo.fbindex;
    if (!sync_page(page))
        return false;

#ifdef USE_SUNXIFB_G2D_ROTATE
    /* The SDK's ION flush has no status. Both the G2D transfer and the
     * framebuffer cache sync, in contrast, can be checked before each pan. */
    sunxifb_mem_flush_cache(sinfo.rotatefbp, finfo.line_length * vinfo.yres);
    if (sunxifb_g2d_blit_to_fb(sinfo.rotatefbp_phy, sinfo.rotatefbp_w,
            sinfo.rotatefbp_h, 0, 0, sinfo.rotatefbp_w, sinfo.rotatefbp_h,
            finfo.smem_start, finfo.line_length / sizeof(lv_color_t),
            vinfo.yres_virtual, 0, page * vinfo.yres, vinfo.xres, vinfo.yres,
            sinfo.rotated) < 0) {
        note_failure(&stats.blit_failures, "G2D framebuffer copy");
        /* The board uses ROT_0. Overwrite even a partially copied back page.
         * With a real rotation keep the previous frame and retry next time. */
        if (sinfo.rotated != G2D_ROT_0)
            return false;
        for (uint32_t y = 0; y < vinfo.yres; ++y)
            memcpy(sinfo.screenfbp[page] + y * finfo.line_length,
                   sinfo.rotatefbp + y * fbp_line_length, fbp_line_length);
        if (!sync_page(page))
            return false;
        ++stats.cpu_fallbacks;
    }
#endif
    if (!sinfo.dbuf_en)
        return true;
    if (!flip_page(page))
        return false;
    ++stats.flips;
#ifndef USE_SUNXIFB_G2D_ROTATE
    /* Partial updates in direct mode need the new front as their starting point. */
    fbp = sinfo.screenfbp[sinfo.fbindex];
    memcpy(fbp, sinfo.screenfbp[page], finfo.line_length * vinfo.yres);
#endif
    return true;
}
#endif

/**
 * Flush a buffer to the marked area
 * @param drv pointer to driver where this function belongs
 * @param area an area where to copy `color_p`
 * @param color_p an array of pixel to copy to the `area` part of the screen
 */
void sunxifb_flush(lv_disp_drv_t *drv, const lv_area_t *area,
        lv_color_t *color_p) {
#if defined(USE_SUNXIFB_DOUBLE_BUFFER) && !defined(USE_SUNXIFB_G2D_ROTATE)
    if (!resolve_front()) {
        if (lv_disp_flush_is_last(drv))
            ++stats.dropped;
        lv_disp_flush_ready(drv);
        return;
    }
#endif
    if (!fbp || !area || !color_p || area->x1 > area->x2 || area->y1 > area->y2
            || area->x2 < 0 || area->y2 < 0
            || area->x1 > (int32_t) fbp_w - 1
            || area->y1 > (int32_t) fbp_h - 1) {
        lv_disp_flush_ready(drv);
        return;
    }

    /*Truncate the area to the screen*/
    int32_t act_x1 = area->x1 < 0 ? 0 : area->x1;
    int32_t act_y1 = area->y1 < 0 ? 0 : area->y1;
    int32_t act_x2 =
            area->x2 > (int32_t) fbp_w - 1 ? (int32_t) fbp_w - 1 : area->x2;
    int32_t act_y2 =
            area->y2 > (int32_t) fbp_h - 1 ? (int32_t) fbp_h - 1 : area->y2;

    /* Initialization verified that LCD and LVGL pixels are the same size.
     * Clipping changes the destination width, never the source stride. */
    const size_t source_stride = area->x2 - area->x1 + 1;
    const size_t row_bytes = (act_x2 - act_x1 + 1) * sizeof(lv_color_t);
    char *target = fbp;
#ifdef USE_SUNXIFB_DOUBLE_BUFFER
    if (sinfo.fbnum <= 1)
#endif
        target += vinfo.yoffset * finfo.line_length + vinfo.xoffset * sizeof(lv_color_t);
    for (int32_t y = act_y1; y <= act_y2; ++y) {
        const size_t source = (y - area->y1) * source_stride + (act_x1 - area->x1);
        memcpy(target + y * fbp_line_length + act_x1 * sizeof(lv_color_t),
               color_p + source, row_bytes);
    }

#ifdef USE_SUNXIFB_DOUBLE_BUFFER
    if (sinfo.fbnum > 1 && lv_disp_flush_is_last(drv)) {
        if (!present_frame())
            ++stats.dropped;

#ifdef LV_USE_SUNXIFB_DEBUG
        static struct timeval new, old;
        static uint32_t cur_fps, avg_fps, max_fps, min_fps = 60, fps_cnt, first;
        gettimeofday(&new, NULL);
        if (new.tv_sec * 1000 - old.tv_sec * 1000 >= 1000) {
            if (first > 4) {
                if (first > 64) {
                    fps_cnt = 0;
                    avg_fps = 0;
                    max_fps = 0;
                    min_fps = 60;
                    first = 4;
                }
                fps_cnt++;
                avg_fps += cur_fps;
                if (max_fps < cur_fps)
                    max_fps = cur_fps;
                if (min_fps > cur_fps)
                    min_fps = cur_fps;
            }

            if (fps_cnt > 0)
                printf("sunxifb_flush fps_cnt=%u cur_fps=%u, max_fps=%u, "
                        "min_fps=%u, cur_page=%d, avg_fps=%.2f\n", fps_cnt,
                        cur_fps, max_fps, min_fps, sinfo.fbindex,
                        (float) avg_fps / (float) fps_cnt);

            first++;
            old = new;
            cur_fps = 0;
        } else {
            cur_fps++;
        }
#endif /* LV_USE_SUNXIFB_DEBUG */
    }
#endif /* USE_SUNXIFB_DOUBLE_BUFFER */

    lv_disp_flush_ready(drv);
}

void sunxifb_get_sizes(uint32_t *width, uint32_t *height) {
    if (width)
        *width = fbp_w;

    if (height)
        *height = fbp_h;
}

void* sunxifb_alloc(size_t size, char *label) {
#if defined(LV_USE_SUNXIFB_G2D_FILL) || defined(LV_USE_SUNXIFB_G2D_BLIT) \
    || defined(LV_USE_SUNXIFB_G2D_BLEND) || defined(LV_USE_SUNXIFB_G2D_SCALE)
    return sunxifb_mem_alloc(size, label);
#else
    return malloc(size);
#endif
}

void sunxifb_free(void **data, char *label) {
#if defined(LV_USE_SUNXIFB_G2D_FILL) || defined(LV_USE_SUNXIFB_G2D_BLIT) \
    || defined(LV_USE_SUNXIFB_G2D_BLEND) || defined(LV_USE_SUNXIFB_G2D_SCALE)
    sunxifb_mem_free(data, label);
#else
    if (*data != NULL) {
        free(*data);
        *data = NULL;
    }
#endif
}

#ifdef USE_SUNXIFB_DOUBLE_BUFFER
bool sunxifb_get_dbuf_en() {
    return sinfo.dbuf_en;
}

int sunxifb_set_dbuf_en(lv_disp_drv_t *drv, bool dbuf_en) {
    if (!fb_mapping || !drv || !drv->draw_buf)
        return -1;
    if (sinfo.dbuf_en == dbuf_en)
        return 0;
    if (drv->draw_buf->flushing)
        return -2;
    if (sinfo.fbnum < 2 || !resolve_front())
        return -1;

    /* Keep the mapping and its cache policy. A mode change alone must never
     * flip to an unprepared page or invalidate pointers used by LVGL. */
#ifndef USE_SUNXIFB_G2D_ROTATE
    const unsigned front = !sinfo.fbindex;
    if (dbuf_en)
        memcpy(sinfo.screenfbp[sinfo.fbindex], sinfo.screenfbp[front],
               finfo.line_length * vinfo.yres);
    fbp = sinfo.screenfbp[dbuf_en ? sinfo.fbindex : front];
#endif
    sinfo.dbuf_en = dbuf_en;
    return 0;
}
#endif /* USE_SUNXIFB_DOUBLE_BUFFER */

/**********************
 *   STATIC FUNCTIONS
 **********************/

#endif
