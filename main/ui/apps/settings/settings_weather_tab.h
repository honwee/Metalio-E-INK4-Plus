#pragma once

#include <cstddef>
#include <lvgl.h>

/** @brief 构建设置→天气页（当前城市与状态、搜索城市、常用城市、清除） */
void SettingsWeatherTab_Build(lv_obj_t* page);

/** @brief 重置天气页：收起键盘，丢弃还没回来的搜索结果 */
void SettingsWeatherTab_Reset();

/** @brief 返回：先收键盘，再从搜索子页回到主视图；已处理时返回 true */
bool SettingsWeatherTab_Back();

/** @brief 页面周期刷新（设置页 update 里调用）：位置或状态变化时只改对应文字 */
void SettingsWeatherTab_Refresh();

/** @brief 设置首页「天气」行右侧的摘要：城市名或「未设置」 */
const char* SettingsWeatherTab_Summary(char* out, size_t capacity);
