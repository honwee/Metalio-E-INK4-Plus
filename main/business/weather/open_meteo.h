#pragma once
#include <cstddef>
#include <string>

/**
 * Open-Meteo（https://open-meteo.com，免密钥）天气接口的地址拼装、响应解析与 WMO 天气码映射。
 * 纯计算，只依赖 cJSON，可在主机上单测；联网与缓存在 weather_cache.cc。
 */

struct OpenMeteoNow {
    int temp = 0;           // 当前气温，四舍五入到整数摄氏度
    int code = -1;          // WMO 天气码；-1 = 响应里没有
    int humidity = -1;      // 相对湿度 %；-1 = 没有
    bool has_range = false; // 是否有当日最高/最低
    int temp_max = 0;
    int temp_min = 0;
};

/** @brief 拼请求地址；经纬度越界或缓冲不够返回 false。 */
bool OpenMeteoBuildUrl(double latitude, double longitude, char* out, size_t capacity);

/** @brief 解析 /v1/forecast 的响应；没有当前气温或格式不对返回 false。 */
bool OpenMeteoParse(const char* json, size_t length, OpenMeteoNow& out);

/**
 * @brief WMO 天气码 → 固件已有的天气现象码（assets/lang_home.cc 的 kPhenoms，图标 ic_s_weather_XX）。
 * @return 未知码返回 nullptr
 */
const char* OpenMeteoPhenomCode(int wmo);

struct WeatherLocationText {
    std::string city;
    double latitude = 0;
    double longitude = 0;
};

/** @brief 解析一行「城市,纬度,经度」（允许 BOM、全角逗号、首尾空白）；城市限 24 个字符。 */
bool WeatherParseLocationLine(const std::string& line, WeatherLocationText& out);

/** @brief 校验位置：城市非空且不超过 24 个字符、纬度 -90..90、经度 -180..180。 */
bool WeatherLocationValid(const std::string& city, double latitude, double longitude);
