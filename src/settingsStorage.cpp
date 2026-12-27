#include "settingsStorage.h"
#include "cameraUtils.h"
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
constexpr uint32_t Version = 2;
constexpr size_t LegacySize = 14 * sizeof(uint32_t);
static_assert(offsetof(settingsStorage_t, __tail) + 4 == LegacySize, "Legacy settings changed");
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "LiThermal settings use little endian");
constexpr size_t ExtraBytes = sizeof(settingsStorage_t) - LegacySize;
constexpr uint32_t extensionLengths[] = {0, 0, 13 * sizeof(uint32_t)};
static_assert(ExtraBytes == extensionLengths[Version], "Version the settings extension");
constexpr size_t PrefixSize = LegacySize + 3 * sizeof(uint32_t);
constexpr size_t RecordSize = PrefixSize + ExtraBytes + sizeof(uint32_t);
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
File readRecord(const char *path, settingsStorage_t &out)
{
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

bool replaceRecord(const char *path, const settingsStorage_t &s)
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
    if (!synced || !closed || current.st_size != RecordSize || rename(tmp, path) != 0)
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
           s.lowLimitC <= 3000 && s.lowLimitC < s.highLimitC && s.recordTemperature <= 1;
}

void settings_default() { globalSettings = defaults(); }
SettingsSource settings_source() { return source; }

void settings_load()
{
    settings_default();
    const auto file = readRecord(SETTINGS_PATH, globalSettings);
    if (file == File::Valid || file == File::Legacy)
    {
        source = file == File::Legacy ? SettingsSource::Legacy : SettingsSource::Loaded;
        return; // Migrate on the next ordinary save.
    }
    const auto previous = readRecord(previousPath, globalSettings);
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
    const auto existing = readRecord(SETTINGS_PATH, old);
    if (existing == File::Unsupported || existing == File::Unreadable)
        return false;
    if (existing == File::Valid && !memcmp(&old, &settings, sizeof(old)))
        return true;
    if (existing == File::Legacy || existing == File::Valid)
    {
        settingsStorage_t previous{};
        const auto backup = readRecord(previousPath, previous);
        if (backup == File::Unsupported || backup == File::Unreadable ||
            ((backup != File::Valid || memcmp(&previous, &old, sizeof(old))) &&
             !replaceRecord(previousPath, old)))
            return false;
    }
    return replaceRecord(SETTINGS_PATH, settings);
}
