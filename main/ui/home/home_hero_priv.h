#pragma once

#include <cstdint>
#include <lvgl.h>
#include "ui/home/home_hero.h"
#include "ui/common/drawing/ui_scale.h"

LV_FONT_DECLARE(font_misans_bold_clock);

constexpr lv_coord_t kHeroWeatherIcon = UiSx(32);   // 天气图标边长（约 45px）
constexpr lv_coord_t kHeroRowH = UiSy(34);          // 天气农历行高度
constexpr lv_coord_t kHeroMuseCardH = UiSy(78);     // Muse 卡片高度
constexpr uint32_t kHeroTickMs = 1000;              // 时钟与 Muse 摘要轮询周期；文字不变不重绘

struct HomeHeroUiState {
    lv_obj_t* art = nullptr;             // 右上网点插画
    int8_t scene = -1;                   // 插画当前显示的变体序号；-1 = 还没设过
    char weather_code[8] = {};           // 最近一次天气现象码；空 = 没有天气数据
    lv_obj_t* time_lbl = nullptr;
    lv_obj_t* date_lbl = nullptr;
    lv_obj_t* weather_icon = nullptr;
    lv_obj_t* weather_lbl = nullptr;
    lv_obj_t* split = nullptr;
    lv_obj_t* lunar_lbl = nullptr;
    lv_obj_t* muse_title = nullptr;
    lv_obj_t* muse_summary = nullptr;
    lv_timer_t* timer = nullptr;
    uint32_t muse_version = UINT32_MAX;  // 已显示的收件箱版本
    char last_time[8] = {};
    char last_date[64] = {};
};

/** @brief 取 HomeHero UI 状态 */
HomeHeroUiState& HomeHero_State();
