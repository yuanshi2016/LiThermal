#include "settingsStorage.h"
#include "cameraUtils.h"
#include "powerPolicy.h"
#include <atomic>
#include <thread>
#include <system_error>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

settingsStorage_t globalSettings{};

namespace
{
// Old binaries read the original 56-byte prefix. Append only versioned
// extensions so the legacy header, fields and tail retain their offsets.
constexpr uint32_t Head = 0x80000001, Tail = 0x1715600D;
constexpr uint32_t Magic = 0x5354494c; // LITS in little endian
constexpr uint32_t Version = 4;
constexpr size_t LegacySize = 14 * sizeof(uint32_t);
static_assert(offsetof(settingsStorage_t, __tail) + 4 == LegacySize, "Legacy settings changed");
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "LiThermal settings use little endian");
constexpr size_t ExtraBytes = sizeof(settingsStorage_t) - LegacySize;
constexpr uint32_t extensionLengths[] = {0, 0, 13 * sizeof(uint32_t), 17 * sizeof(uint32_t),
                                         24 * sizeof(uint32_t)};
static_assert(offsetof(settingsStorage_t, previewScale) == LegacySize + extensionLengths[3],
              "Preserve the v3 layout");
static_assert(ExtraBytes == extensionLengths[Version], "Version the settings extension");
constexpr size_t PrefixSize = LegacySize + 3 * sizeof(uint32_t);
constexpr size_t RecordSize = PrefixSize + ExtraBytes + sizeof(uint32_t);
constexpr char profilePath[] = SETTINGS_PATH ".user";
constexpr char previousPath[] = SETTINGS_PATH ".bak";
using Bytes = std::array<unsigned char, RecordSize + 1>;
SettingsSource source = SettingsSource::New;

settingsStorage_t defaults()
{
    settingsStorage_t s{};
    s.__head = Head;
    s.__tail = Tail;
    s.brightness = 170;
    s.colorPalette = IR_COLOR_PALETTE_DEFAULT;
    s.enableCenterValueDisplay = true;
    s.noiseSpatial = s.noiseTemporal = s.detailStrength = 50;
    s.imageBrightness = s.imageContrast = 50;
    s.highLimitC = 70;
    return s;
}

uint32_t crc32(const unsigned char *bytes, size_t size)
{
    uint32_t crc = 0xffffffff;
    for (size_t i = 0; i < size; ++i)
    {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

uint32_t word(const Bytes &data, size_t offset)
{
    uint32_t value;
    memcpy(&value, data.data() + offset, sizeof(value));
    return value;
}

Bytes encode(const settingsStorage_t &settings)
{
    Bytes data{};
    const auto *values = reinterpret_cast<const unsigned char *>(&settings);
    memcpy(data.data(), values, LegacySize);
    const uint32_t header[] = {Magic, Version, ExtraBytes};
    memcpy(data.data() + LegacySize, header, sizeof(header));
    memcpy(data.data() + PrefixSize, values + LegacySize, ExtraBytes);
    const auto checksum = crc32(data.data(), RecordSize - 4);
    memcpy(data.data() + RecordSize - 4, &checksum, 4);
    return data;
}

enum class File { Absent, Legacy, Valid, Damaged, Unsupported, Unreadable };
// The single settings writer starts after settings_load() and joins before
// the final save. Keep the exact record seen, including an absent primary.
// A late mount or an MTP edit must not be overwritten by our stale snapshot.
struct RecordStamp
{
    bool present = false;
    struct stat info{};
    Bytes data{};

    bool matches(const RecordStamp &other) const
    {
        return present == other.present && (!present ||
            (info.st_dev == other.info.st_dev && info.st_ino == other.info.st_ino &&
             info.st_size == other.info.st_size && data == other.data));
    }
};
RecordStamp primary;

File readRecord(const char *path, settingsStorage_t &out, RecordStamp *stamp = nullptr)
{
    if (stamp)
        *stamp = {};
    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return errno == ENOENT ? File::Absent : File::Unreadable;
    struct stat info;
    bool ok = fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_nlink == 1;
    Bytes data{};
    size_t n = 0;
    while (ok && n < data.size())
    {
        const auto r = read(fd, data.data() + n, data.size() - n);
        if (r < 0 && errno == EINTR)
            continue;
        if (!r)
            break;
        if (r < 0)
            ok = false;
        else
            n += r;
    }
    if (close(fd) != 0 || !ok)
        return File::Unreadable;
    if (stamp)
        *stamp = {true, info, data};
    if (n < LegacySize)
        return File::Damaged;
    auto candidate = defaults();
    auto *values = reinterpret_cast<unsigned char *>(&candidate);
    memcpy(values, data.data(), LegacySize);
    if (n != LegacySize)
    {
        if (n < PrefixSize + 4 || word(data, LegacySize) != Magic)
            return File::Damaged;
        const auto version = word(data, LegacySize + 4);
        const auto count = word(data, LegacySize + 8);
        if (version > Version)
            return File::Unsupported; // Never overwrite a newer settings record.
        if (!version || count != extensionLengths[version] || n != PrefixSize + count + 4 ||
            word(data, n - 4) != crc32(data.data(), n - 4))
            return File::Damaged;
        memcpy(values + LegacySize, data.data() + PrefixSize, count);
    }
    if (!settings_valid(candidate))
        return File::Damaged;
    out = candidate;
    return n == LegacySize || word(data, LegacySize + 4) < Version ? File::Legacy : File::Valid;
}

File readBackup(const char *path, settingsStorage_t &out)
{
    const auto file = readRecord(path, out);
    // An older snapshot may predate an explicit opt-out. Only an intact
    // primary record or a new menu confirmation can enable automatic poweroff.
    if (file == File::Valid || file == File::Legacy)
        out.shutdownMv = 0;
    return file;
}

bool syncFile(int fd, bool directory = false)
{
    while (fsync(fd) != 0)
    {
        if (errno == EINTR)
            continue;
        return directory && (errno == EINVAL || errno == EOPNOTSUPP);
    }
    return true;
}

bool unchanged(const char *path, const RecordStamp &expected)
{
    settingsStorage_t ignored{};
    RecordStamp current;
    return readRecord(path, ignored, &current) != File::Unreadable && expected.matches(current);
}

bool replaceRecord(const char *path, const settingsStorage_t &s, const RecordStamp &expected)
{
    // Never truncate another process's temporary file.
    char tmp[] = SETTINGS_PATH ".tmp.XXXXXX";
    const int fd = mkstemp(tmp);
    if (fd < 0)
        return false;
    const auto bytes = encode(s);
    size_t used = 0;
    while (used < RecordSize)
    {
        const auto n = write(fd, bytes.data() + used, RecordSize - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        used += n;
    }
    struct stat original{}, current{};
    const bool synced = used == RecordSize && syncFile(fd);
    const bool known = fstat(fd, &original) == 0;
    const bool closed = close(fd) == 0;
    if (!known || lstat(tmp, &current) != 0 || current.st_dev != original.st_dev ||
        current.st_ino != original.st_ino || !S_ISREG(current.st_mode) || current.st_nlink != 1)
        return false;
    if (!synced || !closed || current.st_size != RecordSize || !unchanged(path, expected) ||
        rename(tmp, path) != 0)
    {
        unlink(tmp);
        return false;
    }
    char directory[] = SETTINGS_PATH;
    char *slash = strrchr(directory, '/');
    if (slash)
        slash[slash == directory ? 1 : 0] = '\0';
    const int dir = open(slash ? directory : ".", O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (dir < 0)
        return false;
    const bool done = syncFile(dir, true);
    return close(dir) == 0 && done;
}
}

bool settings_valid(const settingsStorage_t &s)
{
    const auto idle = [](uint32_t n) { return n == 0 || (n >= 15 && n <= 3600); };
    return s.__head == Head && s.__tail == Tail && s.brightness <= 255 &&
           s.colorPalette < IR_COLOR_PALETTE_MAX && s.graphPos < 4 &&
           s.graphRefreshInterval < 7 && s.graphSize <= 1 && s.enableGraph <= 1 &&
           s.enableMaxValueDisplay <= 1 && s.enableMinValueDisplay <= 1 &&
           s.enableCenterValueDisplay <= 1 && s.preserveUI <= 1 &&
           s.useBlackFlashBang <= 1 && s.use4117Cursors <= 1 &&
           s.noiseMode <= 3 && s.noiseSpatial <= 100 && s.noiseTemporal <= 100 &&
           s.detailMode <= 2 && s.detailStrength <= 100 &&
           s.imageBrightness <= 100 && s.imageContrast <= 100 &&
           s.enableHighAlarm <= 1 && s.enableLowAlarm <= 1 && s.showPeak <= 1 &&
           s.highLimitC >= -273 && s.highLimitC <= 3000 && s.lowLimitC >= -273 &&
           s.lowLimitC <= 3000 && s.lowLimitC < s.highLimitC && s.recordTemperature <= 1 &&
           idle(s.dimSeconds) && idle(s.offSeconds) &&
           (!s.dimSeconds || !s.offSeconds || s.dimSeconds < s.offSeconds) &&
           (!s.warnMv || validBatteryMv(s.warnMv)) &&
           (!s.shutdownMv || validBatteryMv(s.shutdownMv)) &&
           (!s.warnMv || s.shutdownMv <= s.warnMv) &&
           s.previewScale <= 2 && s.previewSpatial <= 3 && s.previewTemporal <= 3 &&
           s.previewSharpness <= 3 && s.previewLocalContrast <= 3 &&
           s.previewSR <= 1 && s.photoSR <= 1;
}

void settings_default() { globalSettings = defaults(); }
SettingsSource settings_source() { return source; }

void settings_load()
{
    settings_default();
    const auto file = readRecord(SETTINGS_PATH, globalSettings, &primary);
    if (file == File::Valid || file == File::Legacy)
    {
        source = file == File::Legacy ? SettingsSource::Legacy : SettingsSource::Loaded;
        return; // Migrate on the next ordinary save.
    }
    const auto previous = readBackup(previousPath, globalSettings);
    if (file == File::Unsupported)
        source = SettingsSource::Unsupported;
    else if (file == File::Unreadable)
        source = SettingsSource::Unavailable;
    else if (previous == File::Valid || previous == File::Legacy)
        source = SettingsSource::Recovered;
    else
        source = file == File::Absent ? SettingsSource::New : SettingsSource::Damaged;
}

bool settings_write(const settingsStorage_t &settings)
{
    if (!settings_valid(settings))
        return false;
    settingsStorage_t old{};
    RecordStamp found;
    const auto existing = readRecord(SETTINGS_PATH, old, &found);
    if (existing == File::Unsupported || existing == File::Unreadable)
        return false;
    if (existing == File::Valid && !memcmp(&old, &settings, sizeof(old)))
    {
        primary = found;
        return true;
    }
    if (!primary.matches(found))
        return false;
    if (existing == File::Legacy || existing == File::Valid)
    {
        settingsStorage_t previous{};
        RecordStamp before;
        const auto backup = readRecord(previousPath, previous, &before);
        if (backup == File::Unsupported || backup == File::Unreadable ||
            ((backup != File::Valid || memcmp(&previous, &old, sizeof(old))) &&
             !replaceRecord(previousPath, old, before)))
            return false;
    }
    if (!replaceRecord(SETTINGS_PATH, settings, found))
        return false;
    if (readRecord(SETTINGS_PATH, old, &found) != File::Valid || memcmp(&old, &settings, sizeof(old)))
        return false;
    primary = found;
    return true;
}

namespace
{
// Polling is nonblocking. The worker only handles the private copy. A
// completed import is published once on the main thread, never in the worker.
struct Profile
{
    std::thread worker;
    std::atomic<ProfileState> state{ProfileState::Idle};
    settingsStorage_t data{};
    ~Profile() { if (worker.joinable()) worker.join(); }
} profile;

void transferProfile(bool load)
{
    settingsStorage_t previous{};
    RecordStamp before;
    const auto file = load ? readBackup(profilePath, previous) : readRecord(profilePath, previous, &before);
    const bool recognized = file == File::Valid || file == File::Legacy;
    if (load && recognized)
    {
        profile.data = previous;
        profile.state = ProfileState::Loaded;
    }
    else if (!load && (recognized || file == File::Absent) && settings_valid(profile.data) &&
             replaceRecord(profilePath, profile.data, before))
        profile.state = ProfileState::Saved;
    else
        profile.state = ProfileState::Failed;
}
}

bool profile_start(bool load)
{
    if (profile.state != ProfileState::Idle)
        return false;
    profile.data = globalSettings;
    profile.state = load ? ProfileState::Loading : ProfileState::Saving;
    try { profile.worker = std::thread(transferProfile, load); }
    catch (const std::system_error &)
    {
        profile.state = ProfileState::Idle;
        return false;
    }
    return true;
}

ProfileState profile_poll()
{
    const auto state = profile.state.load();
    if (state == ProfileState::Idle || state == ProfileState::Loading || state == ProfileState::Saving)
        return state;
    if (profile.worker.joinable())
        profile.worker.join();
    if (state == ProfileState::Loaded)
        globalSettings = profile.data;
    profile.state = ProfileState::Idle;
    return state;
}

bool profile_finish()
{
    if (profile.worker.joinable())
        profile.worker.join();
    return profile_poll() != ProfileState::Failed;
}
