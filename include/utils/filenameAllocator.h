#pragma once
#include "utils/mediaFile.h"
#include <sys/stat.h>

// The main thread owns both the directory scan and the published gallery index.
enum class GalleryScan { Reading, Complete, Failed };
bool beginGalleryScan(const char *directory, void (*requestRescan)() = nullptr);
GalleryScan scanGalleryBatch(unsigned maxEntries);
void cancelGalleryScan();
bool galleryIndexBusy();
bool readFiles(const char *directory);

int getTotalImages();
int getLastImageID(); // Next free ID, or 100000 if all IDs are occupied.
int getNextImage(int current);
int getPrevImage(int current);
CaptureTarget allocateCaptureTarget();
// Path-only helper for synchronous filename enumeration.
const char *allocateNewFilename();

// Only the handful of displayed cards keep file metadata. Never delete by ID alone.
struct GalleryCapture
{
    enum Part { Raw, Video, Cover, Count };
    int id = -1;
    struct stat files[Count]{};
    dev_t directoryDevice = 0;
    ino_t directoryInode = 0;
    bool hasVideo() const { return S_ISREG(files[Video].st_mode); }
    bool sameDirectory(const GalleryCapture &other) const
    {
        return directoryDevice == other.directoryDevice && directoryInode == other.directoryInode;
    }
    bool sameGroup(const GalleryCapture &other) const;
    // Pins the verified JPEG + RAW group's parent. The caller must close it.
    int openPhotoDirectory(const char *directory) const;
};

// Does not access the index. The decoder owns the returned descriptor and closes it.
int openGalleryMedia(const char *directory, int id, bool fullscreen, GalleryCapture &capture);
// Worker-safe checks for unchanged JPEG + RAW photos without a video companion.
// The caller owns the read-only descriptor and must close it.
int openGalleryRaw(const char *directory, const GalleryCapture &shown);
bool galleryCaptureMatches(const char *directory, const GalleryCapture &shown);
bool deleteGalleryCapture(const GalleryCapture &shown);

// LVGL integration in gallery.cpp.
void startGalleryIndex();
// Joins any CSV export. False means an unreported write failure.
bool stopGallery();
