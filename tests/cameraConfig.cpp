// Local parser tests only. Never read or write the device's configuration.
#include "cameraConfig.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

int main()
{
    char directory[] = "/tmp/lithermal-config-XXXXXX";
    assert(mkdtemp(directory));
    const std::string path = std::string(directory) + "/test.conf";
    auto defaults = loadCameraConfig(path.c_str(), true);
    assert(defaults.valid() && defaults.httpUrl() == "http://192.168.64.64");
    assert(defaults.usbIp == "192.168.64.32" && !defaults.password.empty() && !defaults.username.empty());
    assert(!loadCameraConfig(path.c_str()).valid());
    assert(!loadCameraConfig("").valid() && !loadCameraConfig(directory).valid());
    assert(mkfifo(path.c_str(), 0600) == 0);
    assert(!loadCameraConfig(path.c_str(), true).valid());
    assert(unlink(path.c_str()) == 0);
    assert(symlink("missing-target", path.c_str()) == 0);
    assert(!loadCameraConfig(path.c_str(), true).valid());
    assert(unlink(path.c_str()) == 0);

    auto parse = [&](const std::string &contents) {
        std::ofstream output(path, std::ios::binary);
        output << contents;
        output.close();
        assert(output);
        return loadCameraConfig(path.c_str(), true);
    };
    auto partial = parse("camera_ip=192.168.64.77\n");
    assert(partial.valid() && partial.httpUrl() == "http://192.168.64.77");
    assert(partial.usbIp == defaults.usbIp && partial.username == defaults.username &&
           partial.password == defaults.password);
    assert(parse("username=x\npassword=" + std::string(125, 'a')).valid());
    auto full = parse("# test only\r\n\r\nusername=mock@user\r\npassword=unit:/%?#= +\r\n"
                      "camera_ip=10.10.1.20\r\nusb_ip=10.10.1.30");
    assert(full.valid() && full.httpUrl() == "http://10.10.1.20" && full.usbIp == "10.10.1.30");
    assert(full.username == "mock@user" && full.password == "unit:/%?#= +");
    assert(full.rtspUrl() == "rtsp://mock%40user:unit%3A%2F%25%3F%23%3D%20%2B@10.10.1.20");
    assert(setenv("LITHERMAL_CAMERA_CONFIG", path.c_str(), 1) == 0);
    assert(cameraConfig().rtspUrl() == full.rtspUrl());

    auto reject = [&](const std::string &contents) {
        auto bad = parse(contents);
        assert(!bad.valid() && bad.error && *bad.error);
        assert(bad.httpUrl().empty() && bad.rtspUrl().empty());
        assert(bad.username.empty() && bad.password.empty());
    };
    for (const char *bad : {"", "# no entries\n", "missing_equals", "unknown=value", "password=",
        "username=  ", "username=name:other", "password=a\tb", "usb_ip=192.168.64.64",
        "username=one\nusername=two", "camera_ip=192.168.64.0", "camera_ip=192.168.64.255",
        "camera_ip=192.168.64.256", "camera_ip=192.168.64.010", "camera_ip=192.168.64.1;cmd",
        "usb_ip=10.0.0.2",
        "camera_ip=127.0.0.1\nusb_ip=127.0.0.2", "camera_ip=224.0.0.1\nusb_ip=224.0.0.2",
        "camera_ip=0.0.0.1\nusb_ip=0.0.0.2", "camera_ip=192.168.64.1:80"})
        reject(bad);
    reject(std::string("password=test") + '\0' + "hidden");
    reject("username=x\npassword=" + std::string(126, 'a'));
    reject("username=x\npassword=" + std::string(42, '@'));
    reject("username=x\n#" + std::string(4096, 'x'));
    assert(cameraConfig().rtspUrl() == full.rtspUrl()); // Startup snapshot is immutable.
    assert(unlink(path.c_str()) == 0 && rmdir(directory) == 0);
    puts("PASS camera defaults, overrides, URL escaping, invalid files and endpoints, startup snapshot");
}
