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
    SHORT_STRIDE, SHORT_PAGE, PACKED_24, RGB_565, MAP_FB, OPEN_G2D, OPEN_ION, ALLOC_ROTATION, GET_PHYSICAL
};
static struct {
    enum fault fault;
    bool injected, opened, cache, mapped, g2d, ion, allocated;
    unsigned syncs, blits, pans;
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
        if (fail_at(VARIABLE_INFO))
            return -1;
        *(struct fb_var_screeninfo *)arg = (struct fb_var_screeninfo){
            .xres = fail_at(NO_WIDTH) ? 0 : WIDTH, .yres = fail_at(NO_HEIGHT) ? 0 : HEIGHT,
            .xres_virtual = WIDTH, .yres_virtual = HEIGHT * 2,
            .bits_per_pixel = fail_at(PACKED_24) ? 24 : (fail_at(RGB_565) ? 16 : 32)
        };
        break;
    case FBIO_ENABLE_CACHE:
        board.cache = *(uintptr_t *)arg != 0;
        break;
    case FBIO_CACHE_SYNC:
        assert(board.mapped && board.cache && ((uintptr_t *)arg)[1] == sizeof(pages[0]));
        break;
    case FBIOPAN_DISPLAY:
        assert(board.blits == board.pans + 1);
        assert(((struct fb_var_screeninfo *)arg)->yoffset == (1 - board.pans % 2) * HEIGHT);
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
    assert(!sx && !sy && !dx && scw == WIDTH && sch == HEIGHT && angle == G2D_ROT_0);
    assert(dcw == WIDTH && dch == HEIGHT && dy == (1 - board.blits % 2) * HEIGHT);
    memcpy(pages[dy / HEIGHT], rotation, sizeof(rotation));
    ++board.blits;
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

int main(void)
{
    for (enum fault fault = OPEN_FB; fault <= GET_PHYSICAL; ++fault)
        run_case(fault);
    run_case(OK);
    run_case(MAP_FB); /* No stale mapping after a successful run. */
    run_case(OK);
    puts("Display driver failure cleanup and double-buffer flush passed");
    return 0;
}
