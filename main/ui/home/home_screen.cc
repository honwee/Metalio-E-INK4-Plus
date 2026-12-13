#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <esp_log.h>
#include "sdkconfig.h"
#include "assets/lang_config.h"
#include "ui/home/home_screen_priv.h"
#include "ui/home/home_hero.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_text.h"
#include "ui/common/widgets/ui_c_style.h"

std::vector<AppEntry> kApps;
lv_obj_t* Home_scr = nullptr;

static void Home_BuildApps() {
    kApps.clear();
    // 首页顺序：Muse、阅读、电话 / eSIM、听记、遥控器、设置（无蜂窝硬件时没有电话）
    auto add = [](UiAppId id) {
        const auto info = UiGetAppInfo(id);
        if (info.name != nullptr) {
            kApps.push_back(AppEntry{info.icon_path, id});
        }
    };
    add(UiAppId::Muse);
    add(UiAppId::Book);
    #if BOARD_HAS_CELLULAR_VOICE && !CONFIG_PRODUCT_GLOBAL
    add(UiAppId::Phone);
    #endif
    add(UiAppId::Esim);
    add(UiAppId::Minutes);
    add(UiAppId::Remote);
    add(UiAppId::Settings);
}

static void Home_LaunchAppAsync(void* user_data) {
    const auto id = static_cast<UiAppId>(reinterpret_cast<intptr_t>(user_data));
    ESP_LOGI(TAG, "launch app=%d", static_cast<int>(id));
    UiOpenApp(id);
}

static void Home_OnAppClicked(lv_event_t* e) {
    // 事件回调里删当前屏不安全，延后一拍再切（与返回键一致）
    lv_async_call(Home_LaunchAppAsync, lv_event_get_user_data(e));
}

// 圆角细线方卡：图标在上、名称在下，整卡为点击热区
static void Home_CreateAppCell(lv_obj_t* parent, const AppEntry& entry, lv_coord_t x, lv_coord_t y, lv_coord_t w,
                               lv_coord_t h) {
    lv_obj_t* cell = UiCCreateCard(parent);
    lv_obj_set_size(cell, w, h);
    lv_obj_set_pos(cell, x, y);
    lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(cell);
    lv_obj_add_event_cb(cell, Home_OnAppClicked, LV_EVENT_CLICKED,
                        reinterpret_cast<void*>(static_cast<intptr_t>(entry.builtin_id)));

    const lv_font_t* font = UiFont(UiFontRole::Emphasis);
    const lv_coord_t inner_h = h - 2 * kUiCBorder;
    const lv_coord_t gap = UiSy(4);
    const lv_coord_t icon_edge = std::min<lv_coord_t>(kHomeAppIconEdge, inner_h - font->line_height - gap - UiSy(8));
    const lv_coord_t group_h = icon_edge + gap + font->line_height;
    const lv_coord_t top = (inner_h - group_h) / 2;
    lv_obj_t* icon = UiCCreateIcon(cell, entry.icon_path, icon_edge);
    lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, top);

    const auto info = UiGetAppInfo(entry.builtin_id);
    lv_obj_t* name = lv_label_create(cell);
    lv_label_set_text(name, info.name != nullptr ? info.name : "");
    lv_obj_set_style_text_font(name, font, 0);
    lv_obj_set_style_text_color(name, UiColorForeground(), 0);
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    ScreenFitLabel(name, w - 2 * kUiCBorder - UiSx(8), font->line_height, font);
    lv_obj_align(name, LV_ALIGN_TOP_MID, 0, top + icon_edge + gap);
    lv_obj_clear_flag(name, LV_OBJ_FLAG_CLICKABLE);
}

// 全部应用一页放下：三列，行高按剩余空间伸缩（最高为正方形，余量均分到行间）
static void Home_CreateAppGrid(lv_obj_t* scr, lv_coord_t top, lv_coord_t bottom) {
    const int count = static_cast<int>(kApps.size());
    if (count == 0) {
        return;
    }
    const int rows = (count + kHomeAppCols - 1) / kHomeAppCols;
    const lv_coord_t inner_w = LV_HOR_RES - 2 * kHomeMargin;
    const lv_coord_t cell_w = (inner_w - (kHomeAppCols - 1) * kHomeAppGapCol) / kHomeAppCols;
    const lv_coord_t available = std::max<lv_coord_t>(rows, bottom - top - (rows - 1) * kHomeAppGapRow);
    // 卡片最高拉到正方形；多出来的高度平均分给网格上方和各行之间，避免底部留出一大块空白
    const lv_coord_t cell_h = std::min<lv_coord_t>(cell_w, available / rows);
    const lv_coord_t spare = std::max<lv_coord_t>(0, available - rows * cell_h);
    const lv_coord_t extra = spare / (rows + 1);
    const lv_coord_t row_gap = kHomeAppGapRow + extra;
    const lv_coord_t grid_top = top + extra;
    for (int i = 0; i < count; ++i) {
        const int row = i / kHomeAppCols;
        const int col = i % kHomeAppCols;
        Home_CreateAppCell(scr, kApps[i], kHomeMargin + col * (cell_w + kHomeAppGapCol),
                           grid_top + row * (cell_h + row_gap), cell_w, cell_h);
    }
    ESP_LOGI(TAG, "layout apps=%d rows=%d cell=%dx%d top=%d", count, rows, static_cast<int>(cell_w),
             static_cast<int>(cell_h), static_cast<int>(top));
}

// 底部网点地平线 + 右侧小芽
static void Home_CreateGround(lv_obj_t* scr) {
    lv_obj_t* horizon = UiCCreateArt(scr, "A:ic_app_home_deco_horizon.spng");
    lv_obj_align(horizon, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_t* sprout = UiCCreateArt(scr, "A:ic_app_home_ui_sprout.spng");
    lv_obj_align(sprout, LV_ALIGN_BOTTOM_RIGHT, -kHomeMargin - UiSx(24), -kHomeHorizonH / 2 + UiSy(4));
}

static bool Home_OnVkKey(const char* key) {
    // 首页只有一页：翻页键与 Home 键在首页上不做事，也不触发默认返回
    return key != nullptr && (std::strcmp(key, "vk_home") == 0 || std::strcmp(key, "vk_prev") == 0 ||
                              std::strcmp(key, "vk_next") == 0);
}

static bool Home_OnPageKey(const char*, bool) {
    return true;
}

static void Home_OnHomeDeleted(lv_event_t* e) {
    // ScreenLoadReplace 会 async 删旧屏；勿清掉新首页的指针
    if (lv_event_get_target(e) != Home_scr) {
        return;
    }
    HomeHero_Teardown();
    Home_scr = nullptr;
}

lv_obj_t* HomeScreen::Create() {
    if (kApps.empty()) {
        Home_BuildApps();
    }
    lv_obj_t* scr = lv_obj_create(nullptr);
    Home_scr = scr;
    lv_obj_set_style_bg_color(scr, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(scr, UiFont(), 0);
    lv_obj_set_style_text_color(scr, UiColorForeground(), 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    // 点缀插画放最底层，卡片与文字压在上面
    Home_CreateGround(scr);
    EpdStatusBar status = ScreenCreateStatusBar(scr);
    const lv_coord_t hero_bottom = HomeHero_Mount(scr, status.height);
    HomeHero_Start();
    Home_CreateAppGrid(scr, hero_bottom + kHomeSectionGap + UiSy(2), LV_VER_RES - kHomeHorizonH / 2);

    lv_obj_add_event_cb(scr, Home_OnHomeDeleted, LV_EVENT_DELETE, nullptr);
    ScreenSetIsHome(true);
    VkKeyScreenDesc keys{HomeScreen::Create, Home_OnVkKey};
    keys.on_key_long_press = [](const char* key) { return key != nullptr && std::strcmp(key, "vk_home") == 0; };
    keys.on_page_key = Home_OnPageKey;
    VkKey_AttachScreen(scr, kScreenId, keys);
    return scr;
}
