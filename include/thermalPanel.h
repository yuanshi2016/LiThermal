#pragma once
#include "thermalMap.h"
#include <lvgl.h>

namespace thermal
{
enum class Action { None, Close, SetReference, ClearReference, Export };

// One panel on the LVGL thread. Both sensor maps are borrowed until close.
void panelOpen(lv_obj_t *parent, const Map &current, int id, Rect initial,
               const Map *baseline, int baselineId);
void panelClose();
Action panelInput(int direction, bool enter, bool back);
Rect panelRegion();
bool panelComparing();
}
