#pragma once

#include <cstddef>
#include <cstdint>
#include <lvgl.h>
#include "ui/home/home_hero.h"
#include "ui/common/widgets/weather_view.h"
#include "ui/common/drawing/ui_scale.h"

LV_FONT_DECLARE(font_misans_regular_160_2);

constexpr const char* TAG = "HomeHero";
// 源值对齐 397 home_hero；经 UiSx/UiSy 同比例到 470
constexpr lv_coord_t kHeroPadTop = UiSy(20);
constexpr lv_coord_t kTimeDateGap = UiSy(24);
constexpr lv_coord_t kSidePad = UiSx(28);
constexpr lv_coord_t kMetaGap = UiSx(16);
constexpr lv_coord_t kMetaSplitW = UiSx(2);
constexpr lv_coord_t kWeatherIcon = UiSx(70);
constexpr lv_coord_t kWeatherGap = UiSx(12);
constexpr lv_coord_t kCalendarIconW = UiSx(62);
constexpr lv_coord_t kCalendarIconH = UiSy(59);
constexpr lv_coord_t kCalendarGap = UiSx(12);
constexpr uint32_t kClockTickMs = 1000;

struct HomeHeroUiState {
    lv_obj_t* root = nullptr;
    lv_obj_t* time_lbl = nullptr;
    lv_obj_t* date_lbl = nullptr;
    lv_obj_t* lunar_lbl = nullptr;
    lv_obj_t* meta_split = nullptr;
    lv_obj_t* weather_row = nullptr;
    lv_obj_t* weather_icon = nullptr;
    lv_obj_t* weather_text = nullptr;
    lv_obj_t* weather_temp = nullptr;
    lv_timer_t* timer = nullptr;
    char last_time[8] = {};
    char last_date[48] = {};
    char last_lunar[24] = {};
};

/** @brief 取 HomeHero UI 状态 */
HomeHeroUiState& HomeHero_State();
extern bool HomeHero_alive;  // Hero 是否存活

/** @brief 天气文案字体 */
const lv_font_t* HomeHero_WeatherFont();

/** @brief 格式化经典时钟日期串 */
void HomeHero_FormatClassicClock(char* time_buf, size_t time_len, char* date_buf, size_t date_len);

/** @brief 刷新时钟显示 */
void HomeHero_RefreshClock(bool force);

/** @brief 用天气快照填充控件 */
void HomeHero_FillWeatherWidgets(const WeatherUiView& snap);

/** @brief 应用天气 UI */
void HomeHero_ApplyWeatherUi();

/** @brief 天气变更监听回调 */
void HomeHero_OnWeatherListener();

/** @brief 时钟定时器回调 */
void HomeHero_OnClockTimer(lv_timer_t* timer);

/** @brief 构建经典 Hero UI */
void HomeHero_BuildClassicUi(lv_obj_t* parent, lv_coord_t y_offset);
