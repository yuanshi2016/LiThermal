#pragma once
#include <cstdint>
#include <string>
#define CAMERA_HOST_URL "http://192.168.64.64"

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
enum class TemperatureState { Stale, Frozen, Valid };

struct TemperatureSample
{
    temperature_point_t value{};
    TemperatureState state = TemperatureState::Stale;
    uint64_t receivedMs = 0;
    uint32_t sequence = 0;
    uint32_t session = 0;

    TemperatureState status(uint64_t nowMs, uint32_t currentSession) const
    {
        if (!currentSession || session != currentSession || nowMs - receivedMs >= 500)
            return TemperatureState::Stale;
        return state;
    }
};

uint64_t monotonicMs();
TemperatureSample parseTemperature(const std::string &json);

class CameraUtils
{
public:
    bool checkCameraConnection();
    bool setCameraIP();
    void initHTTPClient();
    TemperatureSample getTemperature();
    bool setColorPalette(int palette);
    void setDigitalNoiceReduce(int mode, int frameLevel, int interFrameLevel);
    void setDigitalDetailEnhancement(bool en, int level);
    bool readJpegWithExtra(const std::string &base);
    bool setCenterMeasure(bool en);
    bool calibrateManually();
    bool set4117Cursor(bool min, bool max);
};

extern CameraUtils cameraUtils;
