#include "bootPolicy.h"
#include <cassert>
#include <initializer_list>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <sys/stat.h>
#include <unistd.h>

int main()
{
    unsigned elapsed = 0;
    const auto sleep = [&](unsigned ms) { assert(ms == 25); elapsed += ms; };
    assert(boot::awaitDrivers([] { return boot::All; }, sleep) && !elapsed);
    assert(boot::awaitDrivers([] { return boot::Core; }, sleep) && elapsed == 125);
    elapsed = 0;
    assert(!boot::awaitDrivers([] { return boot::Waiting; }, sleep) && elapsed == 1000);
    elapsed = 0;
    assert(boot::awaitDrivers([&] { return elapsed < 650 ? boot::Waiting : boot::All; }, sleep));
    assert(elapsed == 650);
    for (auto name : {"LITHERMAL_STATS", "LITHERMAL_BACKGROUND_NICE", "LITHERMAL_CEDAR_MJPEG"})
        unsetenv(name);
    char dir[] = "/tmp/lithermal-boot-XXXXXX";
    assert(mkdtemp(dir) && chdir(dir) == 0);
    assert(!mkdir("LiThermal.stats", 0700));
    assert(!symlink("LiThermal.background", "LiThermal.cedar"));
    FILE *f = fopen("LiThermal.background", "w");
    assert(f && fputc('1', f) != EOF && fclose(f) == 0);
    boot::options(".");
    assert(!getenv("LITHERMAL_CEDAR_MJPEG") && !getenv("LITHERMAL_STATS") && !getenv("LITHERMAL_BACKGROUND_NICE"));
    assert(!rmdir("LiThermal.stats") && !unlink("LiThermal.cedar"));
    for (auto name : {"LiThermal.stats", "LiThermal.background", "LiThermal.cedar"})
    {
        f = fopen(name, "w");
        assert(f && fclose(f) == 0);
    }
    assert(setenv("LITHERMAL_CEDAR_MJPEG", "0", 1) == 0);
    boot::options(".");
    assert(!strcmp(getenv("LITHERMAL_STATS"), "1") && !strcmp(getenv("LITHERMAL_BACKGROUND_NICE"), "1"));
    assert(!strcmp(getenv("LITHERMAL_CEDAR_MJPEG"), "0"));
    assert(!unlink("LiThermal.cedar") && !unlink("LiThermal.stats") && !unlink("LiThermal.background"));
    assert(!chdir("/") && !rmdir(dir));
    puts("PASS boot grace, optional devices, empty marker opt-in, links ignored and environment override");
}
