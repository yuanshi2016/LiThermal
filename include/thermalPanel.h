#pragma once
#include "thermalMap.h"
#include <lvgl.h>

namespace thermal
{
enum class Action { None, Close, SetReference, ClearReference, Export };

struct Regions
{
    static constexpr int Count = 3;
    Rect area[Count]{{64, 48, 32, 24}, {16, 48, 32, 24}, {112, 48, 32, 24}};
    int active = 0;
};

struct ReferenceShift { int x, y; };

// One panel on the LVGL thread. Both sensor maps are borrowed until close.
void panelOpen(lv_obj_t *parent, const Map &current, int id, Rect initial,
               const Map *baseline, int baselineId);
void panelOpenRegions(lv_obj_t *parent, const Map &current, int id, const Regions &initial,
                      const Map *baseline, int baselineId);
void panelClose();
Action panelInput(int direction, bool enter, bool back);
Rect panelRegion();
Regions panelRegions();
// The reference uses (current x + shift.x, current y + shift.y). Only a
// confirmed, fully overlapping comparison exposes a nonzero shift.
bool panelComparing();
ReferenceShift panelShift();
}
