#pragma once
#include "previewQuality.h"
#include "settingsStorage.h"

struct DiagnosticSnapshot;

// Owned and polled by the LVGL thread.
namespace device
{
enum class Action { None, Close, Save, ResetPeak, Backup, Restore, Export, UsbSwitch };
enum class UsbMode { Mtp, Module, Enhanced, Screen };
enum class UsbState { Mtp, Switching, Waiting, Connected, Streaming, Unsupported, Failed, RestoreFailed, Busy };
struct UsbRequest
{
    UsbMode mode = UsbMode::Mtp;
    bool temperature = false;
};
struct UsbStatus
{
    UsbMode mode = UsbMode::Mtp; // Actual mode, independent of the pending selection.
    UsbState state = UsbState::Mtp;
    bool temperature = false;
    int fps10 = -1; // Frames per second in tenths. Negative while unavailable.
    bool blank = false; // UVC is running but the worker has no usable source image.
};
// Read on Action::UsbSwitch only. Report the transition or its refusal even
// if starting the worker failed. These choices never enter saved settings.
UsbRequest usbRequest();
void updateUsb(const UsbStatus &status);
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
