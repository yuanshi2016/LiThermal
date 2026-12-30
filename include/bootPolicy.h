#pragma once
#include <cstdint>

// Fast path for initialized devices. fb0, power and input keep the original
// one-second grace period. Display accelerators have a software fallback.
namespace boot
{
enum Ready { Waiting, Core, All };

template <typename Probe, typename Sleep>
bool awaitDrivers(Probe probe, Sleep sleep)
{
    for (unsigned elapsed = 0; ; elapsed += 25)
    {
        const Ready state = probe();
        if (state == All || (state == Core && elapsed >= 125))
            return true;
        if (elapsed >= 1000)
            return false;
        sleep(25);
    }
}

// Read only fixed empty marker files. Explicit environment values win.
void options(const char *directory);
Ready drivers();
}
