#pragma once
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
const char *allocateNewFilename();

// Only the handful of displayed cards keep file metadata. Never delete by ID alone.
struct GalleryCapture
{
    enum Part { Raw, Video, Cover, Count };
    int id = -1;
    struct stat files[Count]{};
    bool hasVideo() const { return S_ISREG(files[Video].st_mode); }
};

// Does not access the index. The decoder owns the returned descriptor and closes it.
int openGalleryMedia(const char *directory, int id, bool fullscreen, GalleryCapture &capture);
bool deleteGalleryCapture(const GalleryCapture &shown);

// LVGL integration in gallery.cpp.
void startGalleryIndex();
void stopGallery();
