/* Run the board's actual framebuffer and G2D drivers with fake Linux/ION calls.
 * cc -std=c99 -Iinclude -Ilibs tests/display_driver.c -o /tmp/display_driver
 * Add -DTEST_DIRECT_FB to exercise double buffering without a shadow.
 */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define LV_CONF_INCLUDE_SIMPLE 1
#define USE_SUNXIFB_DOUBLE_BUFFER 1
#define USE_SUNXIFB_CACHE 1
#define USE_SUNXIFB_G2D 1
#ifndef TEST_DIRECT_FB
#define USE_SUNXIFB_G2D_ROTATE 1
#endif
#define CONF_G2D_VERSION_NEW 1
#include "lv_drivers/display/sunxifb.h"

static int fake_open(const char *, int);
static int fake_close(int);
static int fake_ioctl(int, unsigned long, void *);
static void *fake_mmap(void *, size_t, int, int, int, off_t);
static int fake_munmap(void *, size_t);
static void *count_copy(void *, const void *, size_t);
#ifndef TEST_DIRECT_FB
static void *fake_calloc(size_t, size_t);
#define calloc fake_calloc
#endif
#define open fake_open
#define close fake_close
#define ioctl(fd, command, arg) fake_ioctl(fd, command, (void *)(uintptr_t)(arg))
#define mmap fake_mmap
#define munmap fake_munmap
#define memcpy count_copy
#include "lv_drivers/display/sunxifb.c"
#undef memcpy
#include "lv_drivers/display/sunxig2d.c"
#undef calloc
#undef open
#undef close
#undef ioctl
#undef mmap
#undef munmap

/* A valid descriptor can be zero when the process starts without stdin. */
enum { FB_FD = 0, WIDTH = 320, HEIGHT = 240 };
static lv_color_t pages[2][HEIGHT][WIDTH], rotation[HEIGHT * WIDTH];
enum fault {
    OK, OPEN_FB, FIXED_INFO, VARIABLE_INFO, NO_WIDTH, NO_HEIGHT, NO_STRIDE,
    SHORT_STRIDE, SHORT_PAGE, BAD_XOFFSET, BAD_YOFFSET, PACKED_24, RGB_565,
    MAP_FB, OPEN_G2D, OPEN_ION, ALLOC_ROTATION, GET_PHYSICAL, NO_FB_PHYSICAL, ALLOC_SHADOW
};
static struct {
    enum fault fault;
    bool injected, opened, cache, mapped, g2d, ion, allocated;
    bool single, reject_cache, applied_on_error, unreadable, wrong_geometry, padded;
    int g2d_fd;
    unsigned last_pixels, dma_pixels, cpu_bytes;
    unsigned visible, syncs, blits, pans, pan_calls, cache_calls;
    unsigned fail_cache, fail_blit, fail_pan, fail_after_blit;
} board;

static unsigned active_width(void) { return WIDTH - (board.padded ? 16 : 0); }
static size_t active_bytes(void) { return active_width() * HEIGHT * sizeof(lv_color_t); }
static int fake_blit(const g2d_blt_h *blit);

static void *count_copy(void *dst, const void *src, size_t bytes)
{
    if ((uintptr_t)dst - (uintptr_t)pages < sizeof(pages))
        board.cpu_bytes += bytes;
    return memcpy(dst, src, bytes);
}

static bool fail_at(enum fault fault)
{
    if (fault != board.fault)
        return false;
    board.injected = true;
    errno = EIO;
    return true;
}

#ifndef TEST_DIRECT_FB
static void *fake_calloc(size_t count, size_t bytes)
{
    assert(!board.allocated && !board.ion && !board.g2d);
    assert(bytes * count == active_bytes());
    if (fail_at(ALLOC_SHADOW)) {
        errno = ENOMEM;
        return NULL;
    }
    return calloc(count, bytes);
}
#endif

static int fake_open(const char *path, int flags)
{
    if (!strcmp(path, "/dev/g2d")) {
        assert(!board.g2d && flags == O_RDWR);
        if (fail_at(OPEN_G2D))
            return -1;
        board.g2d = true;
        return board.g2d_fd = board.opened ? 1 : 0;
    }
    assert(!board.opened && strcmp(path, SUNXIFB_PATH) == 0 && flags == O_RDWR);
    if (fail_at(OPEN_FB))
        return -1;
    board.opened = true;
    return FB_FD;
}

static int fake_close(int fd)
{
    if (board.g2d && fd == board.g2d_fd) {
        board.g2d = false;
        return 0;
    }
    assert(board.opened && fd == FB_FD);
    board.opened = false;
    return 0;
}

static int fake_ioctl(int fd, unsigned long request, void *arg)
{
    if (request == G2D_CMD_BITBLT_H) {
        assert(board.g2d && fd == board.g2d_fd);
        return fake_blit(arg);
    }
    assert(board.opened && fd == FB_FD);
    switch (request) {
    case FBIOGET_FSCREENINFO: {
        if (fail_at(FIXED_INFO))
            return -1;
        struct fb_fix_screeninfo *fixed = arg;
        *fixed = (struct fb_fix_screeninfo){
            .smem_start = (uintptr_t)pages, .smem_len = sizeof(pages),
            .line_length = sizeof(pages[0][0])
        };
        if (fail_at(NO_STRIDE)) fixed->line_length = 0;
        if (fail_at(SHORT_STRIDE)) fixed->line_length--;
        if (fail_at(SHORT_PAGE)) fixed->smem_len = sizeof(pages[0]) - 1;
        if (fail_at(NO_FB_PHYSICAL) || board.fault == ALLOC_SHADOW) fixed->smem_start = 0;
        break;
    }
    case FBIOGET_VSCREENINFO:
        if (fail_at(VARIABLE_INFO) || board.unreadable)
            return -1;
        *(struct fb_var_screeninfo *)arg = (struct fb_var_screeninfo){
            .xres = fail_at(NO_WIDTH) ? 0 : active_width(), .yres = fail_at(NO_HEIGHT) ? 0 : HEIGHT,
            .xres_virtual = WIDTH, .yres_virtual = board.single ? HEIGHT : HEIGHT * 2,
            .xoffset = fail_at(BAD_XOFFSET) ? 1 : 0,
            .yoffset = fail_at(BAD_YOFFSET) ? 2 * HEIGHT :
                       board.wrong_geometry ? 1 : board.visible * HEIGHT,
            .bits_per_pixel = fail_at(PACKED_24) ? 24 : (fail_at(RGB_565) ? 16 : 32)
        };
        break;
    case FBIO_ENABLE_CACHE:
        if (board.reject_cache && *(uintptr_t *)arg) {
            errno = ENOTTY;
            return -1;
        }
        board.cache = *(uintptr_t *)arg != 0;
        break;
    case FBIO_CACHE_SYNC:
        assert(board.mapped && board.cache && ((uintptr_t *)arg)[1] == sizeof(pages[0]));
        assert(((uintptr_t *)arg)[0] == (uintptr_t)pages[board.visible ^ sunxifb_get_dbuf_en()]);
        ++board.cache_calls;
        if (board.fail_cache) {
            --board.fail_cache;
            errno = EIO;
            return -1;
        }
        break;
    case FBIOPAN_DISPLAY:
        assert(((struct fb_var_screeninfo *)arg)->yoffset == (1 - board.visible) * HEIGHT);
        ++board.pan_calls;
        if (board.fail_pan) {
            --board.fail_pan;
            if (board.applied_on_error)
                board.visible ^= 1;
            errno = EIO;
            return -1;
        }
        board.visible ^= 1;
        ++board.pans;
        break;
    default:
        assert(0 && "unexpected framebuffer ioctl");
    }
    return 0;
}

static void *fake_mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset)
{
    assert(!addr && !offset && board.opened && fd == FB_FD && !board.mapped);
    assert(size == sizeof(pages) && prot == (PROT_READ | PROT_WRITE) && flags == MAP_SHARED);
    if (fail_at(MAP_FB))
        return MAP_FAILED;
    board.mapped = true;
    return pages;
}

static int fake_munmap(void *addr, size_t size)
{
    assert(board.mapped && addr == pages && size == sizeof(pages));
    board.mapped = false;
    return 0;
}

bool sunxifb_mem_init(void)
{
    assert(board.g2d);
    board.ion = !fail_at(OPEN_ION);
    return board.ion;
}

void sunxifb_mem_deinit(void)
{
    assert(!board.allocated);
    board.ion = false;
}

void *sunxifb_mem_alloc(size_t size, char *label)
{
    (void)label;
    assert(board.ion && !board.allocated && size == active_bytes());
    if (fail_at(ALLOC_ROTATION))
        return NULL;
    board.allocated = true;
    return rotation;
}

void sunxifb_mem_free(void **data, char *label)
{
    (void)label;
    assert(board.ion && board.allocated && *data == rotation);
    board.allocated = false;
    *data = NULL;
}

void *sunxifb_mem_get_phyaddr(void *data)
{
    assert(board.allocated && data == rotation);
    return fail_at(GET_PHYSICAL) ? NULL : data;
}

void sunxifb_mem_flush_cache(void *data, size_t size)
{
    assert(board.allocated && data == rotation && size == active_bytes());
    ++board.syncs;
}

static int fake_blit(const g2d_blt_h *blit)
{
    assert(board.g2d && board.mapped && board.syncs == board.blits + 1);
    const g2d_image_enh *src = &blit->src_image_h, *dst = &blit->dst_image_h;
    const g2d_rect s = src->clip_rect, d = dst->clip_rect;
    const unsigned page = board.visible ^ sunxifb_get_dbuf_en();
    const unsigned width = active_width(), y0 = d.y - page * HEIGHT;
    const bool swap = blit->flag_h == G2D_ROT_90 || blit->flag_h == G2D_ROT_270;
    assert(src->use_phy_addr && src->laddr[0] == (uint32_t)(uintptr_t)rotation);
    assert(dst->use_phy_addr && dst->laddr[0] == (uint32_t)(uintptr_t)pages);
    assert(src->width == (swap ? HEIGHT : width) && src->height == (swap ? width : HEIGHT));
    assert(dst->width == WIDTH && dst->height == HEIGHT * 2);
    assert(src->format == G2D_FORMAT_ARGB8888 && dst->format == G2D_FORMAT_ARGB8888);
    assert(s.x >= 0 && s.y >= 0 && s.x + s.w <= src->width && s.y + s.h <= src->height);
    assert(d.x >= 0 && y0 < HEIGHT && d.x + d.w <= width && y0 + d.h <= HEIGHT);
    assert(s.x == d.x && (unsigned)s.y == y0 && d.w > 2 && d.h);
    assert(d.w == (swap ? s.h : s.w) && d.h == (swap ? s.w : s.h));
    if (blit->flag_h != G2D_ROT_0)
        assert(d.w == width && d.h == HEIGHT);
    board.last_pixels = d.w * d.h;
    board.dma_pixels += board.last_pixels;
    ++board.blits;
    if (board.fail_blit) {
        --board.fail_blit;
        /* Simulate a torn DMA transfer, including damage outside the dirty area. */
        for (int y = 0; y < HEIGHT / 2; ++y)
            memset(pages[page][y], 0xaa, width * sizeof(lv_color_t));
        board.fail_cache = board.fail_after_blit;
        errno = EIO;
        return -1;
    }
    for (unsigned y = y0; y < y0 + d.h; ++y)
        for (unsigned x = d.x; x < d.x + d.w; ++x) {
            unsigned index;
            switch (blit->flag_h) {
            case G2D_ROT_0: index = y * width + x; break;
            case G2D_ROT_90: index = (width - 1 - x) * HEIGHT + y; break;
            case G2D_ROT_180: index = width * HEIGHT - 1 - (y * width + x); break;
            case G2D_ROT_270: index = x * HEIGHT + HEIGHT - 1 - y; break;
            default: assert(0);
            }
            pages[page][y][x] = rotation[index];
        }
    return 0;
}

bool lv_disp_flush_is_last(lv_disp_drv_t *drv) { return drv->draw_buf->flushing_last; }

void lv_disp_flush_ready(lv_disp_drv_t *drv)
{
    assert(drv->draw_buf->flushing);
    drv->draw_buf->flushing = drv->draw_buf->flushing_last = 0;
}

static void check_frames(void)
{
    uint32_t width, height;
    sunxifb_get_sizes(&width, &height);
    assert(width == WIDTH && height == HEIGHT && sunxifb_get_dbuf_en());
    lv_disp_draw_buf_t draw = {0};
    lv_disp_drv_t driver = {.draw_buf = &draw};
    const lv_area_t first = {0, 0, 0, 0};
    const lv_area_t last = {WIDTH - 1, HEIGHT - 1, WIDTH - 1, HEIGHT - 1};
    for (unsigned frame = 0; frame < 2; ++frame) {
        lv_color_t pixel = {.full = 0xffaabb11u + frame};
        draw.flushing = 1;
        sunxifb_flush(&driver, &first, &pixel);
        assert(!draw.flushing && board.blits == (board.allocated ? frame : 0) && board.pans == frame);
        draw.flushing = draw.flushing_last = 1;
        sunxifb_flush(&driver, &last, &pixel);
        assert(!draw.flushing && board.pans == frame + 1);
        assert(pages[1 - frame][0][0].full == pixel.full);
        assert(pages[1 - frame][HEIGHT - 1][WIDTH - 1].full == pixel.full);
    }
}

static void run_case(enum fault fault)
{
    memset(&board, 0, sizeof(board));
    board.fault = fault;
    board.injected = false;
    board.syncs = board.blits = board.pans = 0;
    bool initialized = sunxifb_init(LV_DISP_ROT_NONE);
    bool cpu = false;
#ifndef TEST_DIRECT_FB
    cpu = fault >= OPEN_G2D && fault <= NO_FB_PHYSICAL;
#endif
    assert(board.injected == (fault != OK) && initialized == (fault == OK || cpu));
    if (initialized) {
        if (cpu)
            assert(!board.g2d && !board.ion && !board.allocated);
        check_frames();
        assert(sunxifb_get_stats().cpu_fallbacks == (cpu ? 2u : 0u));
    }
    sunxifb_exit();
    assert(!board.opened && !board.cache && !board.mapped);
    assert(!board.g2d && !board.ion && !board.allocated);
    sunxifb_exit(); /* Repeated cleanup must not close or unmap stale resources. */
}

static void update_pixel(int x, uint32_t color)
{
    lv_disp_draw_buf_t buf = {.flushing = 1, .flushing_last = 1};
    lv_disp_drv_t driver = {.draw_buf = &buf};
    lv_area_t area = {x, 1, x, 1};
    lv_color_t pixel = {.full = color};
    sunxifb_flush(&driver, &area, &pixel);
    assert(!buf.flushing && !buf.flushing_last);
}

static void clipped_updates(void)
{
    memset(&board, 0, sizeof(board));
    assert(sunxifb_init(LV_DISP_ROT_NONE));
    lv_disp_draw_buf_t buf = {.flushing = 1};
    lv_disp_drv_t driver = {.draw_buf = &buf};
    lv_color_t pixels[12];
    for (unsigned i = 0; i < 12; ++i)
        pixels[i].full = 100 + i;
    const lv_area_t first = {-1, -1, 2, 1}, last = {WIDTH - 2, HEIGHT - 2, WIDTH + 1, HEIGHT};
    sunxifb_flush(&driver, &first, pixels);
    assert(!buf.flushing && !board.pans);
    buf.flushing = buf.flushing_last = 1;
    sunxifb_flush(&driver, &last, pixels);
    assert(!buf.flushing && board.pans == 1);
    assert(pages[1][0][0].full == 105 && pages[1][1][2].full == 111);
    assert(pages[1][HEIGHT - 2][WIDTH - 2].full == 100);
    assert(pages[1][HEIGHT - 1][WIDTH - 1].full == 105);
    const lv_area_t outside = {-4, -4, -1, -2};
    buf.flushing = 1;
    pixels[5].full = 500;
    sunxifb_flush(&driver, &first, pixels);
    assert(sunxifb_set_dbuf_en(&driver, false) == -2);
    buf.flushing = buf.flushing_last = 1;
    sunxifb_flush(&driver, &outside, pixels);
    assert(!buf.flushing && board.pans == 2 && pages[0][0][0].full == 500);
    buf.flushing = buf.flushing_last = 1;
    sunxifb_flush(&driver, &outside, pixels);
    assert(!buf.flushing && board.pans == 2);
    buf.flushing = 1;
    sunxifb_flush(&driver, &first, pixels);
    sunxifb_exit();
    assert(!sunxifb_get_dbuf_en());
    buf.flushing = buf.flushing_last = 1;
    sunxifb_flush(&driver, &outside, pixels);
    assert(!buf.flushing && board.pans == 2);
    puts("PASS clipped dirty rectangles preserve source stride");
}

#ifndef TEST_DIRECT_FB
static void transfer_failures(void)
{
    memset(&board, 0, sizeof(board));
    board.visible = 1;
    assert(sunxifb_init(LV_DISP_ROT_NONE));
    update_pixel(0, 0x12345678);
    assert(board.visible == 0 && board.pans == 1);
    board.fail_blit = 1;
    update_pixel(1, 0x23456789);
    assert(board.visible == 1 && board.pans == 2);
    assert(!memcmp(pages[1], rotation, sizeof(rotation)));
    assert(sunxifb_get_stats().cpu_fallbacks == 1 && sunxifb_get_stats().blit_failures == 1);

    board.fail_cache = 2;
    update_pixel(2, 0x3456789a);
    assert(board.blits == 2 && board.pans == 2 && pages[1][1][2].full == 0);
    board.fail_cache = 1; /* The bounded retry succeeds. */
    update_pixel(3, 0x456789ab);
    assert(board.blits == 3 && board.pans == 3 && !memcmp(pages[0], rotation, sizeof(rotation)));

    board.fail_blit = 1;
    board.fail_after_blit = 2; /* Do not flip an unsynchronized CPU fallback. */
    update_pixel(4, 0x56789abc);
    assert(board.last_pixels == 16); /* Damage outside this DMA clip must also be repaired. */
    assert(board.visible == 0 && board.pans == 3 && pages[0][1][4].full == 0);
    update_pixel(5, 0x6789abcd);
    assert(board.last_pixels == WIDTH * HEIGHT);
    assert(board.visible == 1 && !memcmp(pages[1], rotation, sizeof(rotation)));
    const sunxifb_stats_t summary = sunxifb_get_stats();
    assert(summary.flips == 4 && summary.dropped == 2 && summary.cache_failures == 5);
    assert(summary.blit_failures == 2 && summary.cpu_fallbacks == 1);
    sunxifb_exit();
    puts("PASS torn G2D copy, coherent CPU fallback and failed cache sync recovery");
}

static void pan_failures(void)
{
    memset(&board, 0, sizeof(board));
    assert(sunxifb_init(LV_DISP_ROT_NONE));
    update_pixel(0, 11);
    board.fail_pan = 2;
    update_pixel(1, 22);
    assert(board.visible == 1 && board.pan_calls == 3 && board.pans == 1);
    assert(pages[1][1][1].full == 0);
    board.fail_pan = 1;
    update_pixel(2, 33);
    assert(board.visible == 0 && board.pan_calls == 5 && !memcmp(pages[0], rotation, sizeof(rotation)));

    board.fail_pan = 1;
    board.applied_on_error = true;
    update_pixel(3, 44);
    assert(board.visible == 1 && board.pan_calls == 6 && sunxifb_get_stats().flips == 3);
    board.fail_pan = 1;
    board.unreadable = true;
    update_pixel(4, 55);
    assert(board.visible == 0 && board.pan_calls == 7);
    const unsigned before = board.blits;
    update_pixel(5, 66);
    board.unreadable = false;
    board.wrong_geometry = true;
    update_pixel(6, 77);
    assert(board.blits == before && board.pan_calls == 7 && pages[0][1][5].full == 0);
    board.wrong_geometry = false;
    update_pixel(7, 88);
    assert(board.visible == 1 && board.pan_calls == 8 && !memcmp(pages[1], rotation, sizeof(rotation)));
    assert(sunxifb_get_stats().pan_failures == 5 && sunxifb_get_stats().dropped == 4);
    sunxifb_exit();
    puts("PASS pan retry, ambiguous front page, invalid readback and recovery");
}
#endif

static void buffer_modes(void)
{
    memset(&board, 0, sizeof(board));
    board.single = true;
    assert(sunxifb_init(LV_DISP_ROT_NONE));
    assert(!board.cache && !board.g2d && !sunxifb_get_dbuf_en());
    update_pixel(0, 123);
    assert(!board.pans && pages[0][1][0].full == 123);
    sunxifb_exit();

    memset(&board, 0, sizeof(board));
    board.reject_cache = true;
    assert(sunxifb_init(LV_DISP_ROT_NONE));
    lv_disp_draw_buf_t buf = {.flushing = 1};
    lv_disp_drv_t driver = {.draw_buf = &buf};
    assert(sunxifb_set_dbuf_en(&driver, false) == -2);
    buf.flushing = 0;
    assert(sunxifb_set_dbuf_en(&driver, false) == 0);
    update_pixel(0, 42);
    assert(!board.pans && pages[0][1][0].full == 42);
    assert(sunxifb_set_dbuf_en(&driver, true) == 0 && !board.pans);
    update_pixel(1, 43);
    assert(board.pans == 1 && board.cache_calls == 0);
    assert(pages[1][1][0].full == 42 && pages[1][1][1].full == 43);
    sunxifb_exit();

#ifndef TEST_DIRECT_FB
    memset(&board, 0, sizeof(board));
    assert(sunxifb_init(LV_DISP_ROT_180));
    board.fail_blit = 1;
    update_pixel(0, 1234);
    assert(board.pans == 1 && sunxifb_get_stats().cpu_fallbacks == 1);
    assert(pages[1][HEIGHT - 2][WIDTH - 1].full == 1234);
    update_pixel(1, 4321);
    assert(board.pans == 2 && pages[0][HEIGHT - 2][WIDTH - 1].full == 1234);
    sunxifb_exit();
#endif
    puts("PASS direct page, cache unavailable and live mode change");
}

static lv_color_t expected[HEIGHT][WIDTH], old_front[HEIGHT][WIDTH];

static void damage_history(bool cpu, bool padded)
{
    memset(&board, 0, sizeof(board));
    board.padded = padded;
    board.visible = 1;
    if (cpu)
        board.fault = OPEN_ION;
    unsigned width = active_width();
    memset(pages, 0x66, sizeof(pages));
    memset(expected, 0x66, sizeof(expected));
    for (int y = 0; y < HEIGHT; ++y)
        memset(expected[y], 0, width * sizeof(lv_color_t));
    memcpy(pages[board.visible], expected, sizeof(expected));
    assert(sunxifb_init(LV_DISP_ROT_NONE));
    lv_disp_draw_buf_t draw = {0};
    lv_disp_drv_t driver = {.draw_buf = &draw};
    for (unsigned frame = 0; frame < 64; ++frame) {
        if (frame == 24 || frame == 29)
            assert(sunxifb_set_dbuf_en(&driver, frame == 29) == 0);
        const unsigned front = board.visible;
        memcpy(old_front, pages[front], sizeof(old_front));
        const unsigned dma_before = board.dma_pixels, cpu_before = board.cpu_bytes;
        const unsigned tiles = frame >= 18 && frame % 5 == 0 ? 2 : 1;
        for (unsigned tile = 0; tile < tiles; ++tile) {
            unsigned x = frame < 18 ? 24 : (frame * 23 + tile * 61) % (width - 7);
            unsigned y = frame < 18 ? 42 : (frame * 29 + tile * 37) % (HEIGHT - 7);
            if (frame == 63) { x = width - 8; y = HEIGHT - 8; }
            const lv_area_t area = {x, y, x + 7, y + 7};
            lv_color_t pixels[8][8];
            for (unsigned j = 0; j < 8; ++j)
                for (unsigned i = 0; i < 8; ++i)
                    expected[y + j][x + i].full = pixels[j][i].full =
                        0xff000000 + frame * 128 + tile * 64 + j * 8 + i;
            draw.flushing = 1;
            draw.flushing_last = tile + 1 == tiles;
            sunxifb_flush(&driver, &area, pixels[0]);
            assert(!draw.flushing && !draw.flushing_last);
            if (tile + 1 != tiles)
                assert(board.visible == front);
        }
        assert(board.visible == (front ^ sunxifb_get_dbuf_en()));
        assert(!memcmp(pages[board.visible], expected, sizeof(expected)));
        if (sunxifb_get_dbuf_en())
            assert(!memcmp(pages[front], old_front, sizeof(old_front)));
        if (frame >= 2 && frame < 18) {
            /* Count the actual G2D clip or CPU bytes written to the LCD. */
#ifdef TEST_DIRECT_FB
            assert(board.dma_pixels == dma_before);
            assert(board.cpu_bytes - cpu_before == 64 * sizeof(lv_color_t));
#else
            assert(board.dma_pixels - dma_before == (cpu ? 0u : 64u));
            assert(board.cpu_bytes - cpu_before == (cpu ? 64 * sizeof(lv_color_t) : 0));
#endif
        }
    }
    assert(board.pans == 59 && board.cache_calls == 64);
    assert(sunxifb_get_stats().cpu_fallbacks == (cpu ? 64u : 0u));
    assert(sunxifb_get_stats().dropped == 0);
    sunxifb_exit();
    printf("PASS %ux%u, 64 frames, 16 steady 8x8 updates, DMA pixels=%u, LCD memcpy bytes=%u\n",
           width, HEIGHT, board.dma_pixels, board.cpu_bytes);
}

#ifndef TEST_DIRECT_FB
static void rotated_copies(unsigned angle, bool cpu)
{
    memset(&board, 0, sizeof(board));
    board.padded = true;
    if (cpu)
        board.fault = GET_PHYSICAL;
    const unsigned width = active_width();
    memset(pages, 0x66, sizeof(pages));
    memset(expected, 0x66, sizeof(expected));
    for (int y = 0; y < HEIGHT; ++y)
        memset(expected[y], 0, width * sizeof(lv_color_t));
    assert(sunxifb_init(angle));
    uint32_t sw, sh;
    sunxifb_get_sizes(&sw, &sh);
    assert(sw == (angle == LV_DISP_ROT_180 ? width : HEIGHT));
    assert(sh == (angle == LV_DISP_ROT_180 ? HEIGHT : width));
    for (unsigned f = 0; f < 6; ++f) {
        const unsigned x = f ? sw - f : 0;
        if (!cpu && f == 2)
            board.fail_blit = 1;
        update_pixel(x, 100 + f);
        if (angle == LV_DISP_ROT_90)
            expected[HEIGHT - 1 - x][1].full = 100 + f;
        else if (angle == LV_DISP_ROT_270)
            expected[x][width - 2].full = 100 + f;
        else
            expected[HEIGHT - 2][width - 1 - x].full = 100 + f;
        assert(!memcmp(pages[board.visible], expected, sizeof(expected)));
    }
    assert(board.pans == 6 && sunxifb_get_stats().cpu_fallbacks == (cpu ? 6u : 1u));
    sunxifb_exit();
}
#else
static void direct_failures(void)
{
    memset(&board, 0, sizeof(board));
    memset(pages, 0, sizeof(pages));
    assert(sunxifb_init(LV_DISP_ROT_NONE));
    update_pixel(0, 1);
    board.fail_pan = 1;
    board.applied_on_error = board.unreadable = true;
    update_pixel(1, 2);
    assert(board.visible == 0 && sunxifb_get_stats().dropped == 1);
    board.unreadable = false;
    update_pixel(2, 3);
    board.fail_cache = 2;
    update_pixel(3, 4);
    assert(board.visible == 1 && pages[1][1][3].full == 0);
    update_pixel(4, 5);
    for (unsigned x = 0; x < 5; ++x)
        assert(pages[board.visible][1][x].full == x + 1);
    sunxifb_exit();
    puts("PASS direct dirty-page recovery after uncertain pan and failed sync");
}
#endif

int main(void)
{
    assert(sunxifb_g2d_init(32) && board.g2d_fd == 0 && sunxifb_g2d_init(32));
    sunxifb_g2d_deinit();
    assert(!board.g2d);
#ifdef TEST_DIRECT_FB
    const enum fault last_fault = OPEN_ION;
#else
    const enum fault last_fault = ALLOC_SHADOW;
#endif
    for (enum fault fault = OPEN_FB; fault <= last_fault; ++fault)
        run_case(fault);
    run_case(OK);
    run_case(MAP_FB); /* No stale mapping after a successful run. */
    run_case(OK);
    clipped_updates();
    damage_history(false, false);
    damage_history(false, true);
#ifndef TEST_DIRECT_FB
    damage_history(true, true);
    const unsigned angles[] = {LV_DISP_ROT_90, LV_DISP_ROT_180, LV_DISP_ROT_270};
    for (unsigned i = 0; i < 3; ++i) {
        rotated_copies(angles[i], false);
        rotated_copies(angles[i], true);
    }
    puts("PASS padded 90/180/270 degree G2D, CPU fallback and CPU-only rotation");
    transfer_failures();
    pan_failures();
#else
    direct_failures();
#endif
    buffer_modes();
    puts("Display driver failure cleanup and double-buffer flush passed");
    return 0;
}
