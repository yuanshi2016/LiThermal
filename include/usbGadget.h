#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace usb {

// Owned by one USB worker. prepare() leaves Tina's MTP/ADB gadget bound.
// Linux 5.4 registers the video node only during connect(). Its sole owner
// checks VIDIOC_QUERYCAP and subscribes to all events before activation.
// Close the video and optional serial descriptors before calling restore().
class Gadget {
public:
    Gadget() = default;
    Gadget(const Gadget &) = delete;
    Gadget &operator=(const Gadget &) = delete;
    ~Gadget();

    bool prepare(bool temperatures);
    bool connect();
    const char *videoNode() const { return connected_ ? video_.c_str() : ""; }
    const char *serialNode() const { return connected_ ? serial_.c_str() : ""; }
    bool restore();

    // Only for the recovery owner with an interrupted-session marker, after
    // the previous worker has exited. Never adopt another active session.
    bool recover();
    const char *error() const { return error_; }

private:
    bool fail(const char *reason);
    bool rollback(const char *reason);
    bool restoreController();
    std::string udc_, video_, serial_;
    const char *error_ = "";
    std::uint64_t original_ = 0, owned_ = 0;
    std::vector<std::uint64_t> completed_;
    bool temperatures_ = false, prepared_ = false, detached_ = false, connected_ = false;
};

} // namespace usb
