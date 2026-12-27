#include <my_main.h>
#define SETTINGS_HEAD 0x80000001
#define SETTINGS_TAIL 0x1715600D
settingsStorage_t globalSettings;
void settings_default()
{
    globalSettings.__head = SETTINGS_HEAD;
    globalSettings.brightness = 170;
    globalSettings.colorPalette = IR_COLOR_PALETTE_DEFAULT;
    globalSettings.enableGraph = false;
    globalSettings.graphPos = 0;
    globalSettings.graphRefreshInterval = 0;
    globalSettings.graphSize = 0;
    globalSettings.enableMaxValueDisplay = false;
    globalSettings.enableMinValueDisplay = false;
    globalSettings.enableCenterValueDisplay = true;
    globalSettings.preserveUI = false;
    globalSettings.useBlackFlashBang = false;
    globalSettings.use4117Cursors = false;
    globalSettings.__tail = SETTINGS_TAIL;
}

void settings_load()
{
    FILE *fp = fopen(SETTINGS_PATH, "rb");
    if (fp == NULL)
    {
        printf("[Warning] No settings file\n");
        settings_default();
        settings_write(globalSettings);
        return;
    }
    memset(&globalSettings, 0, sizeof(globalSettings));
    bool complete = fread(&globalSettings, sizeof(globalSettings), 1, fp) == 1;
    fclose(fp);
    if (!complete || globalSettings.__tail != SETTINGS_TAIL || globalSettings.__head != SETTINGS_HEAD ||
        globalSettings.graphPos >= 4 || globalSettings.graphRefreshInterval >= 7 ||
        globalSettings.brightness > 255 || globalSettings.colorPalette >= IR_COLOR_PALETTE_MAX)
    {
        printf("[Warning] Corrupted settings storage\n");
        settings_default();
        settings_write(globalSettings);
    }
}

bool settings_write(const settingsStorage_t &settings)
{
    const char *tmp = SETTINGS_PATH ".tmp";
    FILE *fp = fopen(tmp, "wb");
    if (!fp)
        return false;
    bool ok = fwrite(&settings, sizeof(settings), 1, fp) == 1 &&
              fflush(fp) == 0 && fsync(fileno(fp)) == 0;
    if (fclose(fp) != 0)
        ok = false;
    if (ok && rename(tmp, SETTINGS_PATH) == 0)
        return true;
    unlink(tmp);
    return false;
}
