#pragma once

#include "lvgl.h"

// 首页（设计方向 C）：状态栏 + 时钟/日期/点阵插画 + 天气农历行 + Muse 卡片 + 一页三列应用格 + 底部网点地平线。
class HomeScreen {
public:
    /** @brief 创建首页 */
    static lv_obj_t* Create();
};
