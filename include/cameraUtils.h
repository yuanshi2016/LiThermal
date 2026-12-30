#pragma once
#include "utils/mediaFile.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

typedef struct temperature_point_t
{
    float maxTemperature;
    float minTemperature;
    float averageTemperature;
    struct
    {
        float positionX;
        float positionY;
    } MaxTemperaturePoint, MinTemperaturePoint;
} temperature_point_t;

// 摄像头调色板
#define IR_COLOR_PALETTE_WHITEHOT 0
#define IR_COLOR_PALETTE_BLACKHOT 1
#define IR_COLOR_PALETTE_FUSION1 2
#define IR_COLOR_PALETTE_FUSION2 3
#define IR_COLOR_PALETTE_RAINBOW 4
#define IR_COLOR_PALETTE_IRONBOW1 5
#define IR_COLOR_PALETTE_IRONBOW2 6
#define IR_COLOR_PALETTE_SEPIA 7
#define IR_COLOR_PALETTE_COLOR1 8
#define IR_COLOR_PALETTE_COLOR2 9
#define IR_COLOR_PALETTE_ICEFIRE 10
#define IR_COLOR_PALETTE_RAIN 11
#define IR_COLOR_PALETTE_REDHOT 12
#define IR_COLOR_PALETTE_GREENHOT 13
#define IR_COLOR_PALETTE_DEEPBLUE 14
#define IR_COLOR_PALETTE_MAX 15
#define IR_COLOR_PALETTE_DEFAULT IR_COLOR_PALETTE_FUSION1

// 数字降噪模式
#define IR_DNR_MODE_CLOSE 0
#define IR_DNR_MODE_GENERAL 1
#define IR_DNR_MODE_ADVANCED 2
constexpr uint32_t TemperatureFreshMs = 500;
enum class TemperatureState { Stale, Frozen, Valid, Idle };

struct TemperatureSample
{
    temperature_point_t value{};
    TemperatureState state = TemperatureState::Stale;
    uint64_t receivedMs = 0;
    uint32_t sequence = 0;
    uint32_t session = 0;

    TemperatureState status(uint64_t nowMs, uint32_t currentSession) const
    {
        if (!currentSession || session != currentSession)
            return TemperatureState::Stale;
        return state == TemperatureState::Idle || nowMs - receivedMs < TemperatureFreshMs ?
            state : TemperatureState::Stale;
    }
};

uint64_t monotonicMs();
TemperatureSample parseTemperature(const std::string &json);

enum class PhotoDetail { Off, Enhanced, LowDetail, NoShift, Motion, Invalid, Unavailable, WriteFailed };
struct PhotoBurst
{
    const std::atomic<bool> &active;
    PhotoDetail result = PhotoDetail::Unavailable;
};

class CameraUtils
{
public:
    CameraUtils() = default;
    // The owner keeps this flag alive for the lifetime of its client.
    explicit CameraUtils(const std::atomic<bool> &enabled) : active(&enabled) {}
    CameraUtils(const CameraUtils &) = delete;
    CameraUtils &operator=(const CameraUtils &) = delete;
    bool checkCameraConnection();
    bool setCameraIP();
    // Call once on the owning worker before any HTTP requests.
    void initHTTPClient();
    TemperatureSample getTemperature();
    bool setColorPalette(int palette);
    bool setDigitalNoiceReduce(int mode, int frameLevel, int interFrameLevel);
    bool setDigitalDetailEnhancement(bool en, int level);
    bool readJpegWithExtra(const CaptureTarget &base, StorageError *error = nullptr, PhotoBurst *burst = nullptr);
    // On-demand USB thermometry, with its own cancellation and no file I/O.
    bool readPlane(std::string &bytes, const std::atomic<bool> &enabled);
    bool setCenterMeasure(bool en);
    bool calibrateManually();
    bool set4117Cursor(bool min, bool max);

private:
    class HttpClient;
    bool getPhoto(std::string (&parts)[3], uint32_t timeout, const std::atomic<bool> *enabled);
    PhotoDetail enhance(const PhotoReceipt &receipt, const std::string (&parts)[3],
                        const std::atomic<bool> &enabled, uint64_t started);
    const std::atomic<bool> *active = nullptr;
    std::shared_ptr<HttpClient> cli;
};

// Only the stateless usb0 helpers are used on this shared instance.
extern CameraUtils cameraUtils;
