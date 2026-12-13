#pragma once

#include <lvgl.h>
#include <string>

// VoWiFi 管理页（设置 → 蜂窝网络 → VoWiFi；电话应用顶部状态行点进同一页面）。
class VowifiScreen {
public:
    static lv_obj_t* Create();
};

/** @brief 在蜂窝网络设置页的列表分组里追加「VoWiFi」入口行（右侧显示简短状态，行删除时停止刷新） */
lv_obj_t* VowifiSettingsAppendEntry(lv_obj_t* list);

/** @brief 电话页顶部一行的文字，如「VoWiFi：已连接中继」「VoWiFi：已注册 · +44 …」 */
std::string VowifiPhoneStatusText();

/** @brief 是否显示 VoWiFi 入口（有蜂窝硬件的板） */
bool VowifiUiAvailable();
