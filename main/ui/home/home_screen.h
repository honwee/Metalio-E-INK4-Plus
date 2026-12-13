#pragma once

#include "lvgl.h"

// 首页：状态栏 + Hero + 应用宫格；支持白底与像素两种样式。
class HomeScreen {
public:
    // 1 灰底、2 描边、3 斜切已移除，数值保留不复用；读到旧值回落为白底
    static constexpr int kCardStyleWhite = 0;
    static constexpr int kCardStylePixel = 4;  // 像素视界

    /** @brief 创建首页 */
    static lv_obj_t* Create();

    /** @brief 异步返回首页第一页；已在首页时仅切换应用页，投递成功返回 true。 */
    static bool GoToFirstPage();

    /** @brief 读取首页卡片样式；已移除的旧样式及非法值回落到白底 */
    static int LoadCardStyle();

    /** @brief 更新首页卡片样式并请求后台保存；写入失败保留 RAM 状态，后续请求可重试 */
    static void SaveCardStyle(int style);
};
