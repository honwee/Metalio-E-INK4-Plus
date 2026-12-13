#pragma once

#include <string>
#include "cloudzao_endpoints.h"

inline const char* const kApiHost = cloudzao_host;
inline const char* const kApiWeatherLatest = cloudzao_path_weather_latest;
inline const char* const kApiPushResourcesNext = cloudzao_path_push_resources_next;
inline const char* const kApiPushResources = cloudzao_path_push_resources;

// Return empty string when host or path is unavailable.
inline std::string ApiUrl(const char* path, const char* host = kApiHost) {
    if (host == nullptr || host[0] == '\0' || path == nullptr || path[0] == '\0') {
        return std::string();
    }
    return std::string(host) + path;
}

inline std::string ApiWeatherLatestUrl() {
    return ApiUrl(kApiWeatherLatest);
}

inline std::string ApiPushResourcesNextUrl() {
    return ApiUrl(kApiPushResourcesNext, cloudzao_push_resources_host);
}

inline std::string ApiPushResourcesUrl() {
    return ApiUrl(kApiPushResources, cloudzao_push_resources_host);
}
