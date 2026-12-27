#include <stdint.h>
#include <time.h>

// LVGL measures elapsed time with unsigned differences. Wall clock changes
// during USB setup or time synchronization must not advance UI timers.
uint32_t custom_tick_get(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)now.tv_sec * 1000u + (uint32_t)now.tv_nsec / 1000000u;
}
