// Drive the public panel API with the same single-step encoder events as the
// gallery. Set THERMAL_PANEL_SCREENSHOTS to an existing directory to save PPMs.
#include "thermalPanel.h"
#include <algorithm>
#include <cassert>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

using namespace thermal;
static Map current, reference;
static lv_color_t screen[240][320];
static lv_disp_t *display;

static void initDisplay()
{
    lv_init();
    static lv_color_t pixels[320 * 40];
    static lv_disp_draw_buf_t draw;
    static lv_disp_drv_t driver;
    lv_disp_draw_buf_init(&draw, pixels, nullptr, 320 * 40);
    lv_disp_drv_init(&driver);
    driver.hor_res = 320;
    driver.ver_res = 240;
    driver.draw_buf = &draw;
    driver.flush_cb = [](lv_disp_drv_t *d, const lv_area_t *area, lv_color_t *data) {
        assert(area->x1 >= 0 && area->x2 < 320 && area->y1 >= 0 && area->y2 < 240);
        const int width = area->x2 - area->x1 + 1;
        for (int y = area->y1; y <= area->y2; ++y, data += width)
            std::copy_n(data, width, screen[y] + area->x1);
        lv_disp_flush_ready(d);
    };
    display = lv_disp_drv_register(&driver);
    assert(display);
}

static bool inspect(lv_obj_t *obj, const char *text = nullptr)
{
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN))
        return false;
    if (lv_obj_check_type(obj, &lv_label_class))
    {
        lv_area_t a{}, parent{};
        lv_obj_get_coords(obj, &a);
        lv_obj_get_coords(lv_obj_get_parent(obj), &parent);
        assert(a.x1 >= parent.x1 && a.x2 <= parent.x2 && a.y1 >= parent.y1 && a.y2 <= parent.y2);
        return text && !std::strcmp(lv_label_get_text(obj), text);
    }
    bool found = false;
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(obj); ++i)
        found |= inspect(lv_obj_get_child(obj, i), text);
    return found;
}

static void render(const char *name = nullptr)
{
    lv_refr_now(display);
    inspect(lv_scr_act());
    const char *dir = std::getenv("THERMAL_PANEL_SCREENSHOTS");
    if (!dir || !name)
        return;
    FILE *file = std::fopen((std::string(dir) + "/" + name + ".ppm").c_str(), "wb");
    assert(file);
    std::fprintf(file, "P6\n320 240\n255\n");
    for (const auto &line : screen)
        for (const auto &p : line)
        {
            const unsigned char rgb[] = {p.ch.red, p.ch.green, p.ch.blue};
            assert(std::fwrite(rgb, 1, sizeof(rgb), file) == sizeof(rgb));
        }
    assert(std::fclose(file) == 0);
}

static void turn(int n)
{
    for (int i = 0; i < std::abs(n); ++i)
        assert(panelInput(n > 0 ? 1 : -1, false, false) == Action::None);
}

static void press(Action expected = Action::None)
{
    assert(panelInput(0, true, false) == expected);
}

static void back(Action expected = Action::None)
{
    assert(panelInput(0, false, true) == expected);
}

static void checkRegion(int x, int y, int w, int h)
{
    const Rect r = panelRegion();
    assert(r.x == x && r.y == y && r.w == w && r.h == h);
}

static void sampleBoard()
{
    // A synthetic sensor plane with a warm IC and power components.
    for (int y = 0; y < Height; ++y)
        for (int x = 0; x < Width; ++x)
        {
            const int dx = x - 86, dy = y - 56;
            const bool board = x > 7 && x < 152 && y > 6 && y < 113;
            double value = 20.0 + 0.25 * std::sin(x * 0.7 + y);
            if (board)
            {
                value += 3 + 16 * std::exp(-(dx * dx + dy * dy) / 1800.0);
                if (x >= 54 && x <= 104 && y >= 35 && y <= 84)
                    value += 9 + 17 * std::exp(-(dx * dx + dy * dy) / 240.0);
                else if ((x >= 48 && x <= 110 && y >= 38 && y <= 81 && y % 4 < 2) ||
                         (y >= 29 && y <= 90 && x >= 57 && x <= 101 && x % 4 < 2))
                    value += 6;
                if (x > 15 && x < 38 && y > 22 && y < 95 && y % 25 < 18)
                    value += 8 + y / 9;
                if (x > 122 && x < 138 && y > 18 && y < 102 && y % 18 < 10)
                    value += 10;
                if (y % 6 == 0 && (y < 18 || y > 97))
                    value += 2;
            }
            const int index = y * Width + x;
            current.values[index] = float(value);
            const int distance = std::max({0, 64 - x, x - 95, 48 - y, y - 71});
            const double rise = 7.5 * std::max(0.0, 1.0 - distance / 24.0);
            const double fall = 3.0 * std::max(0.0, std::min(1.0, (x - 95) / 24.0));
            reference.values[index] = float(value - rise + fall);
        }
}

static void actions()
{
    sampleBoard();
    panelOpen(lv_scr_act(), current, 218, {}, nullptr, -1);
    checkRegion(64, 48, 32, 24);
    render("raw");
    assert(!panelComparing() && inspect(lv_scr_act(), "No reference"));
    assert(screen[81][73].ch.red > 220 && screen[80][73].ch.red < 50);
    turn(-2);
    press(Action::Export);
    turn(-1);
    press(Action::SetReference);
    panelOpen(lv_scr_act(), current, 218, panelRegion(), &current, 218);
    render("reference");
    assert(inspect(lv_scr_act(), "This photo") && !panelComparing());
    turn(4); // Current reference cannot be set again or compared with itself.
    press(Action::Export);
    turn(1);
    press(Action::ClearReference);

    panelOpen(lv_scr_act(), current, 218, panelRegion(), &reference, 173);
    turn(5);
    press();
    render("confirm");
    assert(!panelComparing() && inspect(lv_scr_act(), "Same view as #00173?"));
    // Equal temperatures share a color even when the two image ranges differ.
    assert(screen[50][30].full == screen[50][186].full);
    assert(screen[74][66].ch.red > 220 && screen[74][222].ch.red > 220);
    assert(screen[82][83].full != screen[82][239].full);
    back();
    assert(!panelComparing());
    press();
    turn(1);
    assert(!panelComparing());
    back();
    press();
    press();
    render("compare");
    assert(panelComparing() && inspect(lv_scr_act(), "+7.5°C"));
    turn(1);
    press(Action::Export);
    assert(panelComparing());
    turn(3);
    press();
    turn(55);
    checkRegion(119, 48, 32, 24);
    render("move");
    assert(panelComparing() && inspect(lv_scr_act(), "-3.0°C"));
    back();
    render();
    checkRegion(64, 48, 32, 24);
    assert(inspect(lv_scr_act(), "+7.5°C"));
    turn(5);
    press();
    assert(!panelComparing());
    press();
    press();
    assert(panelComparing());
    back(Action::Close);
    panelClose();
    assert(!panelComparing() && lv_obj_get_child_cnt(lv_scr_act()) == 0);
    puts("PASS set/clear, export, view confirmation, matched-region deltas and undo");
}

static void encoder()
{
    panelOpen(lv_scr_act(), current, 218, {}, &reference, 173);
    press();
    assert(panelInput(INT_MIN, false, false) == Action::None);
    checkRegion(56, 48, 32, 24);
    assert(panelInput(INT_MAX, false, false) == Action::None);
    checkRegion(64, 48, 32, 24);
    assert(panelInput(6, false, false) == Action::None);
    press();
    assert(panelInput(INT_MAX, false, false) == Action::None); // Browse one item.
    press();
    assert(panelInput(-3, false, false) == Action::None);
    press();
    checkRegion(70, 45, 32, 24);
    turn(1);
    press();
    for (int i = 0; i < 24; ++i)
        panelInput(INT_MAX, false, false);
    checkRegion(70, 45, 90, 24);
    assert(panelInput(INT_MIN, true, true) == Action::None); // Back cancels first.
    checkRegion(70, 45, 32, 24);
    turn(3);
    press();
    press();
    assert(panelComparing());
    panelOpen(lv_scr_act(), current, 219, panelRegion(), &reference, 173);
    checkRegion(70, 45, 32, 24);
    assert(!panelComparing());
    panelClose();
    puts("PASS bounded encoder pulses, overflow extremes, ROI carry and comparison reset");
}

static void zones()
{
    sampleBoard();
    panelOpen(lv_scr_act(), current, 218, {}, nullptr, -1);
    turn(-1);
    render("zones");
    assert(inspect(lv_scr_act(), "A   AVG") && inspect(lv_scr_act(), "C   AVG"));
    press();
    assert(panelInput(INT_MIN, false, false) == Action::None); // Wrap to C.
    checkRegion(112, 48, 32, 24);
    back();
    checkRegion(64, 48, 32, 24);
    press();
    assert(panelInput(INT_MAX, false, false) == Action::None); // One zone only.
    checkRegion(16, 48, 32, 24);
    press();
    turn(1);
    press();
    turn(-8);
    press();
    checkRegion(8, 48, 32, 24);
    turn(-1);
    press();
    turn(1);
    press();
    turn(1);
    press();
    turn(7);
    press();
    turn(2);
    press();
    turn(-8);
    press();
    checkRegion(119, 48, 24, 24);
    turn(2);
    press(Action::SetReference);
    const Regions saved = panelRegions();
    assert(saved.active == 2 && saved.area[0].x == 64 && saved.area[1].x == 8);
    panelOpenRegions(lv_scr_act(), current, 218, saved, &reference, 173);
    checkRegion(119, 48, 24, 24);
    assert(!panelComparing());
    turn(5);
    press();
    press();
    turn(3);
    press();
    render("zones-diff");
    assert(inspect(lv_scr_act(), "+7.5°C") && inspect(lv_scr_act(), "-3.0°C"));
    assert(inspect(lv_scr_act(), "+0.0°C") && inspect(lv_scr_act(), "B   DIFF"));
    turn(1);
    press();
    checkRegion(64, 48, 32, 24);
    turn(-2);
    press(Action::Export);
    assert(panelComparing() && panelRegions().active == 0);
    panelClose();

    Regions invalid = saved;
    invalid.active = INT_MIN;
    invalid.area[1] = {0, 0, INT_MAX, 0};
    panelOpenRegions(lv_scr_act(), current, 219, invalid, &reference, 173);
    assert(panelRegions().active == 0 && panelRegions().area[1].x == 16);
    assert(panelRegions().area[2].x == 119 && !panelComparing());
    panelClose();
    puts("PASS A/B/C independent regions, switch undo, reopen, three deltas and active export");
}

static void alignment()
{
    sampleBoard();
    panelOpen(lv_scr_act(), current, 218, {}, &reference, 173);
    turn(5);
    press();
    turn(1); // Ref X
    press();
    assert(panelInput(INT_MAX, false, false) == Action::None);
    turn(3);
    press();
    turn(1); // Ref Y
    press();
    turn(-4);
    render("align");
    assert(inspect(lv_scr_act(), "Ref X  +11") && inspect(lv_scr_act(), "Ref Y  -4"));
    assert(screen[74][66].ch.red > 220 && screen[70][232].ch.green > 200);
    assert(!panelComparing() && !panelShift().x && !panelShift().y);
    back(); // Undo just Y.
    render();
    assert(inspect(lv_scr_act(), "Ref X  +11") && inspect(lv_scr_act(), "Ref Y  +0"));
    press();
    turn(-4);
    press();
    turn(1);
    assert(panelInput(1, true, false) == Action::None && !panelComparing());
    turn(-1);
    press(); // Explicit same-view confirmation, separate from both edits.
    assert(panelComparing() && panelShift().x == 11 && panelShift().y == -4);
    render("aligned");
    Stats a{}, b{};
    assert(measure(current, {64, 48, 32, 24}, a) && measure(reference, {75, 44, 32, 24}, b));
    char expected[32];
    std::snprintf(expected, sizeof(expected), "%+.1f°C", a.mean - b.mean);
    assert(inspect(lv_scr_act(), expected));
    turn(1);
    press(Action::Export);
    turn(-1);
    press(); // End diff
    assert(!panelComparing() && !panelShift().x && !panelShift().y);
    press();
    turn(-1);
    press();
    turn(8);
    press();
    back(); // Cancel all tentative alignment.
    press();
    press();
    assert(panelComparing() && !panelShift().x && !panelShift().y);
    panelClose();
    puts("PASS manual reference shift, undo, explicit confirmation and matched mean delta");
}

static void coverage()
{
    Regions initial;
    initial.area[0] = {8, 4, 32, 24};
    initial.area[1] = {0, 119, 1, 1};
    initial.area[2] = {159, 0, 1, 1};
    panelOpenRegions(lv_scr_act(), current, 218, initial, &reference, 173);
    turn(5);
    press();
    turn(1);
    press();
    turn(-40);
    press();
    turn(1);
    press();
    turn(40);
    press();
    turn(1);
    press();
    assert(panelComparing() && panelShift().x == -8 && panelShift().y == 16);
    turn(3);
    press();
    turn(1); // B falls outside the translated plane.
    press();
    render("outside");
    assert(!panelComparing() && !panelShift().x && !panelShift().y);
    assert(inspect(lv_scr_act(), "Outside ref") && inspect(lv_scr_act(), "Outside"));
    press();
    turn(-1);
    press();
    assert(panelComparing() && panelShift().x == -8 && panelShift().y == 16);
    press();
    turn(1);
    press();
    turn(-2); // Clear then End diff. CSV is unavailable during partial overlap.
    press();
    turn(1);
    press(Action::Export);
    assert(!panelComparing());
    panelClose();
    puts("PASS alignment bounds, outside-reference zones, blocked partial exports and recovery");
}

static void corners()
{
    std::fill_n(current.values, Width * Height, 34.0f);
    current.values[0] = -273.15f;
    current.values[Width * Height - 1] = 3000;
    panelOpen(lv_scr_act(), current, 99999, {0, 0, 160, 120}, nullptr, -1);
    render("full");
    assert(inspect(lv_scr_act(), "3000.0°C") && inspect(lv_scr_act(), "159, 119"));
    assert(inspect(lv_scr_act(), "-273.1°C"));
    turn(2);
    press();
    turn(-180);
    press();
    turn(1);
    press();
    turn(-180);
    press();
    turn(-3);
    checkRegion(0, 0, 1, 1);
    render();
    assert(inspect(lv_scr_act(), "0, 0") && screen[34][10].ch.red < 40);
    press();
    turn(180);
    press();
    checkRegion(159, 0, 1, 1);
    render();
    assert(inspect(lv_scr_act(), "159, 0"));
    turn(1);
    press();
    turn(180);
    press();
    checkRegion(159, 119, 1, 1);
    render("corner");
    assert(inspect(lv_scr_act(), "159, 119") && screen[153][169].ch.red > 240);
    turn(-1);
    press();
    turn(-180);
    press();
    checkRegion(0, 119, 1, 1);
    render();
    assert(inspect(lv_scr_act(), "0, 119"));
    panelClose();
    puts("PASS native sensor orientation, full range, one-cell selection at all four corners");
}

static void lifetime()
{
    std::fill_n(current.values, Width * Height, 21.5f);
    reference.values[0] = std::numeric_limits<float>::quiet_NaN();
    for (int i = 0; i < 20; ++i)
    {
        auto *parent = lv_obj_create(lv_scr_act());
        lv_obj_remove_style_all(parent);
        lv_obj_set_size(parent, 320, 240);
        panelOpen(parent, current, i, {1, 1, 1, 1}, &reference, 999);
        render();
        assert(inspect(parent, "21.5°C") && inspect(parent, "No reference"));
        turn(-2);
        press(Action::Export);
        lv_obj_del(parent);
        panelClose();
        assert(!panelComparing() && lv_obj_get_child_cnt(lv_scr_act()) == 0);
    }
    panelOpen(lv_scr_act(), reference, 999, {}, nullptr, -1);
    render();
    assert(inspect(lv_scr_act(), "RAW DATA ERROR"));
    turn(-1);
    press();
    back(Action::Close);
    panelClose();
    panelClose();
    puts("PASS uniform map, invalid planes, parent deletion and repeated open/close");
}

int main()
{
    initDisplay();
    actions();
    encoder();
    zones();
    alignment();
    coverage();
    corners();
    lifetime();
    return 0;
}
