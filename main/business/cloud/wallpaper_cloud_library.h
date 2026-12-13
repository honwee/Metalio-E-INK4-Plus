#pragma once

#include <string>

/** @brief 列表标题：imageName_originalFilename */
std::string FormatWallpaperItemTitle(const std::string& image_name, const std::string& original_filename);

/** @brief 读取壁纸旁路元数据 */
bool ReadWallpaperMeta(const char* wallpaper_path, std::string& image_name_out, std::string& original_filename_out);

/** @brief 写入壁纸旁路元数据 */
bool WriteWallpaperMeta(const char* wallpaper_path, const std::string& image_name,
                        const std::string& original_filename);
