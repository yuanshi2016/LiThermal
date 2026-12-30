#pragma once
#include "thermalMap.h"

namespace thermal
{
constexpr int SrWidth = 2 * Width, SrHeight = 2 * Height;

// For visualization only. Never use a reconstructed pixel as a temperature
// measurement. Allocate the burst and this buffer off the worker stack.
struct SrMap
{
    float values[SrWidth * SrHeight];
};

enum class SrStatus { Success, Invalid, LowDetail, Motion, NoShift };

struct SrReport
{
    // Sample (x,y) of frame i lies at (x+dx[i],y+dy[i]) in frame 0.
    // RMS is the registration residual on the low-pass planes.
    float dx[4]{}, dy[4]{}, rms[4]{};
};

// Incoming maps must be in chronological order, with common orientation and
// units. On success (2*x,2*y) is exactly frame 0 at (x,y). Unsupported borders
// use frame 0 interpolation. On failure the entire result is invalidated.
SrStatus reconstruct(const Map (&frames)[4], SrMap &out, SrReport *report = nullptr);
}
