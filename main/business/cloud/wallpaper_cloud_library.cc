#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <cJSON.h>
#include <esp_log.h>
#include "infra/storage/file_write.h"
#include "business/cloud/wallpaper_cloud_library.h"
#include "infra/storage/sd_data_layout.h"

static constexpr const char* TAG = "WpCloud";

static std::string SanitizeFilename(std::string file) {
    if (!file.empty()) {
        const size_t slash = file.find_last_of("/\\");
        if (slash != std::string::npos) {
            file = file.substr(slash + 1);
        }
    }
    if (file.empty() || file == "." || file == "..") {
        return {};
    }
    return file;
}

static std::string BasenameOfPath(const std::string& path) {
    return SanitizeFilename(path);
}

static std::string StemWithoutExt(const std::string& name) {
    const size_t dot = name.find_last_of('.');
    if (dot == 0 || dot == std::string::npos) {
        return name;
    }
    return name.substr(0, dot);
}

static std::string MetaPathFor(const char* wallpaper_path) {
    if (wallpaper_path == nullptr || wallpaper_path[0] == '\0') {
        return {};
    }
    return SdDataWallpaperMetaPath(wallpaper_path);
}

std::string FormatWallpaperItemTitle(const std::string& image_name, const std::string& original_filename) {
    std::string orig = BasenameOfPath(original_filename);
    std::string img = image_name;
    if (img.empty() && !orig.empty()) {
        img = StemWithoutExt(orig);
    }
    if (orig.empty() && !img.empty()) {
        orig = img;
    }
    if (img.empty()) {
        return orig;
    }
    if (orig.empty()) {
        return img;
    }
    if (img == orig || img == StemWithoutExt(orig)) {
        return img;
    }
    return img + "_" + orig;
}

bool ReadWallpaperMeta(const char* wallpaper_path, std::string& image_name_out,
                       std::string& original_filename_out) try {
    image_name_out.clear();
    original_filename_out.clear();
    const std::string meta_path = MetaPathFor(wallpaper_path);
    if (meta_path.empty()) {
        return false;
    }
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(meta_path.c_str(), "rb"), fclose);
    if (!file) {
        if (errno != ENOENT) {
            ESP_LOGW(TAG, "metadata read failed stage=open errno=%d", errno);
        }
        return false;
    }
    if (fseek(file.get(), 0, SEEK_END) != 0) {
        ESP_LOGW(TAG, "metadata read failed stage=seek errno=%d", errno);
        return false;
    }
    const long size = ftell(file.get());
    if (size <= 0 || size > 4096) {
        return false;
    }
    std::rewind(file.get());
    std::string body(static_cast<size_t>(size), '\0');
    if (fread(body.data(), 1, body.size(), file.get()) != body.size()) {
        ESP_LOGW(TAG, "metadata read failed stage=read errno=%d", errno);
        return false;
    }
    file.reset();
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body.c_str()), cJSON_Delete);
    if (!cJSON_IsObject(root.get())) {
        return false;
    }
    const auto* image_name = cJSON_GetObjectItemCaseSensitive(root.get(), "imageName");
    const auto* original_filename = cJSON_GetObjectItemCaseSensitive(root.get(), "originalFilename");
    if (cJSON_IsString(image_name) && image_name->valuestring != nullptr) {
        image_name_out = image_name->valuestring;
    }
    if (cJSON_IsString(original_filename) && original_filename->valuestring != nullptr) {
        original_filename_out = original_filename->valuestring;
    }
    return !image_name_out.empty() || !original_filename_out.empty();
} catch (const std::bad_alloc&) {
    image_name_out.clear();
    original_filename_out.clear();
    ESP_LOGW(TAG, "metadata read failed stage=allocate; using filename");
    return false;
}

bool WriteWallpaperMeta(const char* wallpaper_path, const std::string& image_name,
                        const std::string& original_filename) try {
    const std::string meta_path = MetaPathFor(wallpaper_path);
    if (meta_path.empty()) {
        return false;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
    if (!root || (!image_name.empty() && !cJSON_AddStringToObject(root.get(), "imageName", image_name.c_str()))) {
        ESP_LOGE(TAG, "metadata write failed stage=create_json");
        return false;
    }
    std::string original = BasenameOfPath(original_filename);
    if (original.empty()) {
        original = original_filename;
    }
    if (!original.empty() && !cJSON_AddStringToObject(root.get(), "originalFilename", original.c_str())) {
        ESP_LOGE(TAG, "metadata write failed stage=add_filename");
        return false;
    }
    std::unique_ptr<char, decltype(&cJSON_free)> printed(cJSON_PrintUnformatted(root.get()), cJSON_free);
    if (!printed) {
        ESP_LOGE(TAG, "metadata write failed stage=serialize");
        return false;
    }
    return WriteFileAtomic(meta_path.c_str(), reinterpret_cast<const uint8_t*>(printed.get()),
                           std::strlen(printed.get()));
} catch (const std::bad_alloc&) {
    ESP_LOGE(TAG, "metadata write failed stage=allocate");
    return false;
}
