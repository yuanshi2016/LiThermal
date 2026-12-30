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
#include <sys/syscall.h>
#include <unistd.h>

static const char *current = SETTINGS_PATH;
static const char *backup = SETTINGS_PATH ".bak";
static const char *profileName = SETTINGS_PATH ".user";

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

// Simulate a host writing a valid primary during the temporary file sync.
static const std::string *editOnSync;
extern "C" int fsync(int fd)
{
    if (editOnSync)
    {
        const auto copy = editOnSync;
        editOnSync = nullptr;
        put(current, *copy);
    }
    return static_cast<int>(syscall(SYS_fsync, fd));
}

static void latePrimary()
{
    settings_load();
    assert(settings_write(globalSettings));
    const auto first = bytes(current);
    globalSettings.brightness = 212;
    assert(settings_write(globalSettings));
    const auto changed = bytes(current);
    assert(bytes(backup) == first && changed != first);
    assert(unlink(current) == 0);
    settings_load();
    assert(settings_source() == SettingsSource::Recovered);
    put(current, changed);
    assert(!settings_write(globalSettings));
    assert(bytes(current) == changed && bytes(backup) == first);
    assert(unlink(current) == 0 && symlink(backup, current) == 0);
    settings_load();
    assert(settings_source() == SettingsSource::Unavailable && unlink(current) == 0);
    put(current, changed);
    assert(!settings_write(globalSettings) && bytes(current) == changed && bytes(backup) == first);

    settings_load();
    globalSettings.brightness = 123;
    put(current, first); // Same inode and length, different valid record.
    assert(!settings_write(globalSettings) && bytes(current) == first);
    settings_load();
    globalSettings.brightness = 201;
    put("late", first);
    assert(rename("late", current) == 0); // Even an identical replacement needs a fresh load.
    assert(!settings_write(globalSettings) && bytes(current) == first);
    settings_load();
    globalSettings.brightness = 215;
    editOnSync = &changed;
    assert(!settings_write(globalSettings) && !editOnSync && bytes(current) == changed);
    settings_load();
    globalSettings.brightness = 216;
    assert(settings_write(globalSettings) && bytes(backup) == changed);
    assert(unlink(current) == 0 && unlink(backup) == 0);
    settings_load();
    puts("PASS late primary, unavailable at boot, external edits and replacement during temp sync");
}

static void restoredPowerLimits()
{
    settings_default();
    globalSettings.warnMv = 3900;
    globalSettings.shutdownMv = 3800;
    assert(settings_write(globalSettings));
    settings_load();
    assert(settings_source() == SettingsSource::Loaded && globalSettings.shutdownMv == 3800);
    assert(profile_start(false) && profile_finish());
    const auto original = bytes(current);
    assert(bytes(profileName) == original);

    // Both backups now predate an explicit opt-out. None of the fallback
    // paths may silently restore the old cutoff, even if the primary is newer.
    globalSettings.warnMv = globalSettings.shutdownMv = 0;
    assert(settings_write(globalSettings) && bytes(backup) == original);
    assert(unlink(current) == 0);
    const auto check = [](SettingsSource expected) {
        settings_load();
        assert(settings_source() == expected);
        assert(globalSettings.warnMv == 3900 && !globalSettings.shutdownMv);
    };
    check(SettingsSource::Recovered);
    put(current, "broken");
    check(SettingsSource::Recovered);
    auto newer = original;
    newer[60] = 77;
    put(current, newer);
    check(SettingsSource::Unsupported);
    assert(unlink(current) == 0 && symlink(backup, current) == 0);
    check(SettingsSource::Unavailable);
    assert(unlink(current) == 0 && bytes(backup) == original);

    globalSettings.warnMv = 4200;
    globalSettings.shutdownMv = 4100;
    assert(profile_start(true) && profile_finish());
    assert(globalSettings.warnMv == 3900 && !globalSettings.shutdownMv);
    assert(bytes(profileName) == original && settings_write(globalSettings));
    check(SettingsSource::Loaded);
    assert(unlink(current) == 0 && unlink(backup) == 0 && unlink(profileName) == 0);
    puts("PASS primary preserves opt-in, both recovery paths restore warning only");
}

static bool localEffectsOff(const settingsStorage_t &s)
{
    return !s.previewScale && !s.previewSpatial && !s.previewTemporal && !s.previewSharpness &&
           !s.previewLocalContrast && !s.previewSR && !s.photoSR;
}

static void qualityMigration(const std::string &legacy)
{
    // Values and checksums were generated independently of the application encoder.
    const uint32_t v3[] = {0x5354494c, 3, 68, 3, 45, 42, 2, 65, 50, 70, 1, 0, 1, 60, 0, 1,
                           30, 120, 3750, 3400, 0x509fdb62};
    const auto previous = legacy + std::string(reinterpret_cast<const char *>(v3), sizeof(v3));
    assert(previous.size() == 140);
    put(current, previous);
    settings_load();
    auto &s = globalSettings;
    assert(settings_source() == SettingsSource::Legacy && localEffectsOff(s));
    assert(s.noiseMode == 3 && s.recordTemperature && s.imageContrast == 70 &&
           s.dimSeconds == 30 && s.offSeconds == 120 && s.warnMv == 3750 && s.shutdownMv == 3400);
    assert(bytes(current) == previous);
    s.previewScale = 2;
    s.previewSpatial = 1;
    s.previewTemporal = 2;
    s.previewSharpness = s.previewLocalContrast = 3;
    s.previewSR = s.photoSR = 1;
    const auto chosen = s;
    assert(settings_write(s));
    uint32_t v4[] = {0x5354494c, 4, 96, 3, 45, 42, 2, 65, 50, 70, 1, 0, 1, 60, 0, 1,
                     30, 120, 3750, 3400, 2, 1, 2, 3, 3, 1, 1, 0x7dedec55};
    const auto expected = legacy + std::string(reinterpret_cast<const char *>(v4), sizeof(v4));
    assert(expected.size() == 168 && bytes(current) == expected);
    settings_load();
    assert(settings_source() == SettingsSource::Loaded && !memcmp(&s, &chosen, sizeof(s)));
    assert(profile_start(false) && profile_finish() && bytes(profileName) == expected);
    const auto invalid = [&](uint32_t settingsStorage_t::*member, uint32_t value) {
        auto bad = s;
        bad.*member = value;
        assert(!settings_valid(bad) && !settings_write(bad) && bytes(current) == expected);
    };
    invalid(&settingsStorage_t::previewScale, 3);
    invalid(&settingsStorage_t::previewSpatial, 4);
    invalid(&settingsStorage_t::previewTemporal, 4);
    invalid(&settingsStorage_t::previewSharpness, 4);
    invalid(&settingsStorage_t::previewLocalContrast, 4);
    invalid(&settingsStorage_t::previewSR, 2);
    invalid(&settingsStorage_t::photoSR, 2);
    // Correct CRC but out-of-range photo mode. Recover the v3 values, except the cutoff.
    v4[26] = 2;
    v4[27] = 0x6f5843bb;
    put(current, legacy + std::string(reinterpret_cast<const char *>(v4), sizeof(v4)));
    settings_load();
    assert(settings_source() == SettingsSource::Recovered && localEffectsOff(s));
    assert(s.warnMv == 3750 && !s.shutdownMv && s.imageContrast == 70);
    assert(profile_start(true) && profile_finish());
    auto restored = chosen;
    restored.shutdownMv = 0;
    assert(!memcmp(&s, &restored, sizeof(s)));
    put(profileName, previous);
    assert(profile_start(true) && profile_finish());
    assert(localEffectsOff(s) && !s.shutdownMv && s.warnMv == 3750);
    assert(unlink(current) == 0 && unlink(backup) == 0 && unlink(profileName) == 0);
    puts("PASS v3 migration, v4 quality fields, bounds, backup and manual profile compatibility");
}

int main()
{
    char folder[] = "/tmp/lithermal-settings-XXXXXX";
    assert(mkdtemp(folder) && chdir(folder) == 0);
    settings_load();
    assert(settings_source() == SettingsSource::New && settings_valid(globalSettings));
    assert(localEffectsOff(globalSettings));
    assert(globalSettings.brightness == 170 && globalSettings.enableCenterValueDisplay);
    uint32_t old[14] = {0x80000001, 222, 14, 1, 3, 1, 6, 1, 0, 1, 0, 1, 0, 0x1715600D};
    std::string legacy(reinterpret_cast<const char *>(old), sizeof(old));
    put(current, legacy);
    settings_load();
    assert(settings_source() == SettingsSource::Legacy);
    assert(localEffectsOff(globalSettings));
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
    assert(localEffectsOff(globalSettings));
    assert(globalSettings.highLimitC == 70 && globalSettings.lowLimitC == 0);
    assert(settings_write(globalSettings) && bytes(current) == published);
    auto oldAdvanced = legacy;
    const uint32_t v2[] = {0x5354494c, 2, 52, 3, 45, 42, 2, 65, 50, 70, 1, 0, 1, 60, 0, 1, 0x915880e2};
    oldAdvanced.append(reinterpret_cast<const char *>(v2), sizeof(v2));
    put(current, oldAdvanced);
    settings_load();
    assert(settings_source() == SettingsSource::Legacy && globalSettings.noiseSpatial == 45);
    assert(localEffectsOff(globalSettings));
    assert(globalSettings.recordTemperature && !globalSettings.dimSeconds && !globalSettings.shutdownMv);
    put(current, published);
    settings_load();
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
    settings_default();
    assert(profile_poll() == ProfileState::Idle);
    assert(profile_start(true) && !profile_finish()); // no user profile
    assert(globalSettings.brightness == 170);
    globalSettings.brightness = 187;
    globalSettings.dimSeconds = 30;
    globalSettings.offSeconds = 30;
    assert(!settings_valid(globalSettings));
    globalSettings.offSeconds = 60;
    globalSettings.warnMv = 2999;
    globalSettings.shutdownMv = 3100;
    assert(!settings_valid(globalSettings));
    globalSettings.shutdownMv = 1;
    assert(!settings_valid(globalSettings));
    globalSettings.warnMv = globalSettings.shutdownMv = 0;
    assert(profile_start(false) && !profile_start(true));
    globalSettings.brightness = 121;
    assert(profile_finish() && globalSettings.brightness == 121);
    const auto user = bytes(profileName);
    settings_default();
    assert(profile_start(true));
    ProfileState result;
    do { usleep(500); result = profile_poll(); } while (result == ProfileState::Loading);
    assert(result == ProfileState::Loaded && profile_poll() == ProfileState::Idle);
    assert(globalSettings.brightness == 187 && globalSettings.offSeconds == 60);
    assert(bytes(profileName) == user && access(current, F_OK) != 0);
    put(profileName, "external");
    assert(profile_start(false) && !profile_finish() && bytes(profileName) == "external");
    assert(profile_start(true) && !profile_finish() && globalSettings.brightness == 187);
    put(profileName, newer);
    assert(profile_start(true) && !profile_finish() && bytes(profileName) == newer);
    assert(unlink(profileName) == 0 && symlink("other", profileName) == 0);
    assert(profile_start(false) && !profile_finish() && access("other", F_OK) != 0);
    assert(unlink(profileName) == 0);
    puts("PASS opt-in energy defaults, protected manual profile and asynchronous restore");
    latePrimary();
    restoredPowerLimits();
    qualityMigration(legacy);
    put(current, "broken");
    settings_load();
    assert(settings_source() == SettingsSource::Damaged && globalSettings.brightness == 170);
    assert(unlink(current) == 0 && chdir("/") == 0 && rmdir(folder) == 0);
    puts("PASS future version, invalid save, short write, symlink and FIFO isolation");
}
