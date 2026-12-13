#pragma once

#include "lvgl.h"

// 首页上半区（设计方向 C）：大号粗体时钟 + 日期、右侧点阵山丘插画（随天气与昼夜换图）、天气农历行、Muse 卡片。

/**
 * @brief 在 parent（首页屏幕）上挂载上半区；可重复调用，内部会先 teardown 再重建。
 * @param top 状态栏下沿
 * @return 上半区最后一个控件（Muse 卡片）的下沿 y
 */
lv_coord_t HomeHero_Mount(lv_obj_t* parent, lv_coord_t top);

/** @brief 启动时钟/天气/Muse 更新和 listener，需在 Mount 后调用。 */
void HomeHero_Start();

/** @brief 停止 timer 和 listener，可重复调用。 */
void HomeHero_Stop();

/** @brief 释放 UI 资源，适用于首页删除或重建前。 */
void HomeHero_Teardown();
