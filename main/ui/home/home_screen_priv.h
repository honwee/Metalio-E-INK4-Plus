#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>
#include <lvgl.h>
#include "ui/home/home_screen.h"
#include "ui/application_ui.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/display_orient.h"
#include "config.h"
#include "ui/common/widgets/screen_common.h"

// 下列 px 源值对齐 397 home_screen.cc，经 UiSx/UiSy 映射到 470 可绘区
// 顶栏高度一律用 ScreenCreateStatusBar，勿另设 HOME_STATUS_BAR_H
constexpr lv_coord_t HOME_APPS_PAD_TOP = UiSy(16);
constexpr lv_coord_t HOME_APPS_PAD_BOT = UiSy(16);
constexpr lv_coord_t HOME_APP_CARD_MARGIN_H = UiSx(38);
constexpr lv_coord_t HOME_APP_CARD_GAP_COL = UiSx(28);
constexpr lv_coord_t HOME_APP_CARD_GAP_ROW = UiSy(41);

// 三列铺满可绘宽（与 397 上 38/116/28 铺满 480 同构）
static inline lv_coord_t HomeAppCardWidth() {
    return (DisplayUiContentW() - 2 * HOME_APP_CARD_MARGIN_H - 2 * HOME_APP_CARD_GAP_COL) / 3;
}
constexpr lv_coord_t HOME_APP_CARD_H = UiSy(136);
constexpr lv_coord_t HOME_APP_CARD_ICON_PAD_TOP = UiSy(10);
constexpr lv_coord_t HOME_APP_CARD_NAME_PAD_BOT = UiSy(10);

static inline int HomeAppIconEdge(lv_coord_t card_height, lv_coord_t name_height) {
    return std::max<int>(1, std::min<int>(HomeAppCardWidth() - UiSx(16),
                                        card_height - name_height - HOME_APP_CARD_NAME_PAD_BOT -
                                            HOME_APP_CARD_ICON_PAD_TOP - UiSy(8)));
}

constexpr lv_coord_t HOME_PAGE_INDICATOR_H = UiSy(36);
#define HOME_APPS_VISIBLE_ROWS 2  // 每页 3 列 × 2 行
static_assert(BOARD_HOME_STYLE_DEFAULT == HomeScreen::kCardStyleWhite ||
              BOARD_HOME_STYLE_DEFAULT == HomeScreen::kCardStylePixel);

#define HOME_APP_CARD_STYLE_DEFAULT BOARD_HOME_STYLE_DEFAULT  // 默认首页主题，由板级配置维护

constexpr const char* TAG = "HomeScreen";
constexpr const char* kScreenId = "home";
constexpr lv_coord_t kCardRadius = UiSx(20);
constexpr int kColsPerRow = 3;
constexpr int kRowsPerPage = HOME_APPS_VISIBLE_ROWS;
constexpr int kAppsPerPage = kColsPerRow * kRowsPerPage;

struct AppEntry {
    const char* icon_path;
    lv_obj_t* (*create)();
    UiAppId builtin_id = UiAppId::None; // 内置应用经统一入口打开，保留独立页面快捷入口
};

extern std::vector<AppEntry> kApps;
extern int kTotalApps;

/** @brief 按当前语言获取内置应用名 */
const char* Home_AppLabel(const AppEntry& entry);
extern lv_obj_t* Home_apps;
extern lv_obj_t* Home_page_lbl;
extern lv_obj_t* Home_scr;
extern int Home_page;
extern int Home_card_style;
extern bool Home_card_style_ready;

/** @brief 创建经典布局应用格 */
lv_obj_t* Home_CreateAppCell(lv_obj_t* parent, const AppEntry& entry);
