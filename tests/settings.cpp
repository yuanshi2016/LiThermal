#include "settingsStorage.h"
#include <cassert>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *current = SETTINGS_PATH;
static const char *backup = SETTINGS_PATH ".bak";

static std::string bytes(const char *name)
{
    std::ifstream input(name, std::ios::binary);
    assert(input);
    return {std::istreambuf_iterator<char>(input), {}};
}

static void put(const char *name, const std::string &data)
{
    std::ofstream out(name, std::ios::binary);
    out << data;
    out.close();
    assert(out);
}

int main()
{
    char folder[] = "/tmp/lithermal-settings-XXXXXX";
    assert(mkdtemp(folder) && chdir(folder) == 0);
    settings_load();
    assert(settings_source() == SettingsSource::New && settings_valid(globalSettings));
    assert(globalSettings.brightness == 170 && globalSettings.enableCenterValueDisplay);
    uint32_t old[14] = {0x80000001, 222, 14, 1, 3, 1, 6, 1, 0, 1, 0, 1, 0, 0x1715600D};
    std::string legacy(reinterpret_cast<const char *>(old), sizeof(old));
    put(current, legacy);
    settings_load();
    assert(settings_source() == SettingsSource::Legacy);
    assert(globalSettings.brightness == 222 && globalSettings.graphRefreshInterval == 6);
    assert(bytes(current) == legacy && settings_write(globalSettings));
    const auto published = bytes(current);
    assert(published.size() > sizeof(old) && published.substr(0, sizeof(old)) == legacy);
    assert(bytes(backup) == published);
    struct stat before, after;
    assert(stat(current, &before) == 0);
    settings_load();
    assert(settings_source() == SettingsSource::Loaded && settings_write(globalSettings));
    assert(stat(current, &after) == 0 && before.st_ino == after.st_ino);
    puts("PASS legacy load, migration, backward prefix and unchanged settings do not rewrite");

    assert(!globalSettings.noiseMode && !globalSettings.detailMode &&
           globalSettings.noiseSpatial == 50 && globalSettings.detailStrength == 50 &&
           globalSettings.imageBrightness == 50 && globalSettings.imageContrast == 50 &&
           !globalSettings.enableHighAlarm && !globalSettings.enableLowAlarm &&
           !globalSettings.showPeak && !globalSettings.recordTemperature);
    // The fixtures are independently checksummed versioned records.
    auto prior = legacy;
    const uint32_t v1[] = {0x5354494c, 1, 0, 0xe9f4d08};
    prior.append(reinterpret_cast<const char *>(v1), sizeof(v1));
    put(current, prior);
    settings_load();
    assert(settings_source() == SettingsSource::Legacy && globalSettings.brightness == 222);
    assert(globalSettings.highLimitC == 70 && globalSettings.lowLimitC == 0);
    assert(settings_write(globalSettings) && bytes(current) == published);
    auto extended = globalSettings;
    extended.noiseMode = 3;
    extended.noiseTemporal = 88;
    extended.detailMode = 2;
    extended.imageBrightness = 94;
    extended.enableLowAlarm = extended.recordTemperature = 1;
    extended.lowLimitC = -13;
    assert(settings_write(extended));
    settings_load();
    assert(settings_source() == SettingsSource::Loaded && !memcmp(&globalSettings, &extended, sizeof(extended)));
    extended.highLimitC = -13;
    assert(!settings_write(extended));
    extended.highLimitC = 23;
    extended.imageContrast = 101;
    assert(!settings_write(extended));
    extended.imageContrast = 60;
    extended.detailMode = 3;
    assert(!settings_valid(extended));
    put(current, published);
    assert(bytes(backup) == published);
    puts("PASS versioned migration, neutral defaults, alarm limits and extended settings");

    for (size_t i = 0; i < sizeof(old) / 4; ++i)
    {
        std::string bad = legacy;
        memset(&bad[i * 4], 255, 4);
        put(current, bad);
        settings_load();
        assert(settings_source() == SettingsSource::Recovered && globalSettings.brightness == 222);
    }
    for (size_t i = 0; i < published.size(); ++i)
    {
        std::string bad = published;
        bad[i] ^= 1;
        put(current, bad);
        settings_load();
        assert(settings_source() == SettingsSource::Recovered || settings_source() == SettingsSource::Unsupported);
        assert(globalSettings.brightness == 222);
        put(current, published.substr(0, i));
        settings_load();
        assert(settings_source() == (i == sizeof(old) ? SettingsSource::Legacy : SettingsSource::Recovered));
    }
    assert(settings_write(globalSettings));
    globalSettings.brightness = 50;
    assert(settings_write(globalSettings) && bytes(backup) == published);
    settings_load();
    assert(globalSettings.brightness == 50);
    auto restored = bytes(current);
    restored[4] ^= 1; // Still in range. Only a checksum can detect it.
    put(current, restored);
    settings_load();
    assert(settings_source() == SettingsSource::Recovered && globalSettings.brightness == 222);
    assert(settings_write(globalSettings) && bytes(backup) == published);
    puts("PASS bad fields, each damaged byte, truncation, checksum and previous-value recovery");

    std::string newer = published;
    newer[60] = 77;
    put(current, newer);
    settings_load();
    assert(settings_source() == SettingsSource::Unsupported && !settings_write(globalSettings));
    assert(bytes(current) == newer && bytes(backup) == published);
    put(current, published);
    settings_load();
    auto invalid = globalSettings;
    invalid.enableGraph = 2;
    assert(!settings_write(invalid) && bytes(current) == published);
    globalSettings.brightness = 33;

    struct rlimit original;
    assert(getrlimit(RLIMIT_FSIZE, &original) == 0);
    auto limited = original;
    limited.rlim_cur = 8;
    auto handler = signal(SIGXFSZ, SIG_IGN);
    assert(setrlimit(RLIMIT_FSIZE, &limited) == 0);
    assert(!settings_write(globalSettings));
    assert(setrlimit(RLIMIT_FSIZE, &original) == 0);
    signal(SIGXFSZ, handler);
    assert(bytes(current) == published && bytes(backup) == published);

    assert(unlink(current) == 0 && symlink(backup, current) == 0);
    settings_load();
    assert(settings_source() == SettingsSource::Unavailable && !settings_write(globalSettings));
    assert(bytes(backup) == published && unlink(current) == 0);
    assert(mkfifo(current, 0600) == 0);
    settings_load();
    assert(settings_source() == SettingsSource::Unavailable && !settings_write(globalSettings));
    assert(unlink(current) == 0 && unlink(backup) == 0);
    put(current, "broken");
    settings_load();
    assert(settings_source() == SettingsSource::Damaged && globalSettings.brightness == 170);
    assert(unlink(current) == 0 && chdir("/") == 0 && rmdir(folder) == 0);
    puts("PASS future version, invalid save, short write, symlink and FIFO isolation");
}
