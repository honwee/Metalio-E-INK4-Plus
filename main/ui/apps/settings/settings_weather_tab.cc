#include "ui/apps/settings/settings_weather_tab.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>
#include <string>
#include <vector>
#include <esp_log.h>
#include <esp_timer.h>
#include "assets/lang_config.h"
#include "assets/lang_screen.h"
#include "business/weather/weather_cache.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/apps/settings/settings_screen.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/widgets/ime/zh_CN/screen_pinyin_input.h"
#include "ui/common/widgets/screen_common.h"

// 设置→天气。线程约定：本文件只在 UI 任务里跑；联网（地理编码）在 WeatherSearchCity 的后台任务里，
// 落盘在天气的后台任务里（WeatherSetLocation / WeatherClearLocation 只改内存并起任务），UI 任务不碰网络与 NVS。

static constexpr const char* kTag = "SettingsWeather";
static constexpr int64_t kStatusPollUs = 1000000;  // 状态文字最多一秒查一次

struct QuickCity {
    const char* zh;
    const char* en;
    double latitude;
    double longitude;
};

// 常用城市：直接用内置经纬度，不联网查
static constexpr QuickCity kQuickCities[] = {
    {"北京", "Beijing", 39.9042, 116.4074},   {"上海", "Shanghai", 31.2304, 121.4737},
    {"广州", "Guangzhou", 23.1291, 113.2644}, {"深圳", "Shenzhen", 22.5431, 114.0579},
    {"杭州", "Hangzhou", 30.2741, 120.1551},  {"成都", "Chengdu", 30.5728, 104.0668},
    {"武汉", "Wuhan", 30.5928, 114.3055},     {"南京", "Nanjing", 32.0603, 118.7969},
    {"西安", "Xi'an", 34.3416, 108.9398},     {"重庆", "Chongqing", 29.5630, 106.5516},
    {"香港", "Hong Kong", 22.3193, 114.1694}, {"台北", "Taipei", 25.0330, 121.5654},
    {"新加坡", "Singapore", 1.3521, 103.8198}, {"东京", "Tokyo", 35.6762, 139.6503},
    {"伦敦", "London", 51.5074, -0.1278},     {"纽约", "New York", 40.7128, -74.0060},
    {"旧金山", "San Francisco", 37.7749, -122.4194},
};
static constexpr int kQuickCount = sizeof(kQuickCities) / sizeof(kQuickCities[0]);

struct WeatherTabUi {
    lv_obj_t* page = nullptr;   // 设置页的内容容器（不归本页所有）
    bool search_view = false;   // 当前是搜索子页
    // 主视图
    lv_obj_t* city_value = nullptr;
    lv_obj_t* status_value = nullptr;
    lv_obj_t* source_value = nullptr;
    lv_obj_t* quick_rows[kQuickCount] = {};
    bool shown_valid = false;      // 构建主视图时是否已设置城市（变化时整页重建）
    std::string shown_city;
    std::string shown_status;
    std::string shown_source;
    int64_t polled_us = 0;
    // 搜索子页
    lv_obj_t* field = nullptr;     // 输入框外框（键盘遮罩按它留出触摸区）
    lv_obj_t* input = nullptr;
    lv_obj_t* hint = nullptr;      // 搜索中 / 没找到 / 失败
    lv_obj_t* results = nullptr;   // 候选分组所在的分区
    lv_obj_t* keyboard = nullptr;  // 键盘遮罩（挂在屏幕上，不在内容容器里）
    uint32_t search_id = 0;        // 正在等的搜索；0 = 没有。离页、重建后迟到的结果按它丢弃
    std::vector<OpenMeteoPlace> places;
};

static WeatherTabUi s_ui;

static void BuildMainPage();
static void BuildSearchPage();
static void CloseKeyboard();

static bool IsZh() {
    return std::strncmp(LangCurrent(), "zh", 2) == 0;
}

static std::string Format(const char* format, const char* value) {
    char text[160];
    std::snprintf(text, sizeof(text), format, value);
    return text;
}

// ---- 状态文字 -----------------------------------------------------------------------

static std::string ErrorText(const char* error, int http) {
    if (std::strcmp(error, "network not ready") == 0 || std::strcmp(error, "no network") == 0) {
        return LangString_SETTINGS_WEATHER_ERR_NETWORK;
    }
    if (std::strcmp(error, "connect failed") == 0 || std::strcmp(error, "http unavailable") == 0) {
        return LangString_SETTINGS_WEATHER_ERR_CONNECT;
    }
    if (std::strcmp(error, "http status") == 0) {
        char text[64];
        std::snprintf(text, sizeof(text), LangString_SETTINGS_WEATHER_ERR_HTTP_FMT, http);
        return text;
    }
    if (std::strcmp(error, "parse failed") == 0 || std::strcmp(error, "bad body size") == 0) {
        return LangString_SETTINGS_WEATHER_ERR_DATA;
    }
    if (std::strcmp(error, "no memory") == 0) {
        return LangString_SETTINGS_WEATHER_ERR_MEMORY;
    }
    return error;
}

static std::string StatusText(const WeatherStatus& status) {
    if (!status.location.valid) {
        return LangString_SETTINGS_WEATHER_NOT_SET;
    }
    if (status.busy) {
        return LangString_SETTINGS_WEATHER_FETCHING;
    }
    if (status.last_error[0] != '\0') {
        return Format(LangString_SETTINGS_WEATHER_FAILED_FMT, ErrorText(status.last_error, status.last_http).c_str());
    }
    const WeatherSnap snap = WeatherCacheSnapshot();
    if (!snap.valid) {
        return LangString_SETTINGS_WEATHER_WAITING;
    }
    char when[24] = "";
    const time_t at = static_cast<time_t>(snap.fetched_at);
    const time_t now = time(nullptr);
    struct tm at_tm = {};
    struct tm now_tm = {};
    if (snap.fetched_at > 0 && localtime_r(&at, &at_tm) != nullptr && localtime_r(&now, &now_tm) != nullptr) {
        if (at_tm.tm_yday == now_tm.tm_yday && at_tm.tm_year == now_tm.tm_year) {
            std::strftime(when, sizeof(when), "%H:%M", &at_tm);
        } else {
            std::strftime(when, sizeof(when), "%m-%d %H:%M", &at_tm);
        }
    }
    return Format(LangString_SETTINGS_WEATHER_UPDATED_FMT, when);
}

static const char* SourceText(WeatherSource source) {
    switch (source) {
        case WeatherSource::kManual:
            return LangString_SETTINGS_WEATHER_SOURCE_MANUAL;
        case WeatherSource::kMuse:
            return LangString_SETTINGS_WEATHER_SOURCE_MUSE;
        case WeatherSource::kSdFile:
            return LangString_SETTINGS_WEATHER_SOURCE_SD;
        case WeatherSource::kDebug:
            return LangString_SETTINGS_WEATHER_SOURCE_DEBUG;
        case WeatherSource::kUnknown:
        default:
            return "-";
    }
}

static void SetLabel(lv_obj_t* label, std::string& shown, const std::string& text) {
    if (label != nullptr && shown != text) {
        shown = text;
        lv_label_set_text(label, text.c_str());
    }
}

static bool IsQuickCurrent(const QuickCity& city, const WeatherLocation& location) {
    return location.valid && std::fabs(location.latitude - city.latitude) < 1e-3 &&
           std::fabs(location.longitude - city.longitude) < 1e-3;
}

// ---- 主视图 -------------------------------------------------------------------------

static void ApplyLocation(const char* city, double latitude, double longitude) {
    if (!WeatherSetLocation(city, latitude, longitude, WeatherSource::kManual)) {
        ESP_LOGW(kTag, "operation=set_location result=invalid");
        ScreenShowToast(LangString_SETTINGS_WEATHER_ERR_DATA);
        return;
    }
    ScreenShowToast(Format(LangString_SETTINGS_WEATHER_SET_FMT, city).c_str());
}

static void OnQuickClicked(lv_event_t* event) {
    const intptr_t index = reinterpret_cast<intptr_t>(lv_event_get_user_data(event));
    if (index < 0 || index >= kQuickCount) {
        return;
    }
    const QuickCity& city = kQuickCities[index];
    ApplyLocation(IsZh() ? city.zh : city.en, city.latitude, city.longitude);
    BuildMainPage();
}

static void OnRefreshClicked(lv_event_t*) {
    if (!WeatherRequestRefresh()) {
        ScreenShowToast(LangString_SETTINGS_WEATHER_ERR_MEMORY);
    }
    SettingsWeatherTab_Refresh();
}

static void OnClearClicked(lv_event_t*) {
    WeatherClearLocation();
    ScreenShowToast(LangString_SETTINGS_WEATHER_CLEARED);
    BuildMainPage();
}

static void BuildMainPage() {
    if (s_ui.page == nullptr) {
        return;
    }
    lv_obj_t* page = s_ui.page;
    CloseKeyboard();
    lv_obj_clean(page);
    s_ui = {};  // 也丢掉正在等的搜索
    s_ui.page = page;
    SettingsScreen::SetTitle(LangString_SETTINGS_TAB_WEATHER);

    const WeatherStatus status = WeatherGetStatus();
    s_ui.shown_valid = status.location.valid;

    lv_obj_t* current = SettingsCreateSection(page, LangString_SETTINGS_WEATHER_CURRENT);
    lv_obj_t* info = SettingsCreateListGroup(current);
    s_ui.shown_city = status.location.valid ? status.location.city : LangString_SETTINGS_WEATHER_NOT_SET;
    lv_obj_t* row = SettingsCreateListRow(info, LangString_SETTINGS_WEATHER_CITY, s_ui.shown_city.c_str(), nullptr,
                                          0, false);
    s_ui.city_value = lv_obj_get_child(row, 1);
    s_ui.shown_status = StatusText(status);
    row = SettingsCreateListRow(info, LangString_SETTINGS_WEATHER_STATUS, s_ui.shown_status.c_str(), nullptr, 0,
                                false);
    s_ui.status_value = lv_obj_get_child(row, 1);
    if (status.location.valid) {
        s_ui.shown_source = SourceText(status.location.source);
        row = SettingsCreateListRow(info, LangString_SETTINGS_WEATHER_SOURCE, s_ui.shown_source.c_str(), nullptr, 0,
                                    false);
        s_ui.source_value = lv_obj_get_child(row, 1);
    }
    lv_obj_set_style_border_width(lv_obj_get_child(info, -1), 0, 0);

    lv_obj_t* actions = SettingsCreateListGroup(current);
    SettingsCreateListRow(actions, LangString_SETTINGS_WEATHER_SEARCH, "",
                          [](lv_event_t*) { BuildSearchPage(); });
    if (status.location.valid) {
        SettingsCreateListRow(actions, LangString_SETTINGS_WEATHER_REFRESH, "", OnRefreshClicked, 0, false);
        SettingsCreateListRow(actions, LangString_SETTINGS_WEATHER_CLEAR, "", OnClearClicked, 0, false);
    }
    lv_obj_set_style_border_width(lv_obj_get_child(actions, -1), 0, 0);
    SettingsCreateSectionHint(current, LangString_SETTINGS_WEATHER_HINT);

    lv_obj_t* quick = SettingsCreateSection(page, LangString_SETTINGS_WEATHER_QUICK);
    lv_obj_t* quick_group = SettingsCreateListGroup(quick);
    const bool zh = IsZh();
    for (int i = 0; i < kQuickCount; ++i) {
        s_ui.quick_rows[i] = SettingsCreateListRow(quick_group, zh ? kQuickCities[i].zh : kQuickCities[i].en, "",
                                                   OnQuickClicked, i, false);
        SettingsSetListRowCurrent(s_ui.quick_rows[i], IsQuickCurrent(kQuickCities[i], status.location));
    }
    lv_obj_set_style_border_width(lv_obj_get_child(quick_group, -1), 0, 0);
    s_ui.polled_us = esp_timer_get_time();
}

// ---- 搜索子页 -----------------------------------------------------------------------

static void CloseKeyboard() {
    if (s_ui.keyboard != nullptr) {
        lv_obj_t* panel = s_ui.keyboard;
        s_ui.keyboard = nullptr;
        lv_obj_delete(panel);
    }
    if (s_ui.input != nullptr) {
        lv_obj_remove_state(s_ui.input, LV_STATE_FOCUSED);
        lv_obj_set_style_opa(s_ui.input, LV_OPA_TRANSP, LV_PART_CURSOR);
    }
}

static void SetHint(const std::string& text) {
    if (s_ui.hint == nullptr) {
        return;
    }
    lv_label_set_text(s_ui.hint, text.c_str());
    lv_obj_set_flag(s_ui.hint, LV_OBJ_FLAG_HIDDEN, text.empty());
}

static void ClearResults() {
    if (s_ui.results != nullptr) {
        lv_obj_delete(s_ui.results);
        s_ui.results = nullptr;
    }
    s_ui.places.clear();
}

static std::string PlaceDetail(const OpenMeteoPlace& place) {
    std::string region;
    auto append = [&](const std::string& part) {
        if (part.empty() || part == place.name || region.find(part) != std::string::npos) {
            return;
        }
        if (!region.empty()) {
            region += " · ";
        }
        region += part;
    };
    append(place.admin1);
    append(place.admin2);
    append(place.country);
    char coords[48];
    std::snprintf(coords, sizeof(coords), "%.2f, %.2f", place.latitude, place.longitude);
    return region.empty() ? std::string(coords) : region + "\n" + coords;
}

static void OnPlaceClicked(lv_event_t* event) {
    const intptr_t index = reinterpret_cast<intptr_t>(lv_event_get_user_data(event));
    if (index < 0 || static_cast<size_t>(index) >= s_ui.places.size()) {
        return;
    }
    const OpenMeteoPlace place = s_ui.places[static_cast<size_t>(index)];
    const std::string city = WeatherCityName(place.name);
    ApplyLocation(city.c_str(), place.latitude, place.longitude);
    BuildMainPage();
}

static void ShowResults(std::vector<OpenMeteoPlace>&& places) {
    ClearResults();
    s_ui.places = std::move(places);
    s_ui.results = SettingsCreateSection(s_ui.page, LangString_SETTINGS_WEATHER_RESULTS);
    lv_obj_t* group = SettingsCreateListGroup(s_ui.results);
    for (size_t i = 0; i < s_ui.places.size(); ++i) {
        const OpenMeteoPlace& place = s_ui.places[i];
        SettingsCreateListRow(group, place.name.c_str(), PlaceDetail(place).c_str(), OnPlaceClicked,
                              static_cast<intptr_t>(i), false);
    }
    lv_obj_set_style_border_width(lv_obj_get_child(group, -1), 0, 0);
}

struct SearchDelivery {
    uint32_t id = 0;
    WeatherSearchStatus status = WeatherSearchStatus::kFailed;
    int http = 0;
    const char* error = "";
    std::vector<OpenMeteoPlace> places;
};

// UI 任务：只接收当前页面正在等的那个结果
static void ApplySearchResult(void* arg) {
    SearchDelivery* delivery = static_cast<SearchDelivery*>(arg);
    if (s_ui.page != nullptr && s_ui.search_view && delivery->id != 0 && delivery->id == s_ui.search_id) {
        s_ui.search_id = 0;
        switch (delivery->status) {
            case WeatherSearchStatus::kOk:
                SetHint("");
                ShowResults(std::move(delivery->places));
                break;
            case WeatherSearchStatus::kNoResults:
                SetHint(LangString_SETTINGS_WEATHER_NO_RESULTS);
                break;
            case WeatherSearchStatus::kNoNetwork:
                SetHint(Format(LangString_SETTINGS_WEATHER_SEARCH_FAILED_FMT,
                               LangString_SETTINGS_WEATHER_ERR_NETWORK));
                break;
            case WeatherSearchStatus::kFailed:
            default:
                SetHint(Format(LangString_SETTINGS_WEATHER_SEARCH_FAILED_FMT,
                               ErrorText(delivery->error, delivery->http).c_str()));
                break;
        }
    }
    delete delivery;
}

// 搜索任务里调用：拷一份结果交给 UI 任务；队列满就丢（页面停在「搜索中」，用户可再按一次确认）
static void OnSearchDone(const WeatherSearchResult& result, void*) {
    SearchDelivery* delivery = new (std::nothrow) SearchDelivery;
    if (delivery == nullptr) {
        return;
    }
    try {
        delivery->id = result.id;
        delivery->status = result.status;
        delivery->http = result.http;
        delivery->error = result.error;
        delivery->places = result.places;
    } catch (const std::bad_alloc&) {
        delivery->status = WeatherSearchStatus::kFailed;
        delivery->error = "no memory";
        delivery->places.clear();
    }
    if (!ScreenLvAsync(ApplySearchResult, delivery)) {
        ESP_LOGW(kTag, "operation=search_result stage=deliver result=queue_full");
        delete delivery;
    }
}

static void StartSearch() {
    if (s_ui.input == nullptr) {
        return;
    }
    std::string name = lv_textarea_get_text(s_ui.input);
    while (!name.empty() && name.back() == ' ') {
        name.pop_back();
    }
    while (!name.empty() && name.front() == ' ') {
        name.erase(0, 1);
    }
    if (name.empty()) {
        return;
    }
    ClearResults();
    const uint32_t id = WeatherSearchCity(name.c_str(), IsZh() ? "zh" : "en", OnSearchDone, nullptr);
    s_ui.search_id = id;
    SetHint(id != 0 ? LangString_SETTINGS_WEATHER_SEARCHING : LangString_SETTINGS_WEATHER_SEARCH_BUSY);
}

static void OpenKeyboard() {
    if (s_ui.keyboard != nullptr || s_ui.field == nullptr || s_ui.input == nullptr) {
        return;
    }
    lv_obj_t* screen = lv_obj_get_screen(s_ui.field);
    lv_obj_update_layout(screen);
    lv_obj_t* panel = lv_obj_create(screen);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, lv_pct(100), lv_pct(100));
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(panel, [](lv_event_t* event) {
        if (lv_event_get_target(event) == s_ui.keyboard) {
            s_ui.keyboard = nullptr;
        }
    }, LV_EVENT_DELETE, nullptr);

    // 留出输入框与键盘，其余区域点一下收起键盘（不搜索）
    lv_area_t bounds{};
    lv_obj_get_coords(s_ui.field, &bounds);
    const lv_coord_t keyboard_top = lv_obj_get_height(screen) - ScreenPinyinInputPreferredHeight();
    auto dismiss_area = [&](lv_coord_t y, lv_coord_t height) {
        if (height <= 0) {
            return;
        }
        lv_obj_t* area = lv_obj_create(panel);
        lv_obj_remove_style_all(area);
        lv_obj_set_pos(area, 0, y);
        lv_obj_set_size(area, lv_obj_get_width(screen), height);
        lv_obj_add_flag(area, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(area, [](lv_event_t*) { CloseKeyboard(); }, LV_EVENT_CLICKED, nullptr);
    };
    dismiss_area(0, bounds.y1);
    dismiss_area(bounds.y2 + 1, keyboard_top - bounds.y2 - 1);

    s_ui.keyboard = panel;
    if (ScreenPinyinInputCreate(panel, s_ui.input, [] {
            CloseKeyboard();
            StartSearch();
        }) == nullptr) {
        CloseKeyboard();
        ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
        return;
    }
    lv_obj_set_style_opa(s_ui.input, LV_OPA_COVER, LV_PART_CURSOR);
    lv_obj_add_state(s_ui.input, LV_STATE_FOCUSED);
}

static void BuildSearchPage() {
    if (s_ui.page == nullptr) {
        return;
    }
    lv_obj_t* page = s_ui.page;
    CloseKeyboard();
    lv_obj_clean(page);
    s_ui = {};
    s_ui.page = page;
    s_ui.search_view = true;
    SettingsScreen::SetTitle(LangString_SETTINGS_WEATHER_SEARCH);
    lv_obj_scroll_to_y(page, 0, LV_ANIM_OFF);

    lv_obj_t* section = SettingsCreateSection(page);
    lv_obj_t* field = lv_obj_create(section);
    lv_obj_remove_style_all(field);
    lv_obj_set_size(field, lv_pct(100), UiSy(64));
    lv_obj_set_style_border_width(field, kScreenBorderW, 0);
    lv_obj_set_style_border_color(field, UiColorForeground(), 0);
    lv_obj_set_style_radius(field, UiSx(14), 0);
    lv_obj_set_style_pad_hor(field, UiSx(14), 0);
    lv_obj_clear_flag(field, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(field, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(field);
    lv_obj_add_event_cb(field, [](lv_event_t*) { OpenKeyboard(); }, LV_EVENT_CLICKED, nullptr);
    s_ui.field = field;

    lv_obj_t* input = lv_textarea_create(field);
    lv_obj_remove_style_all(input);
    lv_obj_set_size(input, lv_pct(100), UiFont()->line_height + UiSy(8));
    lv_obj_align(input, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_text_font(input, UiFont(), 0);
    lv_obj_set_style_text_color(input, UiColorForeground(), 0);
    lv_textarea_set_one_line(input, true);
    lv_textarea_set_max_length(input, 24);
    lv_obj_set_scroll_dir(input, LV_DIR_HOR);
    lv_textarea_set_placeholder_text(input, LangString_SETTINGS_WEATHER_INPUT_HINT);
    lv_obj_set_style_border_color(input, UiColorForeground(), LV_PART_CURSOR);
    lv_obj_set_style_border_width(input, 2, LV_PART_CURSOR);
    lv_obj_set_style_border_side(input, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR);
    lv_obj_set_style_anim_duration(input, 0, LV_PART_CURSOR);
    lv_obj_set_style_opa(input, LV_OPA_TRANSP, LV_PART_CURSOR);
    lv_obj_add_flag(input, LV_OBJ_FLAG_EVENT_BUBBLE);
    s_ui.input = input;

    s_ui.hint = SettingsCreateSectionHint(section, "");
    lv_obj_add_flag(s_ui.hint, LV_OBJ_FLAG_HIDDEN);
    OpenKeyboard();
}

// ---- 对外接口 -----------------------------------------------------------------------

void SettingsWeatherTab_Build(lv_obj_t* page) {
    SettingsWeatherTab_Reset();
    s_ui.page = page;
    BuildMainPage();
}

void SettingsWeatherTab_Reset() {
    CloseKeyboard();
    s_ui = {};  // search_id 归零：还没回来的搜索结果到了也会被丢弃
}

bool SettingsWeatherTab_Back() {
    if (s_ui.page == nullptr) {
        return false;
    }
    if (s_ui.keyboard != nullptr) {
        CloseKeyboard();
        return true;
    }
    if (s_ui.search_view) {
        BuildMainPage();
        return true;
    }
    return false;
}

void SettingsWeatherTab_Refresh() {
    if (s_ui.page == nullptr || s_ui.search_view) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (now - s_ui.polled_us < kStatusPollUs) {
        return;
    }
    s_ui.polled_us = now;
    const WeatherStatus status = WeatherGetStatus();
    if (status.location.valid != s_ui.shown_valid) {
        BuildMainPage();  // 设置/清除改变了行数（Muse 或 SD 文件也可能在这期间改位置）
        return;
    }
    SetLabel(s_ui.city_value, s_ui.shown_city,
             status.location.valid ? status.location.city : LangString_SETTINGS_WEATHER_NOT_SET);
    SetLabel(s_ui.status_value, s_ui.shown_status, StatusText(status));
    SetLabel(s_ui.source_value, s_ui.shown_source, SourceText(status.location.source));
    for (int i = 0; i < kQuickCount; ++i) {
        if (s_ui.quick_rows[i] == nullptr) {
            continue;
        }
        lv_obj_t* marker = lv_obj_get_child(s_ui.quick_rows[i], 1);
        const bool current = IsQuickCurrent(kQuickCities[i], status.location);
        if (marker != nullptr && lv_obj_has_flag(marker, LV_OBJ_FLAG_HIDDEN) == current) {
            SettingsSetListRowCurrent(s_ui.quick_rows[i], current);
        }
    }
}

const char* SettingsWeatherTab_Summary(char* out, size_t capacity) {
    if (out == nullptr || capacity == 0) {
        return "";
    }
    const WeatherLocation location = WeatherGetLocation();
    std::snprintf(out, capacity, "%s", location.valid ? location.city : LangString_SETTINGS_WEATHER_NOT_SET);
    return out;
}
