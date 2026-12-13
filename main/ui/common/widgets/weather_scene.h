#pragma once

// 天气插画变体：把天气现象码与昼夜归成几类场景，供首页右上网点插画换图。
// 纯计算 + 一个调试用的强制变体（原子量），任意任务可调。

enum WeatherScene : int {
    kWeatherSceneAuto = -1,  // 不强制，按天气与昼夜
    kWeatherSceneSun = 0,
    kWeatherScenePartly,
    kWeatherSceneOvercast,
    kWeatherSceneRain,
    kWeatherSceneThunder,
    kWeatherSceneSnow,
    kWeatherSceneFog,
    kWeatherSceneNight,
    kWeatherSceneNightCloudy,
    kWeatherSceneCount,
};

/**
 * @brief 天气现象码（assets/lang_home.cc 的 kPhenoms）→ 场景。只有晴、多云分昼夜；
 *        阴、雨、雪、雾昼夜同图。code 为空或不认识时按晴 / 夜晴。
 */
WeatherScene WeatherSceneFor(const char* code, bool night);

/** @brief 当前是否夜间：本地时间 18:00–次日 06:00；时钟未校准按白天。 */
bool WeatherSceneIsNight();

/** @brief 场景名（sun / partly / overcast / rain / thunder / snow / fog / night / night_cloudy）；越界返回 "auto"。 */
const char* WeatherSceneName(int scene);

/** @brief 场景名 → 场景；"auto" 返回 kWeatherSceneAuto；不认识返回 kWeatherSceneCount。 */
WeatherScene WeatherSceneFromName(const char* name);

/** @brief 调试：强制显示某个场景（kWeatherSceneAuto 恢复自动）；首页每秒检查一次，只换插画图源。 */
void WeatherSceneSetOverride(WeatherScene scene);

/** @brief 当前强制的场景；没有强制返回 kWeatherSceneAuto。 */
WeatherScene WeatherSceneOverride();
