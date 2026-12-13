#include <lvgl.h>
#include "ui/home/home_hero_priv.h"
#include "assets/lang_config.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/rendering/home_icon_source.h"
#include "ui/common/drawing/ui_theme.h"

void HomeHero_BuildClassicUi(lv_obj_t* parent, lv_coord_t y_offset) {
    lv_obj_t* box = lv_obj_create(parent);
    HomeHero_State().root = box;
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, LV_HOR_RES - 2 * kSidePad);
    lv_obj_set_height(box, LV_SIZE_CONTENT);
    lv_obj_align(box, LV_ALIGN_TOP_MID, 0, y_offset + kHeroPadTop);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_row(box, kTimeDateGap, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_CLICKABLE);

    HomeHero_State().time_lbl = lv_label_create(box);
    lv_label_set_text(HomeHero_State().time_lbl, "00:00");
    lv_obj_set_style_text_font(HomeHero_State().time_lbl, &font_misans_regular_160_2, 0);
    lv_obj_set_style_text_color(HomeHero_State().time_lbl, UiColorForeground(), 0);
    lv_obj_set_style_text_align(HomeHero_State().time_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_clear_flag(HomeHero_State().time_lbl, LV_OBJ_FLAG_CLICKABLE);

    // 居中成组：日期 | 竖线 | 天气，用 pad_column 控与竖线边距（勿 SPACE_BETWEEN 拉满宽）
    lv_obj_t* meta_row = lv_obj_create(box);
    lv_obj_remove_style_all(meta_row);
    lv_obj_set_width(meta_row, LV_SIZE_CONTENT);
    lv_obj_set_height(meta_row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(meta_row, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(meta_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(meta_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(meta_row, kMetaGap, 0);
    lv_obj_clear_flag(meta_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(meta_row, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* date_row = lv_obj_create(meta_row);
    lv_obj_remove_style_all(date_row);
    lv_obj_set_size(date_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(date_row, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(date_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(date_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(date_row, kCalendarGap, 0);
    lv_obj_clear_flag(date_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(date_row, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* cal_icon = lv_image_create(date_row);
    lv_image_set_src(cal_icon, HomeIconSource("A:ic_s_standby_calendar.spng"));
    lv_obj_set_size(cal_icon, kCalendarIconW, kCalendarIconH);
    lv_image_set_inner_align(cal_icon, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_clear_flag(cal_icon, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* date_col = lv_obj_create(date_row);
    lv_obj_remove_style_all(date_col);
    lv_obj_set_size(date_col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(date_col, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(date_col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(date_col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(date_col, 4, 0);
    lv_obj_clear_flag(date_col, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(date_col, LV_OBJ_FLAG_CLICKABLE);

    const lv_font_t* wfont = HomeHero_WeatherFont();
    HomeHero_State().date_lbl = lv_label_create(date_col);
    lv_label_set_text(HomeHero_State().date_lbl, LangString_HOME_DATE_PLACEHOLDER);
    lv_obj_set_style_text_font(HomeHero_State().date_lbl, wfont, 0);
    lv_obj_set_style_text_color(HomeHero_State().date_lbl, UiColorForeground(), 0);
    lv_obj_set_style_text_align(HomeHero_State().date_lbl, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_clear_flag(HomeHero_State().date_lbl, LV_OBJ_FLAG_CLICKABLE);

    HomeHero_State().lunar_lbl = lv_label_create(date_col);
    lv_label_set_text(HomeHero_State().lunar_lbl, "");
    lv_obj_set_style_text_font(HomeHero_State().lunar_lbl, wfont, 0);
    lv_obj_set_style_text_color(HomeHero_State().lunar_lbl, UiColorForeground(), 0);
    lv_obj_set_style_text_align(HomeHero_State().lunar_lbl, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_clear_flag(HomeHero_State().lunar_lbl, LV_OBJ_FLAG_CLICKABLE);

    HomeHero_State().meta_split = lv_obj_create(meta_row);
    lv_obj_remove_style_all(HomeHero_State().meta_split);
    lv_obj_set_size(HomeHero_State().meta_split, kMetaSplitW, kWeatherIcon);
    lv_obj_set_style_bg_color(HomeHero_State().meta_split, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(HomeHero_State().meta_split, LV_OPA_COVER, 0);
    lv_obj_clear_flag(HomeHero_State().meta_split, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(HomeHero_State().meta_split, LV_OBJ_FLAG_HIDDEN);

    HomeHero_State().weather_row = lv_obj_create(meta_row);
    lv_obj_remove_style_all(HomeHero_State().weather_row);
    lv_obj_set_size(HomeHero_State().weather_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(HomeHero_State().weather_row, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(HomeHero_State().weather_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(HomeHero_State().weather_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(HomeHero_State().weather_row, kWeatherGap, 0);
    lv_obj_clear_flag(HomeHero_State().weather_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(HomeHero_State().weather_row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(HomeHero_State().weather_row, LV_OBJ_FLAG_HIDDEN);

    HomeHero_State().weather_icon = lv_image_create(HomeHero_State().weather_row);
    lv_obj_set_size(HomeHero_State().weather_icon, kWeatherIcon, kWeatherIcon);
    lv_image_set_inner_align(HomeHero_State().weather_icon, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_clear_flag(HomeHero_State().weather_icon, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* meta = lv_obj_create(HomeHero_State().weather_row);
    lv_obj_remove_style_all(meta);
    lv_obj_set_size(meta, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(meta, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(meta, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(meta, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(meta, 4, 0);
    lv_obj_clear_flag(meta, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(meta, LV_OBJ_FLAG_CLICKABLE);

    HomeHero_State().weather_text = lv_label_create(meta);
    lv_label_set_text(HomeHero_State().weather_text, "");
    lv_obj_set_style_text_font(HomeHero_State().weather_text, wfont, 0);
    lv_obj_set_style_text_color(HomeHero_State().weather_text, UiColorForeground(), 0);
    lv_obj_clear_flag(HomeHero_State().weather_text, LV_OBJ_FLAG_CLICKABLE);

    HomeHero_State().weather_temp = lv_label_create(meta);
    lv_label_set_text(HomeHero_State().weather_temp, "");
    lv_obj_set_style_text_font(HomeHero_State().weather_temp, wfont, 0);
    lv_obj_set_style_text_color(HomeHero_State().weather_temp, UiColorForeground(), 0);
    lv_obj_clear_flag(HomeHero_State().weather_temp, LV_OBJ_FLAG_CLICKABLE);
}
