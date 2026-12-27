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
