#include "cameraUtils.h"
#include "cJSON.h"
#include <chrono>
#include <cmath>
#include <memory>

uint64_t monotonicMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static bool number(cJSON *parent, const char *key, float &result, double low, double high)
{
    auto *node = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (!cJSON_IsNumber(node) || !std::isfinite(node->valuedouble) ||
        node->valuedouble < low || node->valuedouble > high)
        return false;
    result = static_cast<float>(node->valuedouble);
    return true;
}

TemperatureSample parseTemperature(const std::string &json)
{
    if (json.find('\0') != std::string::npos)
        return {};
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
        cJSON_ParseWithOpts(json.c_str(), nullptr, true), cJSON_Delete);
    auto *list = cJSON_GetObjectItemCaseSensitive(root.get(), "ThermometryRulesTemperatureInfoList");
    auto *rules = cJSON_GetObjectItemCaseSensitive(list, "ThermometryRulesTemperatureInfo");
    if (!cJSON_IsArray(rules))
        return {};
    auto *rule = cJSON_GetArrayItem(rules, 0);
    if (!cJSON_IsObject(rule))
        return {};
    auto *freeze = cJSON_GetObjectItemCaseSensitive(rule, "isFreezedata");
    if (!cJSON_IsBool(freeze))
        return {};
    TemperatureSample sample;
    if (cJSON_IsTrue(freeze))
    {
        sample.state = TemperatureState::Frozen;
        return sample; // Frozen values must never be consumed as a new measurement.
    }
    auto *maxPoint = cJSON_GetObjectItemCaseSensitive(rule, "MaxTemperaturePoint");
    auto *minPoint = cJSON_GetObjectItemCaseSensitive(rule, "MinTemperaturePoint");
    auto &v = sample.value;
    // Sanity guards, not the rated limits of a particular camera.
    if (!cJSON_IsObject(maxPoint) || !cJSON_IsObject(minPoint) ||
        !number(rule, "maxTemperature", v.maxTemperature, -273.15, 3000) ||
        !number(rule, "minTemperature", v.minTemperature, -273.15, 3000) ||
        !number(rule, "averageTemperature", v.averageTemperature, -273.15, 3000) ||
        v.minTemperature > v.averageTemperature || v.averageTemperature > v.maxTemperature ||
        !number(maxPoint, "positionX", v.MaxTemperaturePoint.positionX, 0, 1) ||
        !number(maxPoint, "positionY", v.MaxTemperaturePoint.positionY, 0, 1) ||
        !number(minPoint, "positionX", v.MinTemperaturePoint.positionX, 0, 1) ||
        !number(minPoint, "positionY", v.MinTemperaturePoint.positionY, 0, 1))
        return {};
    sample.state = TemperatureState::Valid;
    return sample;
}
