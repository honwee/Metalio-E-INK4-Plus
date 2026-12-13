#pragma once

#include <lvgl.h>
#include "ui/common/widgets/hotspot_ui.h"

// 个人热点设置页（设置 → 蜂窝网络 → 个人热点）。
class HotspotScreen {
public:
    /** @brief 创建个人热点页面 */
    static lv_obj_t* Create();
};

/**
 * @brief 在蜂窝网络设置页的列表分组里追加「个人热点」入口行，右侧显示开关状态
 * @note 行删除时自动停止刷新；不支持热点的设备不追加，返回空。
 */
lv_obj_t* HotspotSettingsAppendEntry(lv_obj_t* list);
