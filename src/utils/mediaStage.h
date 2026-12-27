#pragma once
#include <sys/stat.h>

// Borrow an album descriptor for the lifetime of this private directory.
// Only files moved here may be unlinked. Never replace a public name on recovery.
struct MediaStage
{
    int album = -1, stage = -1;
    char folder[40]{};

    MediaStage() = default;
    MediaStage(const MediaStage &) = delete;
    MediaStage &operator=(const MediaStage &) = delete;
    ~MediaStage() { finishStage(); }

    bool beginStage(int id = -1);
    bool stageAttached() const;
    bool take(const char *name) const;
    bool putBack(const char *name) const;
    bool finishStage();
    static bool absent(int dir, const char *name);
    static bool syncDirectory(int fd);
};

// Use only after validating the bytes written. No heap allocation in cleanup.
void discardMediaPart(int directory, const char *name, const struct stat &expected);
