#pragma once
#include <stdint.h>

#ifndef SETTINGS_PATH
#define SETTINGS_PATH "/mnt/UDISK/settings.dat"
#endif

typedef struct settingsStorage_t
{
    uint32_t __head;

    uint32_t brightness;
    uint32_t colorPalette;
    uint32_t enableGraph;
    uint32_t graphPos;
    uint32_t graphSize;
    uint32_t graphRefreshInterval;
    uint32_t enableMaxValueDisplay;
    uint32_t enableMinValueDisplay;
    uint32_t enableCenterValueDisplay;
    uint32_t preserveUI;
    uint32_t useBlackFlashBang;
    uint32_t use4117Cursors;
    uint32_t __tail;

    // v2. A zero mode leaves the camera setting untouched.
    uint32_t noiseMode, noiseSpatial, noiseTemporal;
    uint32_t detailMode, detailStrength;
    uint32_t imageBrightness, imageContrast; // Preview only, neutral at 50.
    uint32_t enableHighAlarm, enableLowAlarm, showPeak;
    int32_t highLimitC, lowLimitC;
    uint32_t recordTemperature;

    // v3. Zero disables the respective idle and battery actions.
    uint32_t dimSeconds, offSeconds, warnMv, shutdownMv;

    // v4. All local image processing and four-frame RAW capture are opt-in.
    uint32_t previewScale; // 0 original, 1 bicubic, 2 edge-adaptive
    uint32_t previewSpatial, previewTemporal, previewSharpness, previewLocalContrast; // 0..3
    uint32_t previewSR, photoSR; // automatic preview / four-frame photo
} settingsStorage_t;
extern settingsStorage_t globalSettings;
#define GRAPH_DATA_SOURCE_MAX 0
#define GRAPH_DATA_SOURCE_MIN 1

// The full legacy record is retained as the first 56 bytes on disk.
enum class SettingsSource { New, Loaded, Legacy, Recovered, Damaged, Unavailable, Unsupported };
SettingsSource settings_source();
bool settings_valid(const settingsStorage_t &settings);
void settings_default();
void settings_load();
bool settings_write(const settingsStorage_t &settings);

// Manual profiles have their own file, separate from automatic recovery.
// These entry points and all global settings are owned by the main thread.
enum class ProfileState { Idle, Saving, Loading, Saved, Loaded, Failed };
bool profile_start(bool load);
ProfileState profile_poll();
bool profile_finish();
