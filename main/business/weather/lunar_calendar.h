#pragma once
#include <cstddef>

/**
 * 本地农历换算（1900-01-31 ～ 2099-12-31），查表法，纯计算，可在主机上单测。
 * 原来日期行的农历由云端天气接口一并给出；改用 Open-Meteo 后在本地算，不依赖网络。
 */

struct LunarDate {
    int year = 0;   // 农历年（与公历年号对齐，正月初一起算）
    int month = 0;  // 1..12
    int day = 0;    // 1..30
    bool leap = false;
};

/** @brief 公历转农历；超出范围或日期不合法返回 false。 */
bool LunarFromSolar(int year, int month, int day, LunarDate& out);

/** @brief 格式化成「冬月初五」「闰四月初一」「正月十五」；超出范围返回 false 并写空串。 */
bool LunarFormatDate(int year, int month, int day, char* out, size_t capacity);
