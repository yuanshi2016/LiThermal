#pragma once
#include <string>

struct CameraConfig
{
    std::string username, password, cameraIp, usbIp;
    const char *error = nullptr; // Fixed diagnostic only. Never log URLs or values.
    bool valid() const { return error == nullptr; }
    std::string httpUrl() const;
    std::string rtspUrl() const;
};

// Only an absent default file may fall back to the factory settings.
CameraConfig loadCameraConfig(const char *path, bool optional = false);
// All workers use the same immutable startup snapshot.
const CameraConfig &cameraConfig();
