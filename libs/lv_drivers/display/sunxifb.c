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

#if defined(LV_USE_SUNXIFB_G2D_FILL) || defined(LV_USE_SUNXIFB_G2D_BLIT) \
    || defined(LV_USE_SUNXIFB_G2D_BLEND) || defined(LV_USE_SUNXIFB_G2D_SCALE)
#define SUNXIFB_NEEDS_ION_DRAW_BUFFER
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

/* Half-open bounds in LVGL coordinates. Keep one union per physical page:
 * the previous frame's changes must reach the next back page as well. */
struct damage {
    uint32_t x1, y1, x2, y2;
};

struct sunxifb_info {
    char *screenfbp[2];
    uint32_t fbnum;
    uint32_t fbindex; /* Next back page, never the current scanout page. */
    volatile bool dbuf_en;
    bool cached, pan_unknown, pending;
    struct damage dirty[2];
#ifdef USE_SUNXIFB_G2D
#ifdef USE_SUNXIFB_G2D_ROTATE
    g2d_blt_flags_h rotated;
    char *rotatefbp;
    uintptr_t rotatefbp_phy;
#endif /* USE_SUNXIFB_G2D_ROTATE */
#endif /* USE_SUNXIFB_G2D */
};

static struct sunxifb_info sinfo;

static void damage_page(unsigned page, struct damage rect)
{
    struct damage *d = &sinfo.dirty[page];
    if (!d->x2) {
        *d = rect;
        return;
    }
    if (rect.x1 < d->x1) d->x1 = rect.x1;
    if (rect.y1 < d->y1) d->y1 = rect.y1;
    if (rect.x2 > d->x2) d->x2 = rect.x2;
    if (rect.y2 > d->y2) d->y2 = rect.y2;
}

static void copy_rows(unsigned page, const char *source, struct damage rect)
{
    const size_t x = rect.x1 * sizeof(lv_color_t);
    const size_t bytes = (rect.x2 - rect.x1) * sizeof(lv_color_t);
    for (uint32_t y = rect.y1; y < rect.y2; ++y)
        memcpy(sinfo.screenfbp[page] + y * finfo.line_length + x,
               source + y * fbp_line_length + x, bytes);
}

#ifdef USE_SUNXIFB_G2D_ROTATE
static bool init_shadow(void)
{
    const size_t size = (size_t)fbp_line_length * fbp_h;
    if (finfo.smem_start && sunxifb_g2d_init(vinfo.bits_per_pixel) && sunxifb_mem_init()) {
        sinfo.rotatefbp = sunxifb_mem_alloc(size, "sunxifb_rotate");
        if (sinfo.rotatefbp) {
            sinfo.rotatefbp_phy = (uintptr_t)sunxifb_mem_get_phyaddr(sinfo.rotatefbp);
            if (sinfo.rotatefbp_phy && sinfo.rotatefbp_phy != UINTPTR_MAX) {
                memset(sinfo.rotatefbp, 0, size);
                return true;
            }
            sinfo.rotatefbp_phy = 0;
            sunxifb_mem_free((void **)&sinfo.rotatefbp, "sunxifb_rotate");
        }
    }
    sunxifb_mem_deinit();
    sunxifb_g2d_deinit();
#ifdef SUNXIFB_NEEDS_ION_DRAW_BUFFER
    /* Optional LVGL acceleration hooks also require physical buffers. */
    return false;
#else
    fprintf(stderr, "G2D/ION unavailable, using CPU framebuffer copies\n");
    sinfo.rotatefbp = calloc(1, size);
    if (!sinfo.rotatefbp)
        perror("Cannot allocate CPU framebuffer shadow");
    return sinfo.rotatefbp != NULL;
#endif
}
#endif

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

#ifdef USE_SUNXIFB_G2D
#ifdef USE_SUNXIFB_G2D_ROTATE
        switch (rotated) {
        case LV_DISP_ROT_90:
        case LV_DISP_ROT_270:
            sinfo.rotated = rotated == LV_DISP_ROT_90 ? G2D_ROT_270 : G2D_ROT_90;
            fbp_w = vinfo.yres;
            fbp_h = vinfo.xres;
            break;
        case LV_DISP_ROT_180:
            sinfo.rotated = G2D_ROT_180;
            break;
        default:
            sinfo.rotated = G2D_ROT_0;
            break;
        }
        /* G2D treats the source as a packed image even on a padded LCD. */
        fbp_line_length = fbp_w * sizeof(lv_color_t);
        if (!init_shadow())
            return false;
        fbp = sinfo.rotatefbp;
        sinfo.dirty[!sinfo.fbindex] = (struct damage){0, 0, fbp_w, fbp_h};
#else
        if (!sunxifb_g2d_init(vinfo.bits_per_pixel) || !sunxifb_mem_init())
            return false;
#endif /* USE_SUNXIFB_G2D_ROTATE */
#endif /* USE_SUNXIFB_G2D */
        sinfo.dirty[sinfo.fbindex] = (struct damage){0, 0, fbp_w, fbp_h};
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
    if (sinfo.rotatefbp_phy)
        sunxifb_mem_free((void **) &sinfo.rotatefbp, "sunxifb_rotate");
    else
        free(sinfo.rotatefbp);
#endif /* USE_SUNXIFB_G2D_ROTATE */
    sunxifb_mem_deinit();
#endif /* USE_SUNXIFB_G2D */
    memset(&sinfo, 0, sizeof(sinfo));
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
    vinfo.yoffset = current.yoffset;
    sinfo.fbindex = !current.yoffset;
    sinfo.pan_unknown = false;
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

#ifdef USE_SUNXIFB_G2D_ROTATE
static void copy_shadow_cpu(unsigned page, struct damage rect)
{
    if (sinfo.rotated == G2D_ROT_0) {
        copy_rows(page, sinfo.rotatefbp, rect);
        return;
    }
    for (uint32_t y = rect.y1; y < rect.y2; ++y) {
        const lv_color_t *row = (const lv_color_t *)(sinfo.rotatefbp + y * fbp_line_length);
        for (uint32_t x = rect.x1; x < rect.x2; ++x) {
            uint32_t dx, dy;
            if (sinfo.rotated == G2D_ROT_90) {
                dx = fbp_h - 1 - y;
                dy = x;
            } else if (sinfo.rotated == G2D_ROT_270) {
                dx = y;
                dy = fbp_w - 1 - x;
            } else {
                dx = fbp_w - 1 - x;
                dy = fbp_h - 1 - y;
            }
            lv_color_t *out = (lv_color_t *)(sinfo.screenfbp[page] + dy * finfo.line_length);
            out[dx] = row[x];
        }
    }
}

static bool copy_shadow(unsigned page)
{
    struct damage rect = sinfo.dirty[page];
    if (sinfo.rotatefbp_phy) {
        /* Keep the vendor cache maintenance on complete allocations. Only
         * the DMA clip changes. Keep a single submission per LVGL frame. */
        if (!sync_page(page))
            return false;
        sunxifb_mem_flush_cache(sinfo.rotatefbp, (size_t)fbp_line_length * fbp_h);
        /* Expand tiny clips beyond the G2D minimum output width. Only use
         * identity clips on aligned surfaces; rotated copies stay full. */
        if (sinfo.rotated == G2D_ROT_0 && !(fbp_w % 8) && !(fbp_h % 2)) {
            rect.x1 &= ~7u;
            rect.x2 = (rect.x2 + 7) & ~7u;
            rect.y1 &= ~1u;
            rect.y2 = (rect.y2 + 1) & ~1u;
        } else {
            rect = (struct damage){0, 0, fbp_w, fbp_h};
        }
        const uint32_t width = rect.x2 - rect.x1, height = rect.y2 - rect.y1;
        const bool swapped = sinfo.rotated == G2D_ROT_90 || sinfo.rotated == G2D_ROT_270;
        if (sunxifb_g2d_blit_to_fb(sinfo.rotatefbp_phy, fbp_w, fbp_h,
            rect.x1, rect.y1, width, height,
            finfo.smem_start, finfo.line_length / sizeof(lv_color_t),
            vinfo.yres_virtual, rect.x1, page * vinfo.yres + rect.y1,
            swapped ? height : width, swapped ? width : height, sinfo.rotated) >= 0)
            return true;

        note_failure(&stats.blit_failures, "G2D framebuffer copy");
        /* A failed DMA may have damaged even pixels outside the clip. Keep
         * the whole page dirty until a complete repair has been synced. */
        sinfo.dirty[page] = (struct damage){0, 0, fbp_w, fbp_h};
    }
    copy_shadow_cpu(page, sinfo.dirty[page]);
    if (!sync_page(page))
        return false;
    ++stats.cpu_fallbacks;
    return true;
}
#endif

static bool present_frame(void)
{
    if (!resolve_front())
        return false;
    const unsigned page = sinfo.dbuf_en ? sinfo.fbindex : !sinfo.fbindex;
#ifdef USE_SUNXIFB_G2D_ROTATE
    if (!copy_shadow(page))
        return false;
    sinfo.dirty[page] = (struct damage){0};
#else
    if (!sync_page(page))
        return false;
#endif
    if (!sinfo.dbuf_en)
        return true;
    if (!flip_page(page))
        return false;
    ++stats.flips;
    return true;
}
#endif

static void flush_area(const lv_area_t *area, const lv_color_t *color_p)
{
    if (!fbp || !area || !color_p || area->x1 > area->x2 || area->y1 > area->y2
            || area->x2 < 0 || area->y2 < 0
            || area->x1 > (int32_t) fbp_w - 1
            || area->y1 > (int32_t) fbp_h - 1) {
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
    if (sinfo.fbnum > 1) {
        const struct damage rect = {act_x1, act_y1, act_x2 + 1, act_y2 + 1};
        sinfo.pending = true;
#ifdef USE_SUNXIFB_G2D_ROTATE
        damage_page(0, rect);
        damage_page(1, rect);
#else
        /* With no shadow the visible page is our reference. Reconcile the
         * back page only after any ambiguous pan has been resolved. */
        const unsigned page = sinfo.dbuf_en ? sinfo.fbindex : !sinfo.fbindex;
        target = sinfo.screenfbp[page];
        if (sinfo.dbuf_en && sinfo.dirty[page].x2) {
            const struct damage old = sinfo.dirty[page];
            /* Skip reconciliation if this tile already replaces it all. */
            if (rect.x1 > old.x1 || rect.y1 > old.y1 || rect.x2 < old.x2 || rect.y2 < old.y2)
                copy_rows(page, sinfo.screenfbp[!page], old);
            sinfo.dirty[page] = (struct damage){0};
        }
        damage_page(!page, rect);
#endif
    } else
#endif
        target += vinfo.yoffset * finfo.line_length + vinfo.xoffset * sizeof(lv_color_t);
    for (int32_t y = act_y1; y <= act_y2; ++y) {
        const size_t source = (y - area->y1) * source_stride + (act_x1 - area->x1);
        memcpy(target + y * fbp_line_length + act_x1 * sizeof(lv_color_t),
               color_p + source, row_bytes);
    }
}

void sunxifb_flush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p)
{
#if defined(USE_SUNXIFB_DOUBLE_BUFFER) && !defined(USE_SUNXIFB_G2D_ROTATE)
    if (!resolve_front()) {
        if (lv_disp_flush_is_last(drv))
            ++stats.dropped;
        lv_disp_flush_ready(drv);
        return;
    }
#endif
    flush_area(area, color_p);
#ifdef USE_SUNXIFB_DOUBLE_BUFFER
    /* A fully clipped final tile must still present earlier valid tiles. */
    if (sinfo.pending && lv_disp_flush_is_last(drv)) {
        sinfo.pending = false;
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
#ifdef SUNXIFB_NEEDS_ION_DRAW_BUFFER
    return sunxifb_mem_alloc(size, label);
#else
    return malloc(size);
#endif
}

void sunxifb_free(void **data, char *label) {
#ifdef SUNXIFB_NEEDS_ION_DRAW_BUFFER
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
    if (drv->draw_buf->flushing || sinfo.pending)
        return -2;
    if (sinfo.fbnum < 2 || !resolve_front())
        return -1;

    /* Keep the mapping and its cache policy. A mode change alone must never
     * flip to an unprepared page or invalidate pointers used by LVGL. */
#ifndef USE_SUNXIFB_G2D_ROTATE
    sinfo.dirty[!sinfo.fbindex] = (struct damage){0};
    sinfo.dirty[sinfo.fbindex] = (struct damage){0, 0, fbp_w, fbp_h};
#endif
    sinfo.dbuf_en = dbuf_en;
    return 0;
}
#endif /* USE_SUNXIFB_DOUBLE_BUFFER */

/**********************
 *   STATIC FUNCTIONS
 **********************/

#endif
