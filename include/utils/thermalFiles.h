#pragma once
#include "thermalMap.h"
#include "utils/filenameAllocator.h"
#include <string>

namespace thermal
{
// Synchronous worker operations. Keep the caller's 76,800-byte maps off the stack.
// On failure the entire map is invalidated, including any previous photo.
bool loadMap(const char *directory, const GalleryCapture &shown, Map &out);
// Also compare the full decoded plane, even when FAT timestamps are unchanged.
bool matchesMap(const char *directory, const GalleryCapture &shown, const Map &map);

// Supply a distinct reference photo and its map together, or neither.
// On success filename is relative to directory, e.g. ThermalCSV/CAP00042-0001.csv.
// Rows use zero-based image coordinates. Missing reference fields are empty.
// A nonzero shift samples the reference at (x + refDx, y + refDy) and
// appends its absolute reference_x,reference_y columns. No partial overlap.
bool exportCsv(const char *directory, const GalleryCapture &shown, const Map &current, Rect region,
               const GalleryCapture *reference, const Map *baseline, std::string &filename,
               int refDx = 0, int refDy = 0);
}
