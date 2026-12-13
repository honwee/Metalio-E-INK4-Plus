#pragma once
#include <cstddef>
#include <string>
#include <vector>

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

// ---- 地理编码（https://geocoding-api.open-meteo.com/v1/search，免密钥） ---------------------

struct OpenMeteoPlace {
    std::string name;     // 地名（按请求语言，可能是繁体或原文）
    std::string admin1;   // 一级行政区（省/州），可能为空
    std::string admin2;   // 二级行政区（地级市/郡），可能为空
    std::string country;  // 国家，可能为空
    double latitude = 0;
    double longitude = 0;
};

inline constexpr size_t kOpenMeteoGeocodeMax = 8;  // 一次最多列出的候选
inline constexpr size_t kOpenMeteoQueryMaxBytes = 96;  // 输入框最多 24 个字，汉字 3 字节

/**
 * @brief 拼地理编码请求地址（名字做 URL 编码，首尾空白去掉）。
 * @param language 结果语言，如 "zh"、"en"
 * @return 名字为空、超过 kOpenMeteoQueryMaxBytes 或缓冲不够返回 false
 */
bool OpenMeteoBuildGeocodeUrl(const char* name, const char* language, char* out, size_t capacity);

/**
 * @brief 解析地理编码响应，最多取 kOpenMeteoGeocodeMax 条有效候选（经纬度越界或没有名字的跳过）。
 * @return 格式不对或服务端报错（{"error":true}）返回 false；没有结果返回 true 且 out 为空
 */
bool OpenMeteoParseGeocode(const char* json, size_t length, std::vector<OpenMeteoPlace>& out);

/**
 * @brief 把地名整理成可存的城市名：去掉控制字符、引号与反斜杠，超过 24 个字符时截断（不截断半个 UTF-8 字符）。
 */
std::string WeatherCityName(const std::string& name);
