#pragma once

#include <vector>
#include <lvgl.h>
#include "ui/home/home_screen.h"
#include "ui/application_ui.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/widgets/ui_c_style.h"

// 首页版式（逻辑竖屏约 680×1212）；源值按 397 逻辑尺寸经 UiSx/UiSy 换算
constexpr const char* TAG = "HomeScreen";
constexpr const char* kScreenId = "home";
constexpr lv_coord_t kHomeMargin = kUiCMargin;           // 左右留白
constexpr lv_coord_t kHomeHeroTop = UiSy(12);            // 状态栏到时钟的距离
constexpr lv_coord_t kHomeSectionGap = UiSy(14);         // 各区块之间的竖向间距
constexpr lv_coord_t kHomeAppGapCol = UiSx(12);          // 应用格列间距
constexpr lv_coord_t kHomeAppGapRow = UiSy(10);          // 应用格行间距
constexpr lv_coord_t kHomeAppCardMaxH = UiSy(124);       // 应用格最大高度
constexpr lv_coord_t kHomeAppIconEdge = 72;              // 应用图标（原像素 72px）
constexpr lv_coord_t kHomeHorizonH = 88;                 // 底部网点地平线图高度
constexpr int kHomeAppCols = 3;                          // 三列，一页放下全部应用

struct AppEntry {
    const char* icon_path;
    UiAppId builtin_id = UiAppId::None;
};

extern std::vector<AppEntry> kApps;
extern lv_obj_t* Home_scr;
