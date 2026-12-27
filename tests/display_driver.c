/* Run the board's actual display driver with memory-backed Linux and G2D/ION calls.
 * cc -std=c99 -Iinclude -Ilibs tests/display_driver.c -o /tmp/display_driver
 */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define LV_CONF_INCLUDE_SIMPLE 1
#define USE_SUNXIFB_DOUBLE_BUFFER 1
#define USE_SUNXIFB_CACHE 1
#define USE_SUNXIFB_G2D 1
#define USE_SUNXIFB_G2D_ROTATE 1
#define CONF_G2D_VERSION_NEW 1
#include "lv_drivers/display/sunxifb.h"

static int fake_open(const char *, int);
static int fake_close(int);
static int fake_ioctl(int, unsigned long, void *);
static void *fake_mmap(void *, size_t, int, int, int, off_t);
static int fake_munmap(void *, size_t);
#define open fake_open
#define close fake_close
#define ioctl fake_ioctl
#define mmap fake_mmap
#define munmap fake_munmap
#include "lv_drivers/display/sunxifb.c"
#undef open
#undef close
#undef ioctl
#undef mmap
#undef munmap

/* A valid descriptor can be zero when the process starts without stdin. */
enum { FB_FD = 0, WIDTH = 320, HEIGHT = 240 };
static lv_color_t pages[2][HEIGHT][WIDTH], rotation[HEIGHT][WIDTH];
enum fault {
    OK, OPEN_FB, FIXED_INFO, VARIABLE_INFO, NO_WIDTH, NO_HEIGHT, NO_STRIDE,
    SHORT_STRIDE, SHORT_PAGE, BAD_XOFFSET, BAD_YOFFSET, PACKED_24, RGB_565,
    MAP_FB, OPEN_G2D, OPEN_ION, ALLOC_ROTATION, GET_PHYSICAL
};
static struct {
    enum fault fault;
    bool injected, opened, cache, mapped, g2d, ion, allocated;
    bool single, reject_cache, applied_on_error, unreadable, wrong_geometry;
    unsigned visible, syncs, blits, pans, pan_calls, cache_calls;
    unsigned fail_cache, fail_blit, fail_pan, fail_after_blit;
} board;

static bool fail_at(enum fault fault)
{
    if (fault != board.fault)
        return false;
    board.injected = true;
    errno = EIO;
    return true;
}

static int fake_open(const char *path, int flags)
{
    assert(!board.opened && strcmp(path, SUNXIFB_PATH) == 0 && flags == O_RDWR);
    if (fail_at(OPEN_FB))
        return -1;
    board.opened = true;
    return FB_FD;
}

static int fake_close(int fd)
{
    assert(board.opened && fd == FB_FD);
    board.opened = false;
    return 0;
}

static int fake_ioctl(int fd, unsigned long request, void *arg)
{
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
        break;
    }
    case FBIOGET_VSCREENINFO:
        if (fail_at(VARIABLE_INFO) || board.unreadable)
            return -1;
        *(struct fb_var_screeninfo *)arg = (struct fb_var_screeninfo){
            .xres = fail_at(NO_WIDTH) ? 0 : WIDTH, .yres = fail_at(NO_HEIGHT) ? 0 : HEIGHT,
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

bool sunxifb_g2d_init(uint32_t depth)
{
    assert(board.mapped && depth == 32);
    board.g2d = !fail_at(OPEN_G2D);
    return board.g2d;
}

void sunxifb_g2d_deinit(void) { board.g2d = false; }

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
    assert(board.ion && !board.allocated && size == sizeof(rotation));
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
    assert(board.allocated && data == rotation && size == sizeof(rotation));
    ++board.syncs;
}

int sunxifb_g2d_blit_to_fb(uintptr_t src, uint32_t sw, uint32_t sh,
        uint32_t sx, uint32_t sy, uint32_t scw, uint32_t sch,
        uintptr_t dst, uint32_t dw, uint32_t dh, uint32_t dx, uint32_t dy,
        uint32_t dcw, uint32_t dch, g2d_blt_flags_h angle)
{
    assert(board.g2d && board.mapped && board.syncs == board.blits + 1);
    assert(src == (uintptr_t)rotation && sw == WIDTH && sh == HEIGHT);
    assert(dst == (uintptr_t)pages && dw == WIDTH && dh == HEIGHT * 2);
    assert(!sx && !sy && !dx && scw == WIDTH && sch == HEIGHT);
    assert(dcw == WIDTH && dch == HEIGHT && dy == (board.visible ^ sunxifb_get_dbuf_en()) * HEIGHT);
    ++board.blits;
    if (board.fail_blit) {
        --board.fail_blit;
        /* Simulate a torn DMA transfer, including damage outside the dirty area. */
        memset(pages[dy / HEIGHT], 0xaa, sizeof(rotation) / 2);
        board.fail_cache = board.fail_after_blit;
        errno = EIO;
        return -1;
    }
    if (angle == G2D_ROT_0)
        memcpy(pages[dy / HEIGHT], rotation, sizeof(rotation));
    else {
        assert(angle == G2D_ROT_180);
        for (int y = 0; y < HEIGHT; ++y)
            for (int x = 0; x < WIDTH; ++x)
                pages[dy / HEIGHT][HEIGHT - y - 1][WIDTH - x - 1] = rotation[y][x];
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
        assert(!draw.flushing && board.blits == frame && board.pans == frame);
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
    assert(board.injected == (fault != OK) && initialized == (fault == OK));
    if (initialized)
        check_frames();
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
    sunxifb_exit();
    puts("PASS clipped dirty rectangles preserve source stride");
}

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
    assert(board.visible == 0 && board.pans == 3 && pages[0][1][4].full == 0);
    update_pixel(5, 0x6789abcd);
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
    assert(board.pans == 1 && board.cache_calls == 0 && !memcmp(pages[1], rotation, sizeof(rotation)));
    sunxifb_exit();

    memset(&board, 0, sizeof(board));
    assert(sunxifb_init(LV_DISP_ROT_180));
    board.fail_blit = 1;
    update_pixel(0, 1234);
    assert(board.pans == 0 && sunxifb_get_stats().dropped == 1);
    update_pixel(1, 4321);
    assert(board.pans == 1 && pages[1][HEIGHT - 2][WIDTH - 1].full == 1234);
    sunxifb_exit();
    puts("PASS direct page, cache unavailable, live mode change and rotation failure");
}

int main(void)
{
    for (enum fault fault = OPEN_FB; fault <= GET_PHYSICAL; ++fault)
        run_case(fault);
    run_case(OK);
    run_case(MAP_FB); /* No stale mapping after a successful run. */
    run_case(OK);
    clipped_updates();
    transfer_failures();
    pan_failures();
    buffer_modes();
    puts("Display driver failure cleanup and double-buffer flush passed");
    return 0;
}
