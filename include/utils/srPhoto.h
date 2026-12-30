#pragma once
#include "utils/filenameAllocator.h"
#include <vector>

// Optional display JPEG. Its marker binds it to the actual source bytes,
// not just the five-digit number, which may be reused after a USB import.
bool tagSuperPhoto(std::vector<uint8_t> &jpeg, const std::string &raw, const std::string &cover);
int verifiedSuperPhoto(const char *directory, const GalleryCapture &shown); // caller closes
