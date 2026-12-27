#pragma once
#include <stddef.h>
#include <string>

// Never truncate an existing capture. Remove only the file created by this call on error.
bool writeNewFile(const std::string &path, const void *data, size_t size);
