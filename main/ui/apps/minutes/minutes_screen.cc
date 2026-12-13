// 听记页面（千问听记 / QwenNote A1、A2 会议录音的客户端）：会议列表、纪要详情、逐字稿三个视图共用一个屏幕
// （页面名 minutes）。数据全部来自 business/minutes（后台任务请求网关、内存缓存）；本文件只在 UI 任务里运行，
// 读内存快照、排版、翻页。后台每完成一项请求经 ScreenLvAsync 通知本页，回来先核对页面代次，离页的迟到通知直接丢弃。
//
// 版式沿用现有 Muse 页面（白底细线、刊头 + 底部页签、内置 30/25px 字号），以后整机换皮时统一改。
#include "ui/apps/minutes/minutes_screen.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>
#include <optional>
#include <string>
#include <vector>
#include <esp_log.h>
#include <esp_timer.h>
#include "assets/lang_screen.h"
#include "business/minutes/minutes_service.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/application_ui.h"
#include "ui/apps/minutes/minutes_doc.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/screen_gesture.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_text.h"

static constexpr const char* kTag = "MinutesUi";
static constexpr const char* kScreenId = "minutes";
static constexpr lv_coord_t kPad = UiSx(18);
static constexpr lv_coord_t kTitleH = UiSy(52);
static constexpr lv_coord_t kFooterH = UiSy(60);
static constexpr uint32_t kPollMs = 1000;
static constexpr int64_t kEventsIntervalUs = 150LL * 1000 * 1000;  // 前台每 2.5 分钟看一次新纪要
static constexpr int kFooterCells = 3;

// 本文件私有的类型放匿名命名空间：别的页面也有同名的 struct Ui，LTO 下会触发 ODR 冲突
namespace {

enum class View : uint8_t { List, Detail, Transcript };
enum class Filter : uint8_t { All, Todo, Processing };

// 摘要文档的目录锚点（详情页底栏跳转用）
enum Anchor : int { kAnchorSummary = 0, kAnchorPoints, kAnchorKeywords, kAnchorTodos };

struct Ui {
    lv_obj_t* screen = nullptr;
    lv_obj_t* title = nullptr;
    lv_obj_t* action = nullptr;       // 标题行右侧「刷新」
    lv_obj_t* content = nullptr;
    lv_obj_t* summary = nullptr;      // 列表顶部的概况行（只改文字，不重建）
    lv_obj_t* footer = nullptr;
    lv_obj_t* footer_cells[kFooterCells] = {};
    lv_coord_t content_top = 0;
    lv_coord_t view_h = 0;
};

}  // namespace

static Ui s_ui;
static UiPageLifecycle s_page;
static std::atomic<uint32_t> s_generation{0};
static std::optional<PowerNeedHold> s_network_hold;
static bool s_power_paused = false;
static int64_t s_events_at_us = 0;

static View s_view = View::List;
// 列表
static Filter s_filter = Filter::All;
static std::string s_device;        // 设备筛选（空 = 全部）；接口给出设备列表时才出现
static int s_list_page = 0;
static int s_list_pages = 1;
static MinutesListPtr s_shown_list;
static MinutesFetchState s_shown_list_state;
static MinutesConfig s_shown_config = MinutesConfig::Unknown;
// 详情
static std::string s_detail_id;
static MinutesDetailPtr s_shown_detail;
static MinutesFetchState s_shown_detail_state;
static MinutesDoc s_doc;
static int s_doc_page = 0;
static bool s_doc_has_todos = false;
// 逐字稿
static int s_tr_page = 1;           // 网关页码（从 1 开始）
static int s_tr_pages = 0;          // 网关总页数；0 = 还不知道
static int s_tr_sub = 0;            // 网关一页在屏上分成的第几屏
static bool s_tr_to_last = false;   // 往回翻到上一网关页时落在它的最后一屏
static MinutesTranscriptPtr s_shown_tr;
static MinutesFetchState s_shown_tr_state;
static MinutesDoc s_tr_doc;

static void ShowView(View view);
static void OpenDetail(const std::string& id);

// ---- 小工具 -----------------------------------------------------------------------

static lv_obj_t* Box(lv_obj_t* parent, lv_coord_t w, lv_coord_t h) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    return obj;
}

static lv_obj_t* Label(lv_obj_t* parent, const char* text, const lv_font_t* font) {
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_label_set_text(label, text);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return label;
}

// 单行、超长省略
static lv_obj_t* LineLabel(lv_obj_t* parent, const std::string& text, const lv_font_t* font, lv_coord_t width) {
    lv_obj_t* label = Label(parent, ScreenEllipsizeText(text, font, width).c_str(), font);
    return label;
}

// 小标签：「新」实心反色，「处理中」细框
static lv_obj_t* Tag(lv_obj_t* parent, const char* text, bool filled) {
    const lv_font_t* font = UiFont(UiFontRole::Caption);
    lv_obj_t* tag = Box(parent, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(tag, UiSx(8), 0);
    lv_obj_set_style_pad_ver(tag, UiSy(1), 0);
    lv_obj_set_style_radius(tag, UiSx(6), 0);
    lv_obj_set_style_border_width(tag, filled ? 0 : 1, 0);
    lv_obj_set_style_border_color(tag, UiColorForeground(), 0);
    lv_obj_set_style_bg_color(tag, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(tag, filled ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_t* label = Label(tag, text, font);
    lv_obj_set_style_text_color(label, filled ? UiColorBackground() : UiColorForeground(), 0);
    lv_obj_update_layout(tag);
    return tag;
}

static size_t Utf8Count(const std::string& text) {
    size_t n = 0;
    for (const char c : text) {
        n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    }
    return n;
}

static bool StartsWith(const std::string& text, const char* prefix) {
    return text.rfind(prefix, 0) == 0;
}

static std::string FormatClock(int64_t epoch) {
    if (epoch <= 0) {
        return "";
    }
    const std::time_t when = static_cast<std::time_t>(epoch);
    std::tm date{};
    localtime_r(&when, &date);
    const std::time_t now_t = std::time(nullptr);
    std::tm now{};
    localtime_r(&now_t, &now);
    char text[32];
    if (date.tm_year == now.tm_year && date.tm_yday == now.tm_yday) {
        std::snprintf(text, sizeof(text), "%02d:%02d", date.tm_hour, date.tm_min);
    } else {
        std::snprintf(text, sizeof(text), "%d-%d %02d:%02d", date.tm_mon + 1, date.tm_mday, date.tm_hour, date.tm_min);
    }
    return text;
}

static std::string FormatDay(int64_t epoch) {
    if (epoch <= 0) {
        return "";
    }
    const std::time_t when = static_cast<std::time_t>(epoch);
    std::tm date{};
    localtime_r(&when, &date);
    char text[16];
    std::snprintf(text, sizeof(text), "%d-%d", date.tm_mon + 1, date.tm_mday);
    return text;
}

// 前台持有「前台联网」需求，待机与离页时归还
static void SyncPowerHolds() {
    const bool foreground = s_ui.screen != nullptr && !s_power_paused;
    if (foreground && !s_network_hold) {
        s_network_hold.emplace(PowerNeed::ForegroundNetwork);
    } else if (!foreground) {
        s_network_hold.reset();
    }
}

// 推迟到下一轮 UI 再切视图，避免在按钮自己的事件里删除它
static void RequestView(View view) {
    s_view = view;
    const auto gen = static_cast<uintptr_t>(s_generation.load());
    if (!ScreenLvAsync(
            [](void* context) {
                if (s_page.IsCurrent(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context)))) {
                    ShowView(s_view);
                }
            },
            reinterpret_cast<void*>(gen))) {
        ESP_LOGW(kTag, "operation=switch_view stage=schedule result=unavailable");
    }
}

// ---- 页面骨架 ---------------------------------------------------------------------

static void SetFooter(const char* const texts[kFooterCells], int selected, const bool enabled[kFooterCells]) {
    for (int i = 0; i < kFooterCells; ++i) {
        lv_obj_t* cell = s_ui.footer_cells[i];
        if (cell == nullptr) {
            continue;
        }
        const bool current = i == selected;
        lv_obj_set_style_bg_color(cell, current ? UiColorForeground() : UiColorBackground(), 0);
        lv_obj_set_style_bg_opa(cell, current ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_t* label = lv_obj_get_child(cell, 0);
        lv_label_set_text(label, texts[i]);
        // 不可用的格子只是不响应点按（1 位屏上半透明文字会被二值化吃掉，不做变淡）
        lv_obj_set_style_text_color(label, current ? UiColorBackground() : UiColorForeground(), 0);
        lv_obj_set_flag(cell, LV_OBJ_FLAG_CLICKABLE, enabled[i]);
    }
}

static void OnFooterClicked(lv_event_t* event);

static void CreateFooter(lv_obj_t* screen) {
    lv_obj_t* footer = Box(screen, LV_HOR_RES, kFooterH);
    lv_obj_align(footer, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_border_side(footer, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(footer, 1, 0);
    lv_obj_set_style_border_color(footer, UiColorForeground(), 0);
    const lv_coord_t cell_w = LV_HOR_RES / kFooterCells;
    for (int i = 0; i < kFooterCells; ++i) {
        lv_obj_t* cell = Box(footer, cell_w, kFooterH);
        lv_obj_set_pos(cell, i * cell_w, 0);
        lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
        HapticAttachClick(cell);
        lv_obj_add_event_cb(cell, OnFooterClicked, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
        lv_obj_t* label = Label(cell, "", UiFont(UiFontRole::Body));
        lv_obj_center(label);
        s_ui.footer_cells[i] = cell;
    }
    s_ui.footer = footer;
}

// 内容区里的分页容器：接上下滑翻页手势
static bool TurnByGesture(void*, int delta);

static lv_obj_t* CreatePageBox() {
    lv_obj_t* page = Box(s_ui.content, LV_HOR_RES, s_ui.view_h);
    lv_obj_add_flag(page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(page, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(
        page, [](lv_event_t* event) { ScreenHandlePagedGesture(event, TurnByGesture, nullptr); }, LV_EVENT_GESTURE,
        nullptr);
    return page;
}

// 内容区居中的一段说明（未配置、出错、加载中）
static void BuildGuide(const std::string& text) {
    lv_obj_t* page = CreatePageBox();
    const lv_coord_t width = LV_HOR_RES - 4 * kPad;
    MinutesDoc doc;
    doc.Add(MinutesBlockKind::Notice, text);
    doc.Layout(width, s_ui.view_h);
    // 估算高度后垂直居中：一行约 40px，够用即可
    lv_obj_t* holder = Box(page, width, LV_SIZE_CONTENT);
    doc.Render(holder, 0, 0, 0);
    lv_obj_update_layout(holder);
    lv_obj_align(holder, LV_ALIGN_CENTER, 0, -UiSy(40));
}

static std::string ConfigGuide(MinutesConfig config) {
    std::string text = config == MinutesConfig::Invalid ? "服务器配置格式不对" : "未配置服务器";
    text.append("\n\n请用 U 盘模式在存储卡放入文件：\nmetalio/e-ink/settings/gateway.txt\n\n第一行：网关地址\n"
                "（如 https://metalio.example.com）\n第二行：设备令牌\n\n放好后点右上角「刷新」");
    return text;
}

// ---- 列表视图 ---------------------------------------------------------------------

static lv_coord_t RowHeight() {
    return UiSy(12) + UiFont(UiFontRole::Emphasis)->line_height + UiSy(4) + UiFont(UiFontRole::Caption)->line_height +
           UiSy(12);
}

static bool RowVisible(const MinutesRow& row) {
    switch (s_filter) {
        case Filter::Todo:
            return row.todo_n > 0;
        case Filter::Processing:
            return row.processing;
        case Filter::All:
        default:
            return true;
    }
}

static std::string SummaryText() {
    const MinutesListPtr& list = s_shown_list;
    std::string text;
    if (list) {
        if (list->total >= 0) {
            text = std::to_string(list->total) + " 条";
        } else if (!list->note.empty()) {
            text = list->note;
        } else {
            text = std::to_string(list->rows.size()) + " 条";
        }
        const std::string synced = FormatClock(list->synced_at);
        if (!synced.empty()) {
            text.append(" · 最后同步 ").append(synced);
        }
    }
    if (s_shown_list_state.loading) {
        text.append(text.empty() ? "" : " · ").append("刷新中…");
    } else if (s_shown_list_state.error != MinutesError::None && list) {
        text.append(" · 刷新失败：").append(MinutesErrorText(s_shown_list_state.error));
    }
    return text;
}

static void UpdateSummary() {
    if (s_ui.summary == nullptr) {
        return;
    }
    char page[24];
    std::snprintf(page, sizeof(page), "%d/%d", s_list_page + 1, s_list_pages);
    std::string text = SummaryText();
    const lv_font_t* font = UiFont(UiFontRole::Caption);
    const lv_coord_t page_w = s_list_pages > 1 ? ScreenMeasureTextWidth(font, page) + UiSx(12) : 0;
    text = ScreenEllipsizeText(text, font, LV_HOR_RES - 2 * kPad - page_w);
    // 概况在左（子标签 0）、页码在右（子标签 1）
    lv_label_set_text(lv_obj_get_child(s_ui.summary, 0), text.c_str());
    lv_label_set_text(lv_obj_get_child(s_ui.summary, 1), s_list_pages > 1 ? page : "");
}

static void OnRowClicked(lv_event_t* event) {
    const auto index = static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    if (!s_shown_list || index >= s_shown_list->rows.size()) {
        return;
    }
    OpenDetail(s_shown_list->rows[index].id);
}

static void OnDeviceClicked(lv_event_t*) {
    if (!s_shown_list || s_shown_list->devices.empty()) {
        return;
    }
    // 全部 → 设备 1 → 设备 2 … → 全部
    const auto& devices = s_shown_list->devices;
    auto it = std::find(devices.begin(), devices.end(), s_device);
    if (s_device.empty()) {
        s_device = devices.front();
    } else if (it == devices.end() || it + 1 == devices.end()) {
        s_device.clear();
    } else {
        s_device = *(it + 1);
    }
    s_list_page = 0;
    MinutesRequestList(s_device);
    RequestView(View::List);
}

static void BuildRow(lv_obj_t* parent, const MinutesRow& row, size_t index, lv_coord_t y, lv_coord_t row_h) {
    const lv_coord_t width = LV_HOR_RES - 2 * kPad;
    lv_obj_t* item = Box(parent, LV_HOR_RES, row_h);
    lv_obj_set_pos(item, 0, y);
    lv_obj_add_flag(item, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(item, LV_OBJ_FLAG_GESTURE_BUBBLE);
    HapticAttachClick(item);
    lv_obj_add_event_cb(item, OnRowClicked, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<uintptr_t>(index)));
    // 行底细线
    lv_obj_t* rule = Box(item, width, 1);
    lv_obj_set_pos(rule, kPad, row_h - 1);
    lv_obj_set_style_bg_color(rule, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);

    const lv_font_t* title_font = UiFont(UiFontRole::Emphasis);
    const lv_font_t* meta_font = UiFont(UiFontRole::Caption);
    const lv_coord_t title_y = UiSy(12);
    const lv_coord_t meta_y = title_y + title_font->line_height + UiSy(4);

    lv_coord_t title_w = width;
    if (MinutesIsFresh(row.id)) {
        lv_obj_t* tag = Tag(item, "新", true);
        lv_obj_set_pos(tag, kPad + width - lv_obj_get_width(tag),
                       title_y + (title_font->line_height - lv_obj_get_height(tag)) / 2);
        title_w -= lv_obj_get_width(tag) + UiSx(10);
    }
    lv_obj_t* title = LineLabel(item, row.title.empty() ? "未命名听记" : row.title, title_font, title_w);
    lv_obj_set_pos(title, kPad, title_y);

    std::string meta = row.when;
    if (!row.dur.empty()) {
        meta.append(meta.empty() ? "" : " · ").append(row.dur);
    }
    if (row.todo_n > 0) {
        meta.append(meta.empty() ? "" : " · ").append("待办 ").append(std::to_string(row.todo_n));
    }
    if (!row.device.empty() && s_device.empty()) {
        meta.append(meta.empty() ? "" : " · ").append(row.device);
    }
    lv_coord_t meta_w = width;
    if (row.processing) {
        lv_obj_t* tag = Tag(item, row.state_text.empty() ? "处理中" : row.state_text.c_str(), false);
        lv_obj_set_pos(tag, kPad + width - lv_obj_get_width(tag),
                       meta_y + (meta_font->line_height - lv_obj_get_height(tag)) / 2);
        meta_w -= lv_obj_get_width(tag) + UiSx(10);
    }
    lv_obj_t* meta_label = LineLabel(item, meta, meta_font, meta_w);
    lv_obj_set_pos(meta_label, kPad, meta_y);
}

static void BuildList() {
    const MinutesConfig config = s_shown_config;
    if (config == MinutesConfig::Missing || config == MinutesConfig::Invalid) {
        BuildGuide(ConfigGuide(config));
        return;
    }
    if (config == MinutesConfig::NoSd) {
        BuildGuide("读不到存储卡\n\n听记的服务器配置放在存储卡上，\n插好存储卡后点右上角「刷新」");
        return;
    }
    const MinutesListPtr& list = s_shown_list;
    if (!list) {
        if (s_shown_list_state.error != MinutesError::None && !s_shown_list_state.loading) {
            std::string text = MinutesErrorText(s_shown_list_state.error);
            text.append("\n\n点右上角「刷新」重试");
            BuildGuide(text);
        } else {
            BuildGuide("正在加载…");
        }
        return;
    }
    lv_obj_t* page = CreatePageBox();
    const lv_font_t* caption = UiFont(UiFontRole::Caption);
    lv_coord_t y = UiSy(8);

    // 概况行：左边条数与同步时间，右边页码
    s_ui.summary = Box(page, LV_HOR_RES - 2 * kPad, caption->line_height);
    lv_obj_set_pos(s_ui.summary, kPad, y);
    lv_obj_t* summary_left = Label(s_ui.summary, "", caption);
    lv_obj_align(summary_left, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t* summary_page = Label(s_ui.summary, "", caption);
    lv_obj_align(summary_page, LV_ALIGN_RIGHT_MID, 0, 0);
    y += caption->line_height + UiSy(6);

    // 设备筛选：接口给出设备列表时才出现
    if (!list->devices.empty()) {
        std::string text = "设备：" + (s_device.empty() ? std::string("全部") : s_device) + "  ›";
        lv_obj_t* device = Label(page, text.c_str(), UiFont(UiFontRole::CaptionEmphasis));
        lv_obj_set_pos(device, kPad, y);
        lv_obj_add_flag(device, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(device, UiSy(12));
        HapticAttachClick(device);
        lv_obj_add_event_cb(device, OnDeviceClicked, LV_EVENT_CLICKED, nullptr);
        y += caption->line_height + UiSy(6);
    }

    // 服务器上的千问授权失效：列表仍显示缓存，顶部一条提示
    if (list->auth == MinutesAuth::NeedReauth || list->auth == MinutesAuth::NotConfigured) {
        const char* text = list->auth == MinutesAuth::NeedReauth ? "需要重新授权（在服务器上运行授权脚本）"
                                                                  : "服务器还没有授权千问听记（在服务器上运行授权脚本）";
        lv_obj_t* banner = Box(page, LV_HOR_RES - 2 * kPad, LV_SIZE_CONTENT);
        lv_obj_set_pos(banner, kPad, y);
        lv_obj_set_style_bg_color(banner, UiColorForeground(), 0);
        lv_obj_set_style_bg_opa(banner, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(banner, UiSx(8), 0);
        lv_obj_set_style_pad_all(banner, UiSx(10), 0);
        lv_obj_t* label = Label(banner, text, UiFont(UiFontRole::CaptionEmphasis));
        lv_obj_set_width(label, LV_HOR_RES - 2 * kPad - 2 * UiSx(10));
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_color(label, UiColorBackground(), 0);
        lv_obj_update_layout(banner);
        y += lv_obj_get_height(banner) + UiSy(6);
    }

    lv_obj_t* top_rule = Box(page, LV_HOR_RES - 2 * kPad, 1);
    lv_obj_set_pos(top_rule, kPad, y);
    lv_obj_set_style_bg_color(top_rule, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(top_rule, LV_OPA_COVER, 0);
    y += 1;

    std::vector<size_t> visible;
    for (size_t i = 0; i < list->rows.size(); ++i) {
        if (RowVisible(list->rows[i])) {
            visible.push_back(i);
        }
    }
    const lv_coord_t row_h = RowHeight();
    const int per_page = std::max<int>(1, static_cast<int>((s_ui.view_h - y) / row_h));
    s_list_pages = std::max<int>(1, (static_cast<int>(visible.size()) + per_page - 1) / per_page);
    s_list_page = std::clamp(s_list_page, 0, s_list_pages - 1);
    if (visible.empty()) {
        lv_obj_t* empty = Label(page, s_filter == Filter::All ? "还没有听记" : "没有符合条件的听记", UiFont());
        lv_obj_align(empty, LV_ALIGN_CENTER, 0, 0);
    }
    const size_t first = static_cast<size_t>(s_list_page * per_page);
    for (size_t i = first; i < visible.size() && i < first + per_page; ++i) {
        BuildRow(page, list->rows[visible[i]], visible[i], y, row_h);
        y += row_h;
    }
    UpdateSummary();
}

// ---- 详情视图 ---------------------------------------------------------------------

static bool IsSentenceEnd(const std::string& text) {
    static const char* kEnds[] = {"。", "！", "？", "；", "：", "，", ".", "!", "?", ";", ":", ","};
    for (const char* end : kEnds) {
        const size_t n = std::strlen(end);
        if (text.size() >= n && text.compare(text.size() - n, n, end) == 0) {
            return true;
        }
    }
    return false;
}

// 摘要段落：「· 」开头为列表项；短且不以标点结尾的当小标题；网关遗留的「图片」占位与重复的「主题/时间/参与人」行跳过
static void AddParagraph(MinutesDoc& doc, const std::string& paragraph, int anchor) {
    if (paragraph == "图片" || ((StartsWith(paragraph, "主题:") || StartsWith(paragraph, "主题：")) &&
                                paragraph.find("时间") != std::string::npos)) {
        return;
    }
    static const char* kBullets[] = {"· ", "☐ ", "☑ ", "- ", "• "};
    for (const char* prefix : kBullets) {
        if (StartsWith(paragraph, prefix)) {
            const std::string text = paragraph.substr(std::strlen(prefix));
            if (!text.empty()) {
                doc.Add(MinutesBlockKind::Bullet, text, anchor);
            }
            return;
        }
    }
    if (Utf8Count(paragraph) <= 18 && !IsSentenceEnd(paragraph)) {
        doc.Add(MinutesBlockKind::Heading, paragraph, anchor);
    } else {
        doc.Add(MinutesBlockKind::Text, paragraph, anchor);
    }
}

static void BuildDetailDoc(const MinutesDetail& detail) {
    s_doc.Clear();
    const MinutesRow& row = detail.row;
    s_doc.Add(MinutesBlockKind::Title, row.title.empty() ? "未命名听记" : row.title);
    std::string meta = row.when;
    if (!row.dur.empty()) {
        meta.append(meta.empty() ? "" : " · ").append(row.dur);
    }
    if (!row.state_text.empty()) {
        meta.append(meta.empty() ? "" : " · ").append(row.state_text);
    }
    if (!row.device.empty()) {
        meta.append(" · ").append(row.device);
    }
    if (!meta.empty()) {
        s_doc.Add(MinutesBlockKind::Meta, meta);
    }
    if (!detail.speakers.empty()) {
        std::string speakers = "发言人：";
        for (size_t i = 0; i < detail.speakers.size(); ++i) {
            speakers.append(i == 0 ? "" : "、").append(detail.speakers[i]);
        }
        s_doc.Add(MinutesBlockKind::Meta, speakers);
    }
    if (detail.auth == MinutesAuth::NeedReauth) {
        s_doc.Add(MinutesBlockKind::Meta, "（需要重新授权：在服务器上运行授权脚本；以下为已同步的内容）");
    }

    s_doc.Add(MinutesBlockKind::Section, "摘要", kAnchorSummary);
    if (detail.paragraphs.empty()) {
        s_doc.Add(MinutesBlockKind::Text, row.processing ? "纪要生成中，完成后会提醒。" : "这条听记没有摘要。");
    }
    for (const auto& paragraph : detail.paragraphs) {
        AddParagraph(s_doc, paragraph, -1);
    }
    if (!detail.points.empty()) {
        s_doc.Add(MinutesBlockKind::Section, "要点", kAnchorPoints);
        for (const auto& point : detail.points) {
            s_doc.Add(MinutesBlockKind::Bullet, point);
        }
    }
    if (!detail.keywords.empty()) {
        s_doc.Add(MinutesBlockKind::Section, "关键词", kAnchorKeywords);
        std::string words;
        for (size_t i = 0; i < detail.keywords.size(); ++i) {
            words.append(i == 0 ? "" : "、").append(detail.keywords[i]);
        }
        s_doc.Add(MinutesBlockKind::Text, words);
    }
    s_doc_has_todos = !detail.todos.empty();
    if (s_doc_has_todos) {
        s_doc.Add(MinutesBlockKind::Section, "行动项（" + std::to_string(detail.todos.size()) + "）", kAnchorTodos);
        for (const auto& todo : detail.todos) {
            std::string sub;
            if (!todo.owner.empty()) {
                sub.append("负责人 ").append(todo.owner);
            }
            if (todo.due > 0) {
                sub.append(sub.empty() ? "" : " · ").append("截止 ").append(FormatDay(todo.due));
            }
            if (todo.done) {
                sub.append(sub.empty() ? "" : " · ").append("已完成");
            }
            s_doc.AddTodo(todo.text, sub, todo.done);
        }
    }
}

static lv_coord_t DocHeight() {
    // 底部留一行给页码
    return s_ui.view_h - UiSy(12) - UiFont(UiFontRole::Caption)->line_height - UiSy(10);
}

static void RenderDoc(const MinutesDoc& doc, int page, const std::string& page_text) {
    lv_obj_t* box = CreatePageBox();
    doc.Render(box, page, kPad, UiSy(12));
    if (!page_text.empty()) {
        lv_obj_t* label = Label(box, page_text.c_str(), UiFont(UiFontRole::Caption));
        lv_obj_align(label, LV_ALIGN_BOTTOM_RIGHT, -kPad, -UiSy(6));
    }
}

static void BuildDetail() {
    if (!s_shown_detail) {
        if (s_shown_detail_state.error != MinutesError::None && !s_shown_detail_state.loading) {
            std::string text = MinutesErrorText(s_shown_detail_state.error);
            text.append("\n\n点右上角「刷新」重试");
            BuildGuide(text);
        } else {
            BuildGuide("正在加载纪要…");
        }
        return;
    }
    if (s_doc.Empty()) {
        BuildDetailDoc(*s_shown_detail);
    }
    s_doc.Layout(LV_HOR_RES - 2 * kPad, DocHeight());
    s_doc_page = std::clamp(s_doc_page, 0, s_doc.PageCount() - 1);
    char page[24] = "";
    if (s_doc.PageCount() > 1) {
        std::snprintf(page, sizeof(page), "%d / %d", s_doc_page + 1, s_doc.PageCount());
    }
    RenderDoc(s_doc, s_doc_page, page);
}

// ---- 逐字稿视图 -------------------------------------------------------------------

static void BuildTranscriptDoc(const MinutesTranscript& transcript) {
    s_tr_doc.Clear();
    if (transcript.items.empty()) {
        s_tr_doc.Add(MinutesBlockKind::Notice, "这一页没有内容");
        return;
    }
    for (const auto& item : transcript.items) {
        std::string head = item.speaker.empty() ? "发言人" : item.speaker;
        if (!item.ts.empty()) {
            head.append(" · ").append(item.ts);
        }
        s_tr_doc.Add(MinutesBlockKind::Heading, head);
        s_tr_doc.Add(MinutesBlockKind::Text, item.text);
    }
}

static void BuildTranscript() {
    if (!s_shown_tr) {
        if (s_shown_tr_state.error != MinutesError::None && !s_shown_tr_state.loading) {
            std::string text = MinutesErrorText(s_shown_tr_state.error);
            text.append("\n\n点右上角「刷新」重试");
            BuildGuide(text);
        } else {
            BuildGuide("正在加载逐字稿…");
        }
        return;
    }
    if (s_tr_doc.Empty()) {
        BuildTranscriptDoc(*s_shown_tr);
    }
    s_tr_doc.Layout(LV_HOR_RES - 2 * kPad, DocHeight());
    if (s_tr_to_last) {
        s_tr_sub = s_tr_doc.PageCount() - 1;
        s_tr_to_last = false;
    }
    s_tr_sub = std::clamp(s_tr_sub, 0, s_tr_doc.PageCount() - 1);
    std::string page;
    if (s_tr_doc.PageCount() > 1) {
        page = std::to_string(s_tr_sub + 1) + " / " + std::to_string(s_tr_doc.PageCount());
    }
    RenderDoc(s_tr_doc, s_tr_sub, page);
}

// ---- 视图切换 ---------------------------------------------------------------------

static void SyncFooter() {
    if (s_view == View::List) {
        const char* texts[kFooterCells] = {"全部", "有待办", "处理中"};
        const bool enabled[kFooterCells] = {true, true, true};
        SetFooter(texts, static_cast<int>(s_filter), enabled);
    } else if (s_view == View::Detail) {
        const char* texts[kFooterCells] = {"摘要", "行动项", "查看逐字稿"};
        const bool enabled[kFooterCells] = {s_shown_detail != nullptr, s_doc_has_todos && s_shown_detail != nullptr,
                                            true};
        SetFooter(texts, -1, enabled);
    } else {
        char middle[40];
        if (s_tr_pages > 0) {
            std::snprintf(middle, sizeof(middle), "第 %d / %d 页", s_tr_page, s_tr_pages);
        } else {
            std::snprintf(middle, sizeof(middle), "第 %d 页", s_tr_page);
        }
        const char* texts[kFooterCells] = {"上一页", middle, "下一页"};
        const bool enabled[kFooterCells] = {true, false, true};
        SetFooter(texts, -1, enabled);
    }
}

static void ShowView(View view) try {
    if (s_ui.screen == nullptr) {
        return;
    }
    s_view = view;
    lv_obj_clean(s_ui.content);
    s_ui.summary = nullptr;
    static const char* const kTitles[] = {"听记", "纪要", "逐字稿"};
    lv_label_set_text(s_ui.title, kTitles[static_cast<int>(view)]);
    switch (view) {
        case View::List:
            BuildList();
            break;
        case View::Detail:
            BuildDetail();
            break;
        case View::Transcript:
            BuildTranscript();
            break;
    }
    SyncFooter();
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=update_ui result=no_memory");
    ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
}

// 从缓存取最新快照；有变化时重建当前视图（只有加载状态变了的列表只改概况行，少刷一次墨水屏）
static void Refresh(bool force) {
    if (s_ui.screen == nullptr) {
        return;
    }
    const std::string notice = MinutesTakeNotice();
    if (!notice.empty()) {
        ScreenShowToast(notice.c_str());
    }
    const MinutesConfig config = MinutesGetConfig();
    bool rebuild = force || config != s_shown_config;
    s_shown_config = config;
    if (s_view == View::List) {
        const MinutesListPtr list = MinutesGetList();
        const MinutesFetchState state = MinutesListState();
        const bool state_changed = state.loading != s_shown_list_state.loading || state.error != s_shown_list_state.error;
        if (list != s_shown_list) {
            rebuild = true;
        } else if (state_changed && (!list || s_ui.summary == nullptr)) {
            rebuild = true;  // 没有列表时显示的是加载 / 出错说明
        }
        s_shown_list = list;
        s_shown_list_state = state;
        if (!rebuild && state_changed) {
            UpdateSummary();
        }
    } else if (s_view == View::Detail) {
        const MinutesDetailPtr detail = MinutesGetDetail(s_detail_id);
        const MinutesFetchState state = MinutesDetailState(s_detail_id);
        if (detail != s_shown_detail) {
            s_doc.Clear();  // 内容变了才重新断行
            rebuild = true;
        } else if (!detail && (state.loading != s_shown_detail_state.loading ||
                               state.error != s_shown_detail_state.error)) {
            rebuild = true;
        }
        s_shown_detail = detail;
        s_shown_detail_state = state;
    } else {
        const MinutesTranscriptPtr transcript = MinutesGetTranscript(s_detail_id, s_tr_page);
        const MinutesFetchState state = MinutesTranscriptState(s_detail_id, s_tr_page);
        if (transcript != s_shown_tr) {
            s_tr_doc.Clear();
            rebuild = true;
            if (transcript) {
                s_tr_pages = transcript->pages;
            }
        } else if (!transcript && (state.loading != s_shown_tr_state.loading || state.error != s_shown_tr_state.error)) {
            rebuild = true;
        }
        s_shown_tr = transcript;
        s_shown_tr_state = state;
    }
    if (rebuild) {
        ShowView(s_view);
    }
}

// 后台任务完成一项请求：投递到 UI 任务，带上当时的页面代次
static void OnServiceChanged() {
    const auto gen = static_cast<uintptr_t>(s_generation.load());
    ScreenLvAsync(
        [](void* context) {
            if (!s_page.IsCurrent(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context)))) {
                return;  // 已离页：迟到的通知丢弃（数据留在缓存里，下次进来直接用）
            }
            Refresh(false);
        },
        reinterpret_cast<void*>(gen));
}

static void OpenTranscript(int page, bool to_last) {
    s_tr_page = std::max(1, page);
    s_tr_sub = 0;
    s_tr_to_last = to_last;
    s_shown_tr.reset();
    s_tr_doc.Clear();
    MinutesRequestTranscript(s_detail_id, s_tr_page);
    s_view = View::Transcript;
    s_shown_tr = MinutesGetTranscript(s_detail_id, s_tr_page);
    s_shown_tr_state = MinutesTranscriptState(s_detail_id, s_tr_page);
    if (s_shown_tr) {
        s_tr_pages = s_shown_tr->pages;
    }
    RequestView(View::Transcript);
}

static void OpenDetail(const std::string& id) {
    s_detail_id = id;
    s_doc.Clear();
    s_doc_page = 0;
    MinutesMarkSeen(id);
    MinutesRequestDetail(id);
    s_shown_detail = MinutesGetDetail(id);
    s_shown_detail_state = MinutesDetailState(id);
    RequestView(View::Detail);
}

static void RefreshCurrent() {
    switch (s_view) {
        case View::List:
            MinutesRequestList(s_device);
            break;
        case View::Detail:
            MinutesRequestDetail(s_detail_id);
            break;
        case View::Transcript:
            MinutesRequestTranscript(s_detail_id, s_tr_page);
            break;
    }
    Refresh(false);
}

// ---- 翻页与返回 -------------------------------------------------------------------

static bool PageBy(int delta) {
    switch (s_view) {
        case View::List: {
            const int page = s_list_page + delta;
            if (!s_shown_list || page < 0 || page >= s_list_pages) {
                return false;
            }
            s_list_page = page;
            RequestView(View::List);
            return true;
        }
        case View::Detail: {
            const int page = s_doc_page + delta;
            if (!s_shown_detail || page < 0 || page >= s_doc.PageCount()) {
                return false;
            }
            s_doc_page = page;
            RequestView(View::Detail);
            return true;
        }
        case View::Transcript:
        default: {
            if (s_shown_tr) {
                const int sub = s_tr_sub + delta;
                if (sub >= 0 && sub < s_tr_doc.PageCount()) {
                    s_tr_sub = sub;
                    RequestView(View::Transcript);
                    return true;
                }
            }
            // 跨网关页：自动请求上一页 / 下一页
            if (delta > 0 && (s_tr_pages == 0 || s_tr_page < s_tr_pages) && s_shown_tr) {
                OpenTranscript(s_tr_page + 1, false);
                return true;
            }
            if (delta < 0 && s_tr_page > 1) {
                OpenTranscript(s_tr_page - 1, true);
                return true;
            }
            return false;
        }
    }
}

// 返回上一层；已在列表返回 false（交给系统返回）
static bool GoBack() {
    if (s_view == View::Transcript) {
        RequestView(View::Detail);
        return true;
    }
    if (s_view == View::Detail) {
        s_shown_list.reset();  // 回列表时按缓存重建（期间可能有新数据）
        s_shown_list = MinutesGetList();
        s_shown_list_state = MinutesListState();
        RequestView(View::List);
        return true;
    }
    return false;
}

static bool TurnByGesture(void*, int delta) {
    if (s_view == View::List && delta < 0 && s_list_page == 0) {
        RefreshCurrent();  // 第一页再往下拉：刷新
        return true;
    }
    return PageBy(delta);
}

static void OnFooterClicked(lv_event_t* event) {
    const int index = static_cast<int>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    if (s_view == View::List) {
        s_filter = static_cast<Filter>(index);
        s_list_page = 0;
        RequestView(View::List);
    } else if (s_view == View::Detail) {
        if (index == 2) {
            OpenTranscript(1, false);
            return;
        }
        const int page = s_doc.AnchorPage(index == 0 ? kAnchorSummary : kAnchorTodos);
        s_doc_page = index == 0 ? 0 : std::max(0, page);
        RequestView(View::Detail);
    } else if (index != 1) {
        PageBy(index == 0 ? -1 : 1);
    }
}

static void OnBackClicked(lv_event_t*) {
    if (!GoBack()) {
        ScreenNavigateBack();
    }
}

static bool OnVkKey(const char* key) {
    if (std::strcmp(key, "vk_home") == 0) {
        return GoBack();
    }
    const bool prev = std::strcmp(key, "vk_prev") == 0;
    const bool next = std::strcmp(key, "vk_next") == 0;
    if (!prev && !next) {
        return false;
    }
    if (PageBy(prev ? -1 : 1) || next) {
        return true;
    }
    // 已在第一页再按上一页：子视图回上一层，列表交给系统返回
    return GoBack();
}

static bool OnPageKey(const char* key, bool long_press) {
    if (!long_press) {
        PageBy(std::strcmp(key, "vk_next") == 0 ? 1 : -1);
    }
    return true;  // 到头也算已消费，不触发返回
}

static bool VolumeKeysTurnPages() {
    return s_ui.screen != nullptr;
}

// ---- 生命周期 ---------------------------------------------------------------------

static void Poll() {
    if (s_ui.screen == nullptr || s_power_paused) {
        return;
    }
    const std::string open = MinutesTakeOpenRequest();
    if (!open.empty()) {
        OpenDetail(open);
        return;
    }
    // 前台轮询新纪要（后台提醒是下一阶段）；配置没好时不轮询
    const int64_t now = esp_timer_get_time();
    if (s_shown_config == MinutesConfig::Ok && now - s_events_at_us >= kEventsIntervalUs) {
        s_events_at_us = now;
        MinutesRequestEvents();
    }
}

static void OnPower(UiPagePowerEvent event) {
    if (event == UiPagePowerEvent::PauseApplications) {
        s_power_paused = true;
        SyncPowerHolds();
    } else if (event == UiPagePowerEvent::ResumeApplications) {
        s_power_paused = false;
        SyncPowerHolds();
        s_events_at_us = 0;  // 唤醒后马上看一次新纪要
    }
}

static void OnLeave() {
    MinutesSetListener(nullptr);
    s_ui = {};
    s_shown_list.reset();
    s_shown_detail.reset();
    s_shown_tr.reset();
    s_doc.Clear();
    s_tr_doc.Clear();
    SyncPowerHolds();
}

lv_obj_t* MinutesScreen::Create() {
    s_ui = {};
    s_view = View::List;
    s_list_page = 0;
    s_shown_list.reset();
    s_shown_list_state = {};
    s_shown_detail.reset();
    s_shown_tr.reset();
    s_doc.Clear();
    s_tr_doc.Clear();
    s_events_at_us = 0;
    ScreenSetIsHome(false);

    lv_obj_t* scr = lv_obj_create(nullptr);
    s_ui.screen = scr;
    lv_obj_set_style_bg_color(scr, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(scr, UiFont(), 0);
    lv_obj_set_style_text_color(scr, UiColorForeground(), 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    const EpdStatusBar status_bar = ScreenCreateStatusBar(scr);

    // 刊头：返回 · 标题 ……… 刷新
    lv_obj_t* title_row = Box(scr, LV_HOR_RES, kTitleH);
    lv_obj_set_pos(title_row, 0, status_bar.height);
    lv_obj_set_style_border_side(title_row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(title_row, 1, 0);
    lv_obj_set_style_border_color(title_row, UiColorForeground(), 0);
    lv_obj_t* back = SettingsCreateBackButton(title_row, OnBackClicked);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, UiSx(6), 0);
    s_ui.title = Label(title_row, "听记", UiFont(UiFontRole::TitleEmphasis));
    lv_obj_align_to(s_ui.title, back, LV_ALIGN_OUT_RIGHT_MID, UiSx(8), 0);
    s_ui.action = Label(title_row, "刷新", UiFont(UiFontRole::Body));
    lv_obj_align(s_ui.action, LV_ALIGN_RIGHT_MID, -kPad, 0);
    lv_obj_add_flag(s_ui.action, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_ui.action, UiSy(14));
    HapticAttachClick(s_ui.action);
    lv_obj_add_event_cb(
        s_ui.action, [](lv_event_t*) { RefreshCurrent(); }, LV_EVENT_CLICKED, nullptr);

    s_ui.content_top = status_bar.height + kTitleH;
    s_ui.view_h = LV_VER_RES - s_ui.content_top - kFooterH;
    s_ui.content = Box(scr, LV_HOR_RES, s_ui.view_h);
    lv_obj_set_pos(s_ui.content, 0, s_ui.content_top);
    CreateFooter(scr);

    VkKeyScreenDesc keys{MinutesScreen::Create, OnVkKey};
    keys.on_page_key = OnPageKey;
    keys.volume_keys_turn_pages = VolumeKeysTurnPages;
    VkKey_AttachScreen(scr, kScreenId, keys);
    s_page.Bind(scr, {Poll, OnPower, OnLeave, kPollMs});
    s_generation.store(s_page.Generation());  // Bind 之后再取代次
    MinutesSetListener(OnServiceChanged);

    s_power_paused = StandbyPresentation::IsActive();
    SyncPowerHolds();

    // 先用缓存把页面画出来，再请求刷新（网关内容未变时回 204，不重画）
    s_shown_config = MinutesGetConfig();
    s_shown_list = MinutesGetList();
    MinutesRequestList(s_device);
    s_shown_list_state = MinutesListState();
    const std::string open = MinutesTakeOpenRequest();
    if (!open.empty()) {
        s_detail_id = open;
        MinutesMarkSeen(open);
        MinutesRequestDetail(open);
        s_shown_detail = MinutesGetDetail(open);
        s_shown_detail_state = MinutesDetailState(open);
        s_view = View::Detail;
    }
    ShowView(s_view);
    return scr;
}

void MinutesScreen::InstallHooks() {
    // 调试通道 minutes_open：在串口任务里调用，只投递；本页在前台由 Poll 取走请求，否则先打开本页
    MinutesSetOpenHook([] {
        ScreenLvAsync([](void*) {
            const char* active = VkKey_ActiveScreen();
            if (active != nullptr && std::strcmp(active, kScreenId) == 0) {
                return;  // Poll 会取走
            }
            UiOpenApp(UiAppId::Minutes);
        });
    });
}
