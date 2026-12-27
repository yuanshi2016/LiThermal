#pragma once
#include "settingsStorage.h"

// Owned and polled by the LVGL thread.
namespace device
{
enum class Action { None, Close, Save, ResetPeak };
void open();
Action input(int steps, bool enter, bool back, bool exit);
bool coversPreview();
void previewTone(const settingsStorage_t &settings, unsigned &brightness, unsigned &contrast);
}
