#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <esp_log.h>
#include <lvgl.h>
#include "assets/lang_config.h"
#include "business/muse/muse_brief.h"
#include "business/muse/muse_briefs.h"
#include "business/muse/muse_inbox.h"
#include "ui/application_ui.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/rendering/home_icon_source.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/widgets/ui_c_style.h"
#include "ui/common/widgets/weather_scene.h"
#include "ui/common/widgets/weather_view.h"
#include "ui/home/home_hero_priv.h"
#include "ui/home/home_screen_priv.h"

static const char* kHeroTag = "HomeHero";
static bool s_alive = false;

HomeHeroUiState& HomeHero_State() {
    static HomeHeroUiState s;
    return s;
}

static const char* WeekdayFullName(int wday) {
    switch (wday) {
        case 0: return LangString_HOME_WEEK_SUN;
        case 1: return LangString_HOME_WEEK_MON;
        case 2: return LangString_HOME_WEEK_TUE;
        case 3: return LangString_HOME_WEEK_WED;
        case 4: return LangString_HOME_WEEK_THU;
        case 5: return LangString_HOME_WEEK_FRI;
        case 6: return LangString_HOME_WEEK_SAT;
        default: return "";
    }
}

// 只在首次显示和「是否已对时」变化时记日志，避免逐秒刷屏
static void LogHomeClock(time_t now, const tm& local, bool valid) {
    static int previous = -1;
    if (previous == static_cast<int>(valid)) {
        return;
    }
    previous = valid;
    ESP_LOGI("HomeClock", "system epoch=%lld local=%04d-%02d-%02d %02d:%02d:%02d valid=%d",
             static_cast<long long>(now), local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour,
             local.tm_min, local.tm_sec, valid);
}

static void FormatClock(char* time_buf, size_t time_len, char* date_buf, size_t date_len) {
    time_t now = time(nullptr);
    struct tm tm_info = {};
    const bool valid = localtime_r(&now, &tm_info) != nullptr && tm_info.tm_year >= (2020 - 1900);
    LogHomeClock(now, tm_info, valid);
    if (!valid) {
        std::snprintf(time_buf, time_len, "00:00");
        std::snprintf(date_buf, date_len, "%s", LangString_HOME_DATE_PLACEHOLDER);
        return;
    }
    std::snprintf(time_buf, time_len, "%02d:%02d", tm_info.tm_hour, tm_info.tm_min);
    char day[24];
    std::snprintf(day, sizeof(day), LangString_HOME_C_DATE_FMT, tm_info.tm_mon + 1, tm_info.tm_mday);
    std::snprintf(date_buf, date_len, "%s  %s", day, WeekdayFullName(tm_info.tm_wday));
}

// 时钟每分钟变一次：只有文字变化时才 set_text，墨水屏只刷新时钟（或日期）标签所在区域
static void RefreshClock(bool force) {
    auto& st = HomeHero_State();
    if (!s_alive || st.time_lbl == nullptr || st.date_lbl == nullptr) {
        return;
    }
    char time_str[8];
    char date_str[64];
    FormatClock(time_str, sizeof(time_str), date_str, sizeof(date_str));
    if (force || std::strcmp(time_str, st.last_time) != 0) {
        lv_label_set_text(st.time_lbl, time_str);
        std::snprintf(st.last_time, sizeof(st.last_time), "%s", time_str);
    }
    if (force || std::strcmp(date_str, st.last_date) != 0) {
        lv_label_set_text(st.date_lbl, date_str);
        std::snprintf(st.last_date, sizeof(st.last_date), "%s", date_str);
    }
}

static void SetTextIfChanged(lv_obj_t* label, const char* text) {
    if (label != nullptr && std::strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

// ---- 右上插画随天气与昼夜换图 ----
// 变体（ui/common/widgets/weather_scene.h）与 tools/assets/generate_c_style_assets.py 的 HILLS_SCENES
// 一一对应，同尺寸 1 位蒙版；换图只改这一个图像控件的图源，墨水屏只刷新插画所在矩形。
static const char* const kScenePaths[kWeatherSceneCount] = {
    "A:ic_app_home_deco_hills.spng",          "A:ic_app_home_deco_hills_partly.spng",
    "A:ic_app_home_deco_hills_overcast.spng", "A:ic_app_home_deco_hills_rain.spng",
    "A:ic_app_home_deco_hills_thunder.spng",  "A:ic_app_home_deco_hills_snow.spng",
    "A:ic_app_home_deco_hills_fog.spng",      "A:ic_app_home_deco_hills_night.spng",
    "A:ic_app_home_deco_hills_night_cloudy.spng",
};

static WeatherScene CurrentScene(const char* weather_code) {
    const WeatherScene forced = WeatherSceneOverride();
    return forced != kWeatherSceneAuto ? forced : WeatherSceneFor(weather_code, WeatherSceneIsNight());
}

// 天气变化、昼夜切换或调试强制时只换插画图源；变体没变不动控件
static void RefreshScene() {
    auto& st = HomeHero_State();
    if (!s_alive || st.art == nullptr) {
        return;
    }
    const WeatherScene scene = CurrentScene(st.weather_code);
    if (scene == st.scene) {
        return;
    }
    st.scene = static_cast<int8_t>(scene);
    lv_image_set_src(st.art, HomeIconSource(kScenePaths[scene]));
    ESP_LOGI(kHeroTag, "scene=%s weather=%s forced=%d", WeatherSceneName(scene), st.weather_code,
             WeatherSceneOverride() != kWeatherSceneAuto);
}

static void ApplyWeather() {
    auto& st = HomeHero_State();
    if (!s_alive || st.lunar_lbl == nullptr) {
        return;
    }
    WeatherUiView snap;
    const bool ok = WeatherView_Copy(&snap) && snap.valid;
    std::snprintf(st.weather_code, sizeof(st.weather_code), "%s", ok ? snap.icon_code : "");
    RefreshScene();
    char lunar[32];
    WeatherView_FormatLunarOrWeekday(lunar, sizeof(lunar), snap.lunar);
    SetTextIfChanged(st.lunar_lbl, lunar);
    lv_obj_set_flag(st.weather_lbl, LV_OBJ_FLAG_HIDDEN, !ok);
    lv_obj_set_flag(st.split, LV_OBJ_FLAG_HIDDEN, !ok || lunar[0] == '\0');
    if (!ok) {
        lv_obj_add_flag(st.weather_icon, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    char text[80];
    // 当前气温在前（与待机简报一致），全天范围在后
    if (snap.has_range && snap.has_temp) {
        std::snprintf(text, sizeof(text), "%s %d℃ · %d~%d℃", snap.text, snap.temp, snap.temp_min, snap.temp_max);
    } else if (snap.has_range) {
        std::snprintf(text, sizeof(text), "%s  %d℃ ~ %d℃", snap.text, snap.temp_min, snap.temp_max);
    } else if (snap.has_temp) {
        std::snprintf(text, sizeof(text), "%s  %d℃", snap.text, snap.temp);
    } else {
        std::snprintf(text, sizeof(text), "%s", snap.text);
    }
    SetTextIfChanged(st.weather_lbl, text);
    bool icon = false;
    if (snap.icon_code[0] != '\0') {
        char path[48];
        std::snprintf(path, sizeof(path), "A:ic_s_weather_%s.spng", snap.icon_code);
        icon = HomeIconSetFullSource(st.weather_icon, path);
    }
    lv_obj_set_flag(st.weather_icon, LV_OBJ_FLAG_HIDDEN, !icon);
}

// Muse 卡片：未读数 + 最新一条推送/简报标题；无未读时显示最近一条，再没有就「暂无新消息」
static std::string OneLine(const std::string& text) {
    std::string out;
    out.reserve(text.size() < 160 ? text.size() : 160);
    for (char c : text) {
        if (out.size() >= 160) {
            break;
        }
        out.push_back(c == '\n' || c == '\r' || c == '\t' ? ' ' : c);
    }
    return out;
}

static void RefreshMuse(bool force) {
    auto& st = HomeHero_State();
    if (!s_alive || st.muse_title == nullptr) {
        return;
    }
    const uint32_t version = MuseInboxVersion() ^ (MuseBriefsVersion() << 16);
    if (!force && version == st.muse_version) {
        return;
    }
    st.muse_version = version;
    const unsigned unread = MuseInboxUnreadCount();
    char title[48];
    if (unread > 0) {
        std::snprintf(title, sizeof(title), LangString_HOME_MUSE_UNREAD_FMT, unread);
    } else {
        std::snprintf(title, sizeof(title), "Muse");
    }
    SetTextIfChanged(st.muse_title, title);

    std::string summary;
    if (MuseInboxList list = MuseInboxGet()) {
        MuseMessagePtr pick;
        for (const auto& message : *list) {
            if (message && (unread == 0 || !message->read)) {
                pick = message;
                break;
            }
        }
        if (pick) {
            summary = OneLine(!pick->title.empty() ? pick->title : pick->text);
        }
    }
    if (summary.empty()) {
        if (MuseBriefPtr brief = MuseBriefsLatest()) {
            summary = OneLine(brief->title);
        }
    }
    SetTextIfChanged(st.muse_summary, summary.empty() ? LangString_HOME_MUSE_EMPTY : summary.c_str());
}

static void OnTick(lv_timer_t*) {
    RefreshClock(false);
    RefreshMuse(false);
    RefreshScene();  // 06:00 / 18:00 昼夜切换与调试强制；变体不变时什么都不做
}

static void OnWeatherListener() {
    ApplyWeather();
}

static void OnMuseCardClicked(lv_event_t*) {
    // 事件回调里删当前屏不安全，延后一拍再切
    lv_async_call([](void*) { UiOpenApp(UiAppId::Muse); }, nullptr);
}

static lv_obj_t* CreateLabel(lv_obj_t* parent, const lv_font_t* font) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, "");
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, UiColorForeground(), 0);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return label;
}

lv_coord_t HomeHero_Mount(lv_obj_t* parent, lv_coord_t top) {
    HomeHero_Teardown();
    if (parent == nullptr) {
        return top;
    }
    s_alive = true;
    auto& st = HomeHero_State();
    const lv_coord_t width = LV_HOR_RES;
    const lv_coord_t inner_w = width - 2 * kHomeMargin;

    // 右上点阵插画（山丘 + 天气），先建在底层，时钟压在其上；变体同尺寸，之后只换图源
    st.scene = static_cast<int8_t>(CurrentScene(nullptr));  // 天气在 HomeHero_Start 里补上，首帧之前就换好
    st.art = UiCCreateArt(parent, kScenePaths[st.scene]);
    lv_obj_align(st.art, LV_ALIGN_TOP_RIGHT, -kHomeMargin / 2, top);

    const lv_coord_t clock_y = top + kHomeHeroTop;
    st.time_lbl = CreateLabel(parent, &font_misans_bold_clock);
    lv_label_set_text(st.time_lbl, "00:00");
    lv_obj_set_pos(st.time_lbl, kHomeMargin - UiSx(2), clock_y);

    const lv_font_t* large = UiFont(UiFontRole::Large);
    const lv_coord_t date_y = clock_y + font_misans_bold_clock.line_height + UiSy(4);
    st.date_lbl = CreateLabel(parent, large);
    lv_label_set_text(st.date_lbl, LangString_HOME_DATE_PLACEHOLDER);
    lv_obj_set_pos(st.date_lbl, kHomeMargin, date_y);

    // 天气图标 + 天气与温度区间 ｜ 农历
    const lv_coord_t row_y = date_y + large->line_height + kHomeSectionGap;
    lv_obj_t* row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, inner_w, kHeroRowH);
    lv_obj_set_pos(row, kHomeMargin, row_y);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, UiSx(10), 0);
    lv_obj_clear_flag(row, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    st.weather_icon = lv_image_create(row);
    lv_obj_set_size(st.weather_icon, kHeroWeatherIcon, kHeroWeatherIcon);
    lv_image_set_inner_align(st.weather_icon, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_set_style_image_recolor(st.weather_icon, UiColorForeground(), 0);
    lv_obj_set_style_image_recolor_opa(st.weather_icon, LV_OPA_COVER, 0);
    lv_obj_clear_flag(st.weather_icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(st.weather_icon, LV_OBJ_FLAG_HIDDEN);
    const lv_font_t* body = UiFont();
    st.weather_lbl = CreateLabel(row, body);
    lv_obj_add_flag(st.weather_lbl, LV_OBJ_FLAG_HIDDEN);
    st.split = lv_obj_create(row);
    lv_obj_remove_style_all(st.split);
    lv_obj_set_size(st.split, 2, body->line_height * 2 / 3);
    lv_obj_set_style_bg_color(st.split, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(st.split, LV_OPA_COVER, 0);
    lv_obj_clear_flag(st.split, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(st.split, LV_OBJ_FLAG_HIDDEN);
    st.lunar_lbl = CreateLabel(row, body);

    // Muse 卡片：标题行（星芒图标、未读数、右箭头）+ 一行摘要；整卡点进 Muse
    const lv_coord_t card_y = row_y + kHeroRowH + kHomeSectionGap;
    lv_obj_t* card = UiCCreateCard(parent);
    lv_obj_set_size(card, inner_w, kHeroMuseCardH);
    lv_obj_set_pos(card, kHomeMargin, card_y);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(card);
    lv_obj_add_event_cb(card, OnMuseCardClicked, LV_EVENT_CLICKED, nullptr);
    const lv_coord_t pad = UiSx(14);
    const lv_coord_t icon_edge = UiSx(31);
    const lv_coord_t head_h = UiFont(UiFontRole::TitleEmphasis)->line_height;
    const lv_coord_t content_h = head_h + UiSy(6) + UiFont(UiFontRole::Caption)->line_height;
    const lv_coord_t head_y = (kHeroMuseCardH - 2 * kUiCBorder - content_h) / 2;
    lv_obj_t* sparkle = UiCCreateIcon(card, "A:ic_app_home_ui_sparkle.spng", icon_edge);
    lv_obj_set_pos(sparkle, pad, head_y + (head_h - icon_edge) / 2);
    st.muse_title = CreateLabel(card, UiFont(UiFontRole::TitleEmphasis));
    lv_obj_set_pos(st.muse_title, pad + icon_edge + UiSx(10), head_y);
    lv_obj_t* chevron = UiCCreateChevron(card);
    lv_obj_align(chevron, LV_ALIGN_TOP_RIGHT, -pad, head_y + (head_h - lv_font_get_line_height(lv_obj_get_style_text_font(chevron, LV_PART_MAIN))) / 2);
    st.muse_summary = CreateLabel(card, UiFont(UiFontRole::Caption));
    lv_label_set_long_mode(st.muse_summary, LV_LABEL_LONG_DOT);
    lv_obj_set_width(st.muse_summary, inner_w - 2 * kUiCBorder - 2 * pad);
    lv_obj_set_pos(st.muse_summary, pad, head_y + head_h + UiSy(6));

    ESP_LOGI(kHeroTag, "mounted top=%d card_bottom=%d", static_cast<int>(top),
             static_cast<int>(card_y + kHeroMuseCardH));
    return card_y + kHeroMuseCardH;
}

void HomeHero_Start() {
    if (!s_alive) {
        return;
    }
    RefreshClock(true);
    ApplyWeather();
    RefreshMuse(true);
    WeatherView_AddListener(OnWeatherListener);
    auto& st = HomeHero_State();
    if (st.timer != nullptr) {
        lv_timer_delete(st.timer);
    }
    st.timer = lv_timer_create(OnTick, kHeroTickMs, nullptr);
    WeatherView_RequestEnsure();
}

void HomeHero_Stop() {
    WeatherView_RemoveListener(OnWeatherListener);
    auto& st = HomeHero_State();
    if (st.timer != nullptr) {
        lv_timer_delete(st.timer);
        st.timer = nullptr;
    }
}

void HomeHero_Teardown() {
    HomeHero_Stop();
    s_alive = false;
    HomeHero_State() = HomeHeroUiState{};
}
