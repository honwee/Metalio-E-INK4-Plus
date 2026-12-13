#pragma once

#include "lvgl.h"

// 传输页：模拟 U 盘。
class CloudScreen {
public:
    /** @brief 创建传输页 */
    static lv_obj_t* Create();
};
