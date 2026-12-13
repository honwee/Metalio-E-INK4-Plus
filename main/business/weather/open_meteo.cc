#include "business/weather/open_meteo.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <cJSON.h>

bool WeatherLocationValid(const std::string& city, double latitude, double longitude) {
    size_t chars = 0;
    for (const char c : city) {
        if ((static_cast<unsigned char>(c) & 0xc0) != 0x80) {
            ++chars;
        }
        if (static_cast<unsigned char>(c) < 0x20 || c == '"' || c == '\\') {
            return false;  // 控制字符与会破坏 JSON 的字符不收
        }
    }
    return chars > 0 && chars <= 24 && std::isfinite(latitude) && std::isfinite(longitude) && latitude >= -90 &&
           latitude <= 90 && longitude >= -180 && longitude <= 180;
}

bool OpenMeteoBuildUrl(double latitude, double longitude, char* out, size_t capacity) {
    if (out == nullptr || capacity == 0 || !WeatherLocationValid("x", latitude, longitude)) {
        return false;
    }
    const int written = std::snprintf(out, capacity,
                                      "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
                                      "&current=temperature_2m,weather_code,relative_humidity_2m"
                                      "&daily=temperature_2m_max,temperature_2m_min&timezone=auto&forecast_days=1",
                                      latitude, longitude);
    return written > 0 && static_cast<size_t>(written) < capacity;
}

static bool FirstNumber(const cJSON* object, const char* key, double& out) {
    const cJSON* value = cJSON_GetObjectItemCaseSensitive(object, key);
    if (cJSON_IsArray(value)) {
        value = cJSON_GetArrayItem(value, 0);
    }
    if (!cJSON_IsNumber(value) || !std::isfinite(value->valuedouble)) {
        return false;
    }
    out = value->valuedouble;
    return true;
}

bool OpenMeteoParse(const char* json, size_t length, OpenMeteoNow& out) {
    out = {};
    if (json == nullptr) {
        return false;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_ParseWithLength(json, length), cJSON_Delete);
    if (!cJSON_IsObject(root.get())) {
        return false;
    }
    const cJSON* current = cJSON_GetObjectItemCaseSensitive(root.get(), "current");
    double temp = 0;
    if (!cJSON_IsObject(current) || !FirstNumber(current, "temperature_2m", temp) || temp < -100 || temp > 100) {
        return false;
    }
    out.temp = static_cast<int>(std::lround(temp));
    double value = 0;
    if (FirstNumber(current, "weather_code", value) && value >= 0 && value < 100) {
        out.code = static_cast<int>(value);
    }
    if (FirstNumber(current, "relative_humidity_2m", value) && value >= 0 && value <= 100) {
        out.humidity = static_cast<int>(std::lround(value));
    }
    const cJSON* daily = cJSON_GetObjectItemCaseSensitive(root.get(), "daily");
    double high = 0;
    double low = 0;
    if (cJSON_IsObject(daily) && FirstNumber(daily, "temperature_2m_max", high) &&
        FirstNumber(daily, "temperature_2m_min", low)) {
        out.has_range = true;
        out.temp_max = static_cast<int>(std::lround(high));
        out.temp_min = static_cast<int>(std::lround(low));
    }
    return true;
}

const char* OpenMeteoPhenomCode(int wmo) {
    switch (wmo) {
        case 0:
        case 1:
            return "00";  // 晴（含大部晴朗）
        case 2:
            return "01";  // 多云
        case 3:
            return "02";  // 阴
        case 45:
        case 48:
            return "18";  // 雾（含雾凇）
        case 51:
        case 53:
        case 55:
        case 61:
            return "07";  // 毛毛雨、小雨
        case 63:
            return "08";  // 中雨
        case 65:
            return "09";  // 大雨
        case 56:
        case 57:
        case 66:
        case 67:
            return "19";  // 冻雨
        case 71:
        case 77:
            return "14";  // 小雪、米雪
        case 73:
            return "15";  // 中雪
        case 75:
            return "16";  // 大雪
        case 80:
        case 81:
            return "03";  // 阵雨
        case 82:
            return "09";  // 强阵雨
        case 85:
        case 86:
            return "13";  // 阵雪
        case 95:
            return "04";  // 雷阵雨
        case 96:
        case 99:
            return "05";  // 雷阵雨伴有冰雹
        default:
            return nullptr;
    }
}

static void TrimSpaces(std::string& text) {
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.pop_back();
    }
    size_t start = 0;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t')) {
        ++start;
    }
    text.erase(0, start);
}

static bool ParseNumber(std::string text, double& out) {
    TrimSpaces(text);
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    out = std::strtod(text.c_str(), &end);
    return end != nullptr && *end == '\0';
}

bool WeatherParseLocationLine(const std::string& line_in, WeatherLocationText& out) {
    out = {};
    std::string line = line_in;
    if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) {
        line.erase(0, 3);
    }
    const size_t newline = line.find('\n');
    if (newline != std::string::npos) {
        line.resize(newline);
    }
    // 全角逗号统一成半角
    for (size_t at = line.find("\xEF\xBC\x8C"); at != std::string::npos; at = line.find("\xEF\xBC\x8C", at)) {
        line.replace(at, 3, ",");
    }
    const size_t second = line.rfind(',');
    const size_t first = second == std::string::npos || second == 0 ? std::string::npos : line.rfind(',', second - 1);
    if (first == std::string::npos) {
        return false;
    }
    std::string city = line.substr(0, first);
    TrimSpaces(city);
    double latitude = 0;
    double longitude = 0;
    if (!ParseNumber(line.substr(first + 1, second - first - 1), latitude) ||
        !ParseNumber(line.substr(second + 1), longitude) || !WeatherLocationValid(city, latitude, longitude)) {
        return false;
    }
    out.city = std::move(city);
    out.latitude = latitude;
    out.longitude = longitude;
    return true;
}

// ---- 地理编码 -----------------------------------------------------------------------

bool OpenMeteoBuildGeocodeUrl(const char* name, const char* language, char* out, size_t capacity) {
    if (name == nullptr || out == nullptr || capacity == 0) {
        return false;
    }
    std::string query = name;
    TrimSpaces(query);
    if (query.empty() || query.size() > kOpenMeteoQueryMaxBytes) {
        return false;
    }
    std::string encoded;
    static const char kHex[] = "0123456789ABCDEF";
    for (const char c : query) {
        const unsigned char byte = static_cast<unsigned char>(c);
        if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') ||
            byte == '-' || byte == '_' || byte == '.' || byte == '~') {
            encoded.push_back(c);
        } else {
            encoded.push_back('%');
            encoded.push_back(kHex[byte >> 4]);
            encoded.push_back(kHex[byte & 0x0f]);
        }
    }
    const char* lang = language != nullptr && language[0] != '\0' ? language : "en";
    const int written = std::snprintf(out, capacity,
                                      "https://geocoding-api.open-meteo.com/v1/search?name=%s&count=%u&language=%s"
                                      "&format=json",
                                      encoded.c_str(), static_cast<unsigned>(kOpenMeteoGeocodeMax), lang);
    return written > 0 && static_cast<size_t>(written) < capacity;
}

static std::string StringField(const cJSON* object, const char* key) {
    const cJSON* value = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(value) && value->valuestring != nullptr ? std::string(value->valuestring) : std::string();
}

bool OpenMeteoParseGeocode(const char* json, size_t length, std::vector<OpenMeteoPlace>& out) {
    out.clear();
    if (json == nullptr) {
        return false;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_ParseWithLength(json, length), cJSON_Delete);
    if (!cJSON_IsObject(root.get()) || cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root.get(), "error"))) {
        return false;
    }
    // 没有匹配时服务端不带 results 字段
    const cJSON* results = cJSON_GetObjectItemCaseSensitive(root.get(), "results");
    if (results == nullptr) {
        return true;
    }
    if (!cJSON_IsArray(results)) {
        return false;
    }
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, results) {
        if (out.size() >= kOpenMeteoGeocodeMax) {
            break;
        }
        const cJSON* lat = cJSON_GetObjectItemCaseSensitive(item, "latitude");
        const cJSON* lon = cJSON_GetObjectItemCaseSensitive(item, "longitude");
        OpenMeteoPlace place;
        place.name = StringField(item, "name");
        if (!cJSON_IsObject(item) || !cJSON_IsNumber(lat) || !cJSON_IsNumber(lon) ||
            WeatherCityName(place.name).empty() ||
            !WeatherLocationValid("x", lat->valuedouble, lon->valuedouble)) {
            continue;
        }
        place.admin1 = StringField(item, "admin1");
        place.admin2 = StringField(item, "admin2");
        place.country = StringField(item, "country");
        place.latitude = lat->valuedouble;
        place.longitude = lon->valuedouble;
        out.push_back(std::move(place));
    }
    return true;
}

std::string WeatherCityName(const std::string& name) {
    std::string clean;
    for (const char c : name) {
        const unsigned char byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || c == '"' || c == '\\') {
            continue;
        }
        clean.push_back(c);
    }
    TrimSpaces(clean);
    size_t chars = 0;
    for (size_t i = 0; i < clean.size(); ++i) {
        if ((static_cast<unsigned char>(clean[i]) & 0xc0) != 0x80 && ++chars > 24) {
            clean.resize(i);
            TrimSpaces(clean);
            break;
        }
    }
    return clean;
}
