#pragma once

#include <string>
#include "cloudzao_endpoints.h"

inline const char* const kApiDefaultAppStoreUrl = cloudzao_app_store_url;
inline const char* const kApiHost = cloudzao_host;
inline const char* const kApiDefaultOtaUrl = cloudzao_ota_url;
inline const char* const kApiBookToolsUrl = cloudzao_book_tools_url;

inline const char* const kApiAsrTranscribe = cloudzao_path_asr_transcribe;
inline const char* const kApiWeatherLatest = cloudzao_path_weather_latest;
inline const char* const kApiDeviceSettingsTts = cloudzao_path_device_settings_tts;
inline const char* const kApiPushResourcesNext = cloudzao_path_push_resources_next;
inline const char* const kApiPushResources = cloudzao_path_push_resources;
inline const char* const kApiVisionUpload = cloudzao_path_vision_upload;

inline std::string ApiDeviceLogsUploadUrl(const std::string& mac_id) {
    if (!cloudzao_log_upload_host[0] || !cloudzao_path_device_logs[0] || mac_id.empty()) {
        return {};
    }
    return std::string(cloudzao_log_upload_host) + cloudzao_path_device_logs + "?mac_id=" + mac_id;
}

// Host is configured; blank open-source builds leave it empty.
inline bool ApiHasHost() {
    return kApiHost[0] != '\0';
}

// OTA URL is set when available.
inline bool ApiHasDefaultOtaUrl() {
    return kApiDefaultOtaUrl[0] != '\0';
}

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

inline std::string ApiDeviceSettingsTtsUrl() {
    return ApiUrl(kApiDeviceSettingsTts);
}

inline std::string ApiPushResourcesNextUrl() {
    return ApiUrl(kApiPushResourcesNext, cloudzao_push_resources_host);
}

inline std::string ApiPushResourcesUrl() {
    return ApiUrl(kApiPushResources, cloudzao_push_resources_host);
}

inline std::string ApiVisionUploadUrl() {
    if (!cloudzao_vision_upload_host[0] || !kApiVisionUpload[0]) {
        return {};
    }
    return std::string(cloudzao_vision_upload_host) + kApiVisionUpload;
}
