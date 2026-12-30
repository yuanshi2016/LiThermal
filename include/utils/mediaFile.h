#pragma once
#include <memory>
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <sys/stat.h>

enum class StorageError { None, Full, ReadOnly, Changed, IO };

// Leave room for directory updates and for finishing an existing capture.
constexpr uint64_t StorageReserveBytes = 2 * 1024 * 1024;
constexpr const char *RecordingTimelineSuffix = ".t.csv";
constexpr const char *SuperPhotoSuffix = ".sr.jpg";

struct StorageInfo
{
    StorageError error = StorageError::None;
    uint64_t availableBytes = 0;
    uint64_t remainingSeconds = 0;
    uint64_t checkedMs = 0; // Monotonic time. Zero until the first sample.
    bool estimateValid = false;
};

// Do not follow symlinks, even in intermediate components. Caller closes the fd.
int openStorageDirectory(const char *path);
StorageError storageError(int code);
StorageInfo storageInfo(int directoryFd);
StorageInfo storageInfo(const char *directory);
bool syncStorage(int fd, StorageError &error, bool directory = false);

// A reservation carries the actual gallery directory across asynchronous
// downloads, encoding and recording. Copies share a single read-only handle.
struct CaptureTarget
{
    std::string base;
    CaptureTarget() = default;
    CaptureTarget(const char *name) : base(name ? name : "") {}
    CaptureTarget(const std::string &name) : base(name) {}
    bool empty() const { return base.empty(); }
    explicit operator bool() const { return !empty(); }
    bool pin(int fd); // Takes ownership, including on failure.
    int directoryFd() const;
    bool current() const;
    std::string leaf(const char *extension) const;
    bool absent(const char *extension) const;
    StorageError prepare(uint64_t required, StorageInfo *space = nullptr);

private:
    struct Folder;
    std::shared_ptr<const Folder> folder;
};

struct MediaIdentity
{
    struct stat file{};
    bool remember(int fd, int64_t size);
    bool matchesDescriptor(int fd) const;
    bool matches(int dir, const std::string &name) const;
    bool verify(int dir, const std::string &name, const void *data, size_t size) const;
    void rollback(int dir, const std::string &name, const void *data, size_t size) const;
};

bool mediaBytesMatch(int fd, int64_t offset, const void *data, size_t size);
bool writeMediaPart(int dir, const std::string &name, const void *data, size_t size,
                    MediaIdentity &identity, StorageError &error);
bool writeNewFile(const std::string &path, const void *data, size_t size);
bool writePhoto(const CaptureTarget &target, const void *jpeg, size_t size, StorageError *error = nullptr);
// A delayed companion must not be attached to a replacement photo or card.
struct PhotoReceipt
{
    CaptureTarget target;
    MediaIdentity raw, jpeg;
};
bool writeCapturePair(const CaptureTarget &target, const std::string &raw, const std::string &jpeg,
                      StorageError *error = nullptr, PhotoReceipt *receipt = nullptr);
bool appendSuperPhoto(const PhotoReceipt &photo, const void *data, size_t size);
