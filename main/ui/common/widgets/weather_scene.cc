#include "ui/common/widgets/weather_scene.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <ctime>

// 与 tools/assets/generate_c_style_assets.py 的 HILLS_SCENES 顺序一致
static const char* const kNames[kWeatherSceneCount] = {
    "sun", "partly", "overcast", "rain", "thunder", "snow", "fog", "night", "night_cloudy",
};

static std::atomic<int> s_override{kWeatherSceneAuto};

WeatherScene WeatherSceneFor(const char* code, bool night) {
    const WeatherScene clear = night ? kWeatherSceneNight : kWeatherSceneSun;
    if (code == nullptr || code[0] < '0' || code[0] > '9') {
        return clear;
    }
    // Open-Meteo 的 WMO 码已在 OpenMeteoPhenomCode 里转成这里的现象码
    switch (std::atoi(code)) {
        case 0:  // 晴
            return clear;
        case 1:  // 多云
            return night ? kWeatherSceneNightCloudy : kWeatherScenePartly;
        case 2:   // 阴
        case 33:  // 龙卷风
            return kWeatherSceneOvercast;
        case 3:    // 阵雨
        case 7:    // 小雨
        case 8:    // 中雨
        case 9:    // 大雨
        case 10:   // 暴雨
        case 11:   // 大暴雨
        case 12:   // 特大暴雨
        case 19:   // 冻雨
        case 21:   // 小到中雨
        case 22:   // 中到大雨
        case 23:   // 大到暴雨
        case 24:   // 暴雨到大暴雨
        case 25:   // 大暴雨到特大暴雨
        case 301:  // 雨
            return kWeatherSceneRain;
        case 4:  // 雷阵雨
        case 5:  // 雷阵雨伴有冰雹
            return kWeatherSceneThunder;
        case 6:    // 雨夹雪
        case 13:   // 阵雪
        case 14:   // 小雪
        case 15:   // 中雪
        case 16:   // 大雪
        case 17:   // 暴雪
        case 26:   // 小到中雪
        case 27:   // 中到大雪
        case 28:   // 大到暴雪
        case 34:   // 弱高吹雪
        case 302:  // 雪
            return kWeatherSceneSnow;
        case 18:  // 雾
        case 20:  // 沙尘暴
        case 29:  // 浮尘
        case 30:  // 扬沙
        case 31:  // 强沙尘暴
        case 32:  // 浓雾
        case 35:  // 轻雾
        case 49:  // 强浓雾
        case 53:  // 霾
        case 54:  // 中度霾
        case 55:  // 重度霾
        case 56:  // 严重霾
        case 57:  // 大雾
        case 58:  // 特强浓雾
            return kWeatherSceneFog;
        default:
            return clear;
    }
}

// 天气服务（Open-Meteo）目前不取日出日落，固定 06:00–18:00 为白天
bool WeatherSceneIsNight() {
    time_t now = time(nullptr);
    struct tm local = {};
    if (localtime_r(&now, &local) == nullptr || local.tm_year < (2020 - 1900)) {
        return false;
    }
    return local.tm_hour < 6 || local.tm_hour >= 18;
}

const char* WeatherSceneName(int scene) {
    return scene >= 0 && scene < kWeatherSceneCount ? kNames[scene] : "auto";
}

WeatherScene WeatherSceneFromName(const char* name) {
    if (name == nullptr) {
        return kWeatherSceneCount;
    }
    if (std::strcmp(name, "auto") == 0) {
        return kWeatherSceneAuto;
    }
    for (int i = 0; i < kWeatherSceneCount; ++i) {
        if (std::strcmp(name, kNames[i]) == 0) {
            return static_cast<WeatherScene>(i);
        }
    }
    return kWeatherSceneCount;
}

void WeatherSceneSetOverride(WeatherScene scene) {
    s_override.store(scene >= 0 && scene < kWeatherSceneCount ? scene : kWeatherSceneAuto);
}

WeatherScene WeatherSceneOverride() {
    return static_cast<WeatherScene>(s_override.load());
}
