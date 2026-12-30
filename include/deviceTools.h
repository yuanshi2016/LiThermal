#pragma once
#include "previewQuality.h"
#include "settingsStorage.h"

struct DiagnosticSnapshot;

// Owned and polled by the LVGL thread.
namespace device
{
enum class Action { None, Close, Save, ResetPeak, Backup, Restore, Export };
void open();
Action input(int steps, bool enter, bool back, bool exit);
bool coversPreview();
bool statsRequested();
bool metricsVisible();
void refreshMetrics(const DiagnosticSnapshot &snapshot, uint64_t now);
// Include unsaved live edits or temporary bypass only in the displayed frame.
void previewTone(const settingsStorage_t &settings, unsigned &brightness, unsigned &contrast);
PreviewQuality previewQuality(const settingsStorage_t &settings);
}
