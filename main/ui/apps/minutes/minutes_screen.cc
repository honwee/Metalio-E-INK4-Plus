// 听记页面（千问听记 / QwenNote A1、A2 会议录音的客户端）：会议列表、纪要详情、逐字稿三个视图共用一个屏幕
// （页面名 minutes），另有前台时顶部浮出的新纪要提醒卡片。数据全部来自 business/minutes（后台任务请求网关、
// 内存缓存）；本文件只在 UI 任务里运行，读内存快照、排版、翻页。后台每完成一项请求经 ScreenLvAsync 通知本页，
// 回来先核对页面代次，离页的迟到通知直接丢弃。
//
// 版式按设计稿 design/minutes/minutes_ui.png（整机方向 C「柔和纸感」）：白底黑字、2px 圆角线框卡片、
// 线条图标、大点击区；字号用内置 25/30，标题 30 粗体。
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
#include "ui/common/drawing/font/font_awesome.h"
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

LV_FONT_DECLARE(font_awesome_30_1);

static constexpr const char* kTag = "MinutesUi";
static constexpr const char* kScreenId = "minutes";
static constexpr lv_coord_t kPad = UiSx(20);
static constexpr lv_coord_t kStroke = 2;
static constexpr lv_coord_t kCardRadius = UiSx(16);
static constexpr lv_coord_t kPillRadius = UiSx(18);
static constexpr lv_coord_t kButtonH = UiSy(76);
static constexpr lv_coord_t kTouch = UiSx(72);       // 图标按钮的点按区边长
static constexpr uint32_t kPollMs = 1000;
static constexpr int64_t kEventsIntervalUs = 150LL * 1000 * 1000;  // 前台每 2.5 分钟看一次新纪要
static constexpr int64_t kNoticeShowUs = 90LL * 1000 * 1000;       // 提醒卡片没人理时 90 秒后自己收起

// 本文件私有的类型放匿名命名空间：别的页面也有同名的 struct Ui，LTO 下会触发 ODR 冲突
namespace {

enum class View : uint8_t { List, Detail, Transcript };

struct Ui {
    lv_obj_t* screen = nullptr;
    lv_obj_t* frame = nullptr;     // 状态栏以下的整块区域，切视图时清空重建
    lv_obj_t* summary = nullptr;   // 列表刊头的「400 条 · 同步于 HH:MM」（只改文字，不重建）
    lv_obj_t* notice = nullptr;    // 新纪要提醒卡片（屏幕的子对象，不随视图重建）
    lv_obj_t* notice_sub = nullptr;
    lv_coord_t top = 0;            // 状态栏高度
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
// 逐字稿
static int s_tr_page = 1;           // 网关页码（从 1 开始）
static int s_tr_pages = 0;          // 网关总页数；0 = 还不知道
static int s_tr_sub = 0;            // 网关一页在屏上分成的第几屏
static bool s_tr_to_last = false;   // 往回翻到上一网关页时落在它的最后一屏
static MinutesTranscriptPtr s_shown_tr;
static MinutesFetchState s_shown_tr_state;
static MinutesDoc s_tr_doc;
// 新纪要提醒
static MinutesNotice s_notice;
static int64_t s_notice_at_us = 0;

static void ShowView(View view);
static void OpenDetail(const std::string& id);
static void RefreshCurrent();

// ---- 小工具 -----------------------------------------------------------------------

static lv_obj_t* Box(lv_obj_t* parent, lv_coord_t w, lv_coord_t h) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_GESTURE_BUBBLE);
    return obj;
}

static lv_obj_t* Label(lv_obj_t* parent, const char* text, const lv_font_t* font) {
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, UiColorForeground(), 0);
    lv_label_set_text(label, text);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return label;
}

// 单行、超长省略
static lv_obj_t* LineLabel(lv_obj_t* parent, const std::string& text, const lv_font_t* font, lv_coord_t width) {
    return Label(parent, ScreenEllipsizeText(text, font, width).c_str(), font);
}

// 2px 圆角线框
static void StyleFrame(lv_obj_t* obj, lv_coord_t radius, lv_coord_t border = kStroke) {
    lv_obj_set_style_bg_color(obj, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(obj, UiColorForeground(), 0);
    lv_obj_set_style_border_width(obj, border, 0);
    lv_obj_set_style_radius(obj, radius, 0);
}

static void MakeClickable(lv_obj_t* obj, lv_event_cb_t callback, void* user_data = nullptr) {
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(obj);
    lv_obj_add_event_cb(obj, callback, LV_EVENT_CLICKED, user_data);
}

// 圆角小标签：「处理中」「3 项待办」「A2」细框，「新」实心反色
static lv_obj_t* Pill(lv_obj_t* parent, const char* text, bool filled, lv_coord_t radius = kPillRadius) {
    const lv_font_t* font = UiFont(UiFontRole::Caption);
    lv_obj_t* pill = Box(parent, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(pill, UiSx(14), 0);
    lv_obj_set_style_pad_ver(pill, UiSy(2), 0);
    StyleFrame(pill, radius);
    if (filled) {
        lv_obj_set_style_bg_color(pill, UiColorForeground(), 0);
    }
    lv_obj_t* label = Label(pill, text, font);
    if (filled) {
        lv_obj_set_style_text_color(label, UiColorBackground(), 0);
    }
    lv_obj_update_layout(pill);
    return pill;
}

// 字体图标（Font Awesome 30px 线条版里有的：返回箭头、刷新、铃铛、左右尖括号）
static lv_obj_t* Glyph(lv_obj_t* parent, const char* glyph) {
    return Label(parent, glyph, &font_awesome_30_1);
}

// 大点击区的图标按钮
static lv_obj_t* IconButton(lv_obj_t* parent, const char* glyph, lv_event_cb_t callback) {
    lv_obj_t* button = Box(parent, kTouch, kTouch);
    MakeClickable(button, callback);
    lv_obj_center(Glyph(button, glyph));
    return button;
}

// 圆角大按钮：可带左 / 右尖括号
static lv_obj_t* PillButton(lv_obj_t* parent, const char* text, lv_coord_t w, lv_coord_t h, lv_event_cb_t callback,
                            const char* left_glyph = nullptr, const char* right_glyph = nullptr) {
    lv_obj_t* button = Box(parent, w, h);
    StyleFrame(button, UiSx(20));
    MakeClickable(button, callback);
    lv_obj_t* row = Box(button, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, UiSx(12), 0);
    if (left_glyph != nullptr) {
        Glyph(row, left_glyph);
    }
    Label(row, text, UiFont(UiFontRole::TitleEmphasis));
    if (right_glyph != nullptr) {
        Glyph(row, right_glyph);
    }
    lv_obj_center(row);
    return button;
}

static lv_obj_t* Rule(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t w) {
    lv_obj_t* rule = Box(parent, w, 1);
    lv_obj_set_pos(rule, x, y);
    lv_obj_set_style_bg_color(rule, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);
    return rule;
}

// 刊头的声波线条图标：几根圆头竖条
static void DrawWave(lv_obj_t* parent, lv_coord_t x, lv_coord_t y, lv_coord_t h) {
    static constexpr int kHeights[] = {30, 60, 100, 70, 40};  // 相对高度（%）
    const lv_coord_t bar = UiSx(5);
    const lv_coord_t step = UiSx(10);
    for (size_t i = 0; i < sizeof(kHeights) / sizeof(kHeights[0]); ++i) {
        const lv_coord_t bh = std::max<lv_coord_t>(bar, h * kHeights[i] / 100);
        lv_obj_t* stick = Box(parent, bar, bh);
        lv_obj_set_pos(stick, x + static_cast<lv_coord_t>(i) * step, y + (h - bh) / 2);
        lv_obj_set_style_bg_color(stick, UiColorForeground(), 0);
        lv_obj_set_style_bg_opa(stick, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(stick, LV_RADIUS_CIRCLE, 0);
    }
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

static std::string Join(const std::string& a, const std::string& b, const char* sep = " · ") {
    if (a.empty()) {
        return b;
    }
    return b.empty() ? a : a + sep + b;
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

// ---- 分页手势与说明 ---------------------------------------------------------------

static bool TurnByGesture(void*, int delta);

// 正文区：接上下滑翻页手势
static lv_obj_t* CreateBody(lv_coord_t y, lv_coord_t h) {
    lv_obj_t* body = Box(s_ui.frame, LV_HOR_RES, h);
    lv_obj_set_pos(body, 0, y);
    lv_obj_add_flag(body, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(
        body, [](lv_event_t* event) { ScreenHandlePagedGesture(event, TurnByGesture, nullptr); }, LV_EVENT_GESTURE,
        nullptr);
    return body;
}

// 正文区居中的一张说明卡片（未配置、出错、加载中）；retry 为 true 时点卡片重试
static void BuildGuide(lv_obj_t* body, const std::string& text, bool retry) {
    const lv_coord_t width = LV_HOR_RES - 2 * kPad;
    lv_obj_t* card = Box(body, width, LV_SIZE_CONTENT);
    StyleFrame(card, kCardRadius);
    lv_obj_set_style_pad_all(card, UiSx(28), 0);
    lv_obj_t* label = Label(card, text.c_str(), UiFont(UiFontRole::Body));
    lv_obj_set_width(label, width - 2 * UiSx(28));
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(label, UiSy(6), 0);
    if (retry) {
        MakeClickable(card, [](lv_event_t*) { RefreshCurrent(); });
    }
    lv_obj_update_layout(card);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, -UiSy(40));
}

static std::string ErrorGuide(MinutesError error) {
    std::string text = MinutesErrorText(error);
    return text + "\n\n点这里重试";
}

static std::string ConfigGuide(MinutesConfig config) {
    std::string text = config == MinutesConfig::Invalid ? "服务器配置格式不对" : "未配置服务器";
    text.append("\n\n请用 U 盘模式在存储卡放入文件：\nmetalio/e-ink/settings/gateway.txt\n\n第一行：网关地址\n"
                "（如 https://metalio.example.com）\n第二行：设备令牌\n\n放好后点这里重试");
    return text;
}

// 页码小字（多页时才显示）
static void PageMark(lv_obj_t* parent, int page, int pages, lv_coord_t y) {
    if (pages <= 1) {
        return;
    }
    char text[24];
    std::snprintf(text, sizeof(text), "%d / %d", page + 1, pages);
    lv_obj_t* label = Label(parent, text, UiFont(UiFontRole::Caption));
    lv_obj_update_layout(label);
    lv_obj_set_pos(label, (LV_HOR_RES - lv_obj_get_width(label)) / 2, y);
}

// ---- 列表视图 ---------------------------------------------------------------------

static lv_coord_t CardHeight() {
    return UiSy(16) + UiFont(UiFontRole::TitleEmphasis)->line_height + UiSy(4) +
           UiFont(UiFontRole::Caption)->line_height + UiSy(10) + UiFont(UiFontRole::Caption)->line_height + UiSy(4) +
           UiSy(16);
}

static std::string SummaryText() {
    const MinutesListPtr& list = s_shown_list;
    std::string text;
    if (list) {
        if (list->total >= 0) {
            text = std::to_string(list->total) + " 条";
        } else {
            text = std::to_string(list->rows.size()) + " 条";  // 接口还没有总条数：显示本次拿到的条数
        }
        const std::string synced = FormatClock(list->synced_at);
        if (!synced.empty()) {
            text.append(" · 同步于 ").append(synced);
        }
    }
    if (s_shown_list_state.loading) {
        text = Join(text, "刷新中…");
    } else if (s_shown_list_state.error != MinutesError::None && list) {
        text = Join(text, std::string("刷新失败：") + MinutesErrorText(s_shown_list_state.error));
    }
    return text;
}

static void UpdateSummary() {
    if (s_ui.summary == nullptr) {
        return;
    }
    const lv_font_t* font = UiFont(UiFontRole::Caption);
    const lv_coord_t width = LV_HOR_RES - 2 * kPad - UiSx(70) - kTouch;
    lv_label_set_text(s_ui.summary, ScreenEllipsizeText(SummaryText(), font, width).c_str());
}

static void OnRowClicked(lv_event_t* event) {
    const auto index = static_cast<size_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    if (s_shown_list && index < s_shown_list->rows.size()) {
        OpenDetail(s_shown_list->rows[index].id);
    }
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

// 一条会议：圆角卡片（粗体标题、时间 · 时长、状态 / 待办标签；设备标签只在 device 有值时出现）
static void BuildCard(lv_obj_t* parent, const MinutesRow& row, size_t index, lv_coord_t y, lv_coord_t h) {
    const lv_coord_t width = LV_HOR_RES - 2 * kPad;
    const lv_coord_t inner = width - 2 * UiSx(20);
    lv_obj_t* card = Box(parent, width, h);
    lv_obj_set_pos(card, kPad, y);
    StyleFrame(card, kCardRadius);
    MakeClickable(card, OnRowClicked, reinterpret_cast<void*>(static_cast<uintptr_t>(index)));

    const lv_font_t* title_font = UiFont(UiFontRole::TitleEmphasis);
    const lv_font_t* meta_font = UiFont(UiFontRole::Caption);
    const lv_coord_t x = UiSx(20) - kStroke;
    const lv_coord_t title_y = UiSy(16) - kStroke;
    const lv_coord_t meta_y = title_y + title_font->line_height + UiSy(4);
    const lv_coord_t tag_y = meta_y + meta_font->line_height + UiSy(10);

    lv_coord_t title_w = inner;
    if (!row.device.empty()) {
        lv_obj_t* device = Pill(card, row.device.c_str(), false, UiSx(8));
        lv_obj_set_style_pad_hor(device, UiSx(8), 0);
        lv_obj_update_layout(device);
        lv_obj_set_pos(device, x + inner - lv_obj_get_width(device),
                       title_y + (title_font->line_height - lv_obj_get_height(device)) / 2);
        title_w -= lv_obj_get_width(device) + UiSx(12);
    }
    lv_obj_t* title = LineLabel(card, row.title.empty() ? "未命名听记" : row.title, title_font, title_w);
    lv_obj_set_pos(title, x, title_y);

    std::string meta = Join(row.when, row.dur);
    lv_obj_t* meta_label = LineLabel(card, meta, meta_font, inner);
    lv_obj_set_pos(meta_label, x, meta_y);

    // 标签行：新 · 处理中 / N 项待办 / 已完成
    lv_coord_t tag_x = x;
    const auto place = [&](lv_obj_t* pill) {
        lv_obj_set_pos(pill, tag_x, tag_y);
        tag_x += lv_obj_get_width(pill) + UiSx(10);
    };
    if (MinutesIsFresh(row.id)) {
        place(Pill(card, "新", true));
    }
    if (row.processing) {
        place(Pill(card, row.state_text.empty() ? "处理中" : row.state_text.c_str(), false));
    } else if (row.todo_n > 0) {
        place(Pill(card, (std::to_string(row.todo_n) + " 项待办").c_str(), false));
    } else {
        place(Pill(card, "无待办", false));
    }
}

static void OnRefreshClicked(lv_event_t*) {
    RefreshCurrent();
}

static void BuildListHeader(lv_coord_t& y) {
    const lv_font_t* title_font = UiFont(UiFontRole::TitleEmphasis);
    const lv_font_t* caption = UiFont(UiFontRole::Caption);
    const lv_coord_t head_h = UiSy(12) + title_font->line_height + caption->line_height + UiSy(12);
    lv_obj_t* head = Box(s_ui.frame, LV_HOR_RES, head_h);
    lv_obj_set_pos(head, 0, y);
    DrawWave(head, kPad + UiSx(4), UiSy(12), title_font->line_height + caption->line_height);
    const lv_coord_t text_x = kPad + UiSx(70);
    lv_obj_t* title = Label(head, "听记", title_font);
    lv_obj_set_pos(title, text_x, UiSy(12));
    s_ui.summary = Label(head, "", caption);
    lv_obj_set_pos(s_ui.summary, text_x, UiSy(12) + title_font->line_height);
    lv_obj_t* refresh = IconButton(head, FONT_AWESOME_ARROWS_ROTATE, OnRefreshClicked);
    lv_obj_align(refresh, LV_ALIGN_RIGHT_MID, -kPad + UiSx(14), 0);
    UpdateSummary();
    y += head_h;
}

static void BuildList() {
    lv_coord_t y = s_ui.top;
    BuildListHeader(y);
    const lv_coord_t mark_h = UiFont(UiFontRole::Caption)->line_height + UiSy(12);
    const lv_coord_t body_h = LV_VER_RES - y;
    lv_obj_t* body = CreateBody(y, body_h);

    const MinutesConfig config = s_shown_config;
    if (config == MinutesConfig::Missing || config == MinutesConfig::Invalid) {
        BuildGuide(body, ConfigGuide(config), true);
        return;
    }
    if (config == MinutesConfig::NoSd) {
        BuildGuide(body, "读不到存储卡\n\n听记的服务器配置放在存储卡上，\n插好后点这里重试", true);
        return;
    }
    const MinutesListPtr& list = s_shown_list;
    if (!list) {
        const bool failed = s_shown_list_state.error != MinutesError::None && !s_shown_list_state.loading;
        BuildGuide(body, failed ? ErrorGuide(s_shown_list_state.error) : "正在加载…", failed);
        return;
    }
    lv_coord_t top = UiSy(4);
    // 设备筛选：接口给出设备列表时才出现
    if (!list->devices.empty()) {
        lv_obj_t* device = Pill(body, ("设备：" + (s_device.empty() ? std::string("全部") : s_device)).c_str(), false);
        lv_obj_set_pos(device, kPad, top);
        MakeClickable(device, OnDeviceClicked);
        lv_obj_set_ext_click_area(device, UiSy(12));
        top += lv_obj_get_height(device) + UiSy(12);
    }
    // 服务器上的千问授权失效：仍显示缓存，顶部一条反色提示
    if (list->auth == MinutesAuth::NeedReauth || list->auth == MinutesAuth::NotConfigured) {
        const char* text = list->auth == MinutesAuth::NeedReauth ? "需要重新授权（在服务器上运行授权脚本）"
                                                                  : "服务器还没有授权千问听记（在服务器上运行授权脚本）";
        lv_obj_t* banner = Box(body, LV_HOR_RES - 2 * kPad, LV_SIZE_CONTENT);
        lv_obj_set_pos(banner, kPad, top);
        StyleFrame(banner, kCardRadius);
        lv_obj_set_style_bg_color(banner, UiColorForeground(), 0);
        lv_obj_set_style_pad_all(banner, UiSx(14), 0);
        lv_obj_t* label = Label(banner, text, UiFont(UiFontRole::CaptionEmphasis));
        lv_obj_set_width(label, LV_HOR_RES - 2 * kPad - 2 * UiSx(14));
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_color(label, UiColorBackground(), 0);
        lv_obj_update_layout(banner);
        top += lv_obj_get_height(banner) + UiSy(12);
    }
    const lv_coord_t card_h = CardHeight();
    const lv_coord_t gap = UiSy(14);
    const int per_page = std::max<int>(1, static_cast<int>((body_h - top - mark_h + gap) / (card_h + gap)));
    const int count = static_cast<int>(list->rows.size());
    s_list_pages = std::max(1, (count + per_page - 1) / per_page);
    s_list_page = std::clamp(s_list_page, 0, s_list_pages - 1);
    if (count == 0) {
        BuildGuide(body, "还没有听记", false);
        return;
    }
    for (int i = s_list_page * per_page; i < count && i < (s_list_page + 1) * per_page; ++i) {
        BuildCard(body, list->rows[static_cast<size_t>(i)], static_cast<size_t>(i), top, card_h);
        top += card_h + gap;
    }
    PageMark(body, s_list_page, s_list_pages, body_h - mark_h + UiSy(2));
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
static void AddParagraph(MinutesDoc& doc, const std::string& paragraph) {
    if (paragraph == "图片" || ((StartsWith(paragraph, "主题:") || StartsWith(paragraph, "主题：")) &&
                                paragraph.find("时间") != std::string::npos)) {
        return;
    }
    static const char* kBullets[] = {"· ", "☐ ", "☑ ", "- ", "• "};
    for (const char* prefix : kBullets) {
        if (StartsWith(paragraph, prefix)) {
            const std::string text = paragraph.substr(std::strlen(prefix));
            if (!text.empty()) {
                doc.Add(MinutesBlockKind::Bullet, text);
            }
            return;
        }
    }
    doc.Add(Utf8Count(paragraph) <= 18 && !IsSentenceEnd(paragraph) ? MinutesBlockKind::Heading
                                                                     : MinutesBlockKind::Text,
            paragraph);
}

// 摘要、要点、关键词、待办各一张卡片
static void BuildDetailDoc(const MinutesDetail& detail) {
    s_doc.Clear();
    int card = 0;
    if (detail.auth == MinutesAuth::NeedReauth) {
        s_doc.Add(MinutesBlockKind::Meta, "需要重新授权（在服务器上运行授权脚本）；以下为已同步的内容");
    }
    s_doc.SetCard(card++);
    s_doc.AddSection("摘要", MinutesIcon::Summary);
    if (detail.paragraphs.empty()) {
        s_doc.Add(MinutesBlockKind::Text, detail.row.processing ? "纪要生成中，完成后会提醒。" : "这条听记没有摘要。");
    }
    for (const auto& paragraph : detail.paragraphs) {
        AddParagraph(s_doc, paragraph);
    }
    if (!detail.points.empty()) {
        s_doc.SetCard(card++);
        s_doc.AddSection("要点", MinutesIcon::Points);
        for (const auto& point : detail.points) {
            s_doc.Add(MinutesBlockKind::Bullet, point);
        }
    }
    if (!detail.keywords.empty()) {
        s_doc.SetCard(card++);
        s_doc.AddSection("关键词", MinutesIcon::Keywords);
        std::string words;
        for (size_t i = 0; i < detail.keywords.size(); ++i) {
            words.append(i == 0 ? "" : "、").append(detail.keywords[i]);
        }
        s_doc.Add(MinutesBlockKind::Text, words);
    }
    if (!detail.todos.empty()) {
        s_doc.SetCard(card++);
        s_doc.AddSection("待办", MinutesIcon::Todo);
        for (const auto& todo : detail.todos) {
            std::string sub;
            if (!todo.owner.empty()) {
                sub = "负责人：" + todo.owner;
            }
            if (todo.due > 0) {
                sub = Join(sub, FormatDay(todo.due), "    ");
            }
            if (todo.done) {
                sub = Join(sub, "已完成", "    ");
            }
            s_doc.AddTodo(todo.text, sub, todo.done);
        }
    }
    s_doc.SetCard(-1);
}

static void OnBackClicked(lv_event_t*);

// 返回箭头 + 居中标题；返回标题区底部 y
static lv_coord_t BuildTitleBar(const std::string& title) {
    const lv_font_t* font = UiFont(UiFontRole::TitleEmphasis);
    const lv_coord_t bar_h = UiSy(76);
    lv_obj_t* bar = Box(s_ui.frame, LV_HOR_RES, bar_h);
    lv_obj_set_pos(bar, 0, s_ui.top);
    lv_obj_t* back = IconButton(bar, FONT_AWESOME_ARROW_LEFT, OnBackClicked);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, kPad - UiSx(16), 0);
    lv_obj_t* label = LineLabel(bar, title, font, LV_HOR_RES - 2 * (kPad + kTouch));
    lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
    return s_ui.top + bar_h;
}

static lv_coord_t DetailHeader() {
    const MinutesRow* row = s_shown_detail ? &s_shown_detail->row : nullptr;
    if (row == nullptr && s_shown_list) {
        // 详情还没到：先用列表里的标题与时间
        for (const auto& r : s_shown_list->rows) {
            if (r.id == s_detail_id) {
                row = &r;
                break;
            }
        }
    }
    lv_coord_t y = BuildTitleBar(row && !row->title.empty() ? row->title : "纪要");
    if (row == nullptr) {
        return y;
    }
    const lv_font_t* caption = UiFont(UiFontRole::Caption);
    const lv_coord_t width = LV_HOR_RES - 2 * kPad;
    std::string meta = Join(row->when, row->dur);
    if (row->processing) {
        meta = Join(meta, row->state_text.empty() ? "处理中" : row->state_text);
    }
    if (!row->device.empty()) {
        meta = Join(meta, row->device);
    }
    std::vector<std::string> lines = {meta};
    if (s_shown_detail && !s_shown_detail->speakers.empty()) {
        std::string speakers;
        for (const auto& name : s_shown_detail->speakers) {
            speakers = Join(speakers, name);
        }
        lines.push_back(speakers);
    }
    y -= UiSy(10);
    for (const auto& text : lines) {
        if (text.empty()) {
            continue;
        }
        lv_obj_t* label = LineLabel(s_ui.frame, text, caption, width);
        lv_obj_update_layout(label);
        lv_obj_set_pos(label, (LV_HOR_RES - lv_obj_get_width(label)) / 2, y);
        y += caption->line_height + UiSy(2);
    }
    return y + UiSy(10);
}

static void OnTranscriptClicked(lv_event_t*);

static void BuildDetail() {
    const lv_coord_t y = DetailHeader();
    // 底部大按钮「查看逐字稿」
    const lv_coord_t button_y = LV_VER_RES - kButtonH - UiSy(16);
    lv_obj_t* button = PillButton(s_ui.frame, "查看逐字稿", LV_HOR_RES - 2 * kPad, kButtonH, OnTranscriptClicked);
    lv_obj_set_pos(button, kPad, button_y);
    const lv_coord_t mark_h = UiFont(UiFontRole::Caption)->line_height + UiSy(8);
    lv_obj_t* body = CreateBody(y, button_y - y - UiSy(8));
    if (!s_shown_detail) {
        const bool failed = s_shown_detail_state.error != MinutesError::None && !s_shown_detail_state.loading;
        BuildGuide(body, failed ? ErrorGuide(s_shown_detail_state.error) : "正在加载纪要…", failed);
        return;
    }
    if (s_doc.Empty()) {
        BuildDetailDoc(*s_shown_detail);
    }
    const lv_coord_t doc_h = button_y - y - UiSy(8) - mark_h;
    s_doc.Layout(LV_HOR_RES - 2 * kPad, doc_h);
    s_doc_page = std::clamp(s_doc_page, 0, s_doc.PageCount() - 1);
    s_doc.Render(body, s_doc_page, kPad, 0);
    PageMark(body, s_doc_page, s_doc.PageCount(), doc_h + UiSy(2));
}

// ---- 逐字稿视图 -------------------------------------------------------------------

static void BuildTranscriptDoc(const MinutesTranscript& transcript) {
    s_tr_doc.Clear();
    if (transcript.items.empty()) {
        s_tr_doc.Add(MinutesBlockKind::Notice, "没有逐字稿内容");
        return;
    }
    for (const auto& item : transcript.items) {
        s_tr_doc.Add(MinutesBlockKind::Heading, Join(item.speaker.empty() ? "发言人" : item.speaker, item.ts));
        s_tr_doc.Add(MinutesBlockKind::Text, item.text);
    }
}

static bool PageBy(int delta);

static void BuildTranscript() {
    char title[48];
    if (s_tr_pages > 0) {
        std::snprintf(title, sizeof(title), "逐字稿 · 第 %d / %d 页", s_tr_page, s_tr_pages);
    } else {
        std::snprintf(title, sizeof(title), "逐字稿 · 第 %d 页", s_tr_page);
    }
    lv_coord_t y = BuildTitleBar(title);
    Rule(s_ui.frame, kPad, y, LV_HOR_RES - 2 * kPad);
    y += UiSy(14);
    // 底部「‹ 上一页」「下一页 ›」
    const lv_coord_t button_y = LV_VER_RES - kButtonH - UiSy(16);
    const lv_coord_t button_w = (LV_HOR_RES - 2 * kPad) * 2 / 5;
    lv_obj_t* prev = PillButton(s_ui.frame, "上一页", button_w, kButtonH, [](lv_event_t*) { PageBy(-1); },
                                FONT_AWESOME_ANGLE_LEFT);
    lv_obj_set_pos(prev, kPad, button_y);
    lv_obj_t* next = PillButton(s_ui.frame, "下一页", button_w, kButtonH, [](lv_event_t*) { PageBy(1); }, nullptr,
                                FONT_AWESOME_ANGLE_RIGHT);
    lv_obj_set_pos(next, LV_HOR_RES - kPad - button_w, button_y);
    lv_obj_t* body = CreateBody(y, button_y - y - UiSy(12));
    if (!s_shown_tr) {
        const bool failed = s_shown_tr_state.error != MinutesError::None && !s_shown_tr_state.loading;
        BuildGuide(body, failed ? ErrorGuide(s_shown_tr_state.error) : "正在加载逐字稿…", failed);
        return;
    }
    if (s_tr_doc.Empty()) {
        BuildTranscriptDoc(*s_shown_tr);
    }
    s_tr_doc.Layout(LV_HOR_RES - 2 * kPad, button_y - y - UiSy(12));
    if (s_tr_to_last) {
        s_tr_sub = s_tr_doc.PageCount() - 1;
        s_tr_to_last = false;
    }
    s_tr_sub = std::clamp(s_tr_sub, 0, s_tr_doc.PageCount() - 1);
    s_tr_doc.Render(body, s_tr_sub, kPad, 0);
    // 网关的一页在屏上分几屏时，两个按钮中间标出第几屏
    if (s_tr_doc.PageCount() > 1) {
        char text[16];
        std::snprintf(text, sizeof(text), "%d/%d", s_tr_sub + 1, s_tr_doc.PageCount());
        lv_obj_t* mark = Label(s_ui.frame, text, UiFont(UiFontRole::Caption));
        lv_obj_update_layout(mark);
        lv_obj_set_pos(mark, (LV_HOR_RES - lv_obj_get_width(mark)) / 2,
                       button_y + (kButtonH - lv_obj_get_height(mark)) / 2);
    }
}

// ---- 新纪要提醒 -------------------------------------------------------------------

static void HideNotice() {
    if (s_ui.notice != nullptr) {
        lv_obj_delete(s_ui.notice);
    }
    s_ui.notice = nullptr;
    s_ui.notice_sub = nullptr;
    s_notice = {};
}

// 「会议名 · N 项待办」；待办数取列表里的（事件不带待办数，列表刷新后会补上）
static std::string NoticeSubtitle() {
    int todo_n = 0;
    if (s_shown_list) {
        for (const auto& row : s_shown_list->rows) {
            if (row.id == s_notice.id) {
                todo_n = row.todo_n;
                break;
            }
        }
    }
    std::string text = s_notice.title;
    if (todo_n > 0) {
        text = Join(text, std::to_string(todo_n) + " 项待办");
    }
    if (s_notice.count > 1) {
        text = "共 " + std::to_string(s_notice.count) + " 条 · 最新：" + text;
    }
    return text;
}

static void ShowNotice(const MinutesNotice& notice) {
    HideNotice();
    s_notice = notice;
    s_notice_at_us = esp_timer_get_time();
    const lv_coord_t width = LV_HOR_RES - 2 * kPad;
    const lv_coord_t pad = UiSx(22);
    lv_obj_t* card = Box(s_ui.screen, width, LV_SIZE_CONTENT);
    lv_obj_set_pos(card, kPad, s_ui.top + UiSy(8));
    StyleFrame(card, UiSx(20), 3);
    lv_obj_set_style_pad_all(card, pad, 0);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);  // 挡住下面的卡片，免得点穿
    lv_obj_clear_flag(card, LV_OBJ_FLAG_GESTURE_BUBBLE);
    const lv_coord_t text_x = UiSx(64);
    lv_obj_t* bell = Glyph(card, FONT_AWESOME_BELL);
    lv_obj_set_pos(bell, UiSx(4), UiSy(6));
    lv_obj_t* title = Label(card, "新纪要已生成", UiFont(UiFontRole::TitleEmphasis));
    lv_obj_set_pos(title, text_x, 0);
    const lv_font_t* caption = UiFont(UiFontRole::Caption);
    s_ui.notice_sub = LineLabel(card, NoticeSubtitle(), caption, width - 2 * pad - text_x);
    const lv_coord_t sub_y = UiFont(UiFontRole::TitleEmphasis)->line_height + UiSy(2);
    lv_obj_set_pos(s_ui.notice_sub, text_x, sub_y);
    const lv_coord_t button_y = sub_y + caption->line_height + UiSy(16);
    const lv_coord_t button_w = (width - 2 * pad - UiSx(16)) / 2;
    lv_obj_t* view = PillButton(card, "查看", button_w, UiSy(64), [](lv_event_t*) {
        // 在按钮自己的事件里不能删卡片：推迟一拍再收起并打开
        ScreenLvAsync([](void*) {
            const std::string id = s_notice.id;
            HideNotice();
            if (s_ui.screen != nullptr && !id.empty()) {
                OpenDetail(id);
            }
        });
    });
    lv_obj_set_style_border_width(view, 3, 0);
    lv_obj_set_pos(view, 0, button_y);
    lv_obj_t* later = PillButton(card, "稍后", button_w, UiSy(64), [](lv_event_t*) {
        // 在按钮自己的事件里不能删卡片：推迟一拍
        ScreenLvAsync([](void*) { HideNotice(); });
    });
    lv_obj_set_pos(later, button_w + UiSx(16), button_y);
}

static void SyncNoticeSubtitle() {
    if (s_ui.notice_sub == nullptr) {
        return;
    }
    const lv_coord_t width = LV_HOR_RES - 2 * kPad - 2 * UiSx(22) - UiSx(64);
    lv_label_set_text(s_ui.notice_sub,
                      ScreenEllipsizeText(NoticeSubtitle(), UiFont(UiFontRole::Caption), width).c_str());
}

// ---- 视图切换 ---------------------------------------------------------------------

static void ShowView(View view) try {
    if (s_ui.screen == nullptr) {
        return;
    }
    s_view = view;
    lv_obj_clean(s_ui.frame);
    s_ui.summary = nullptr;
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
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=update_ui result=no_memory");
    ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
}

// 从缓存取最新快照；有变化时重建当前视图（只有加载状态变了的列表只改刊头小字，少刷一次墨水屏）
static void Refresh() {
    if (s_ui.screen == nullptr) {
        return;
    }
    const MinutesConfig config = MinutesGetConfig();
    bool rebuild = config != s_shown_config;
    s_shown_config = config;
    // 列表快照各视图都要（详情刊头、提醒的待办数）
    const MinutesListPtr list = MinutesGetList();
    const bool list_changed = list != s_shown_list;
    s_shown_list = list;
    if (s_view == View::List) {
        const MinutesFetchState state = MinutesListState();
        const bool state_changed = state.loading != s_shown_list_state.loading || state.error != s_shown_list_state.error;
        if (list_changed || (state_changed && !list)) {
            rebuild = true;  // 没有列表时显示的是加载 / 出错说明
        }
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
    // 新纪要提醒：只在应用前台（本页）时取走并显示
    const MinutesNotice notice = MinutesTakeNotice();
    if (!notice.id.empty()) {
        ShowNotice(notice);
    } else if (list_changed) {
        SyncNoticeSubtitle();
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
            Refresh();
        },
        reinterpret_cast<void*>(gen));
}

static void OpenTranscript(int page, bool to_last) {
    s_tr_page = std::max(1, page);
    s_tr_sub = 0;
    s_tr_to_last = to_last;
    s_tr_doc.Clear();
    MinutesRequestTranscript(s_detail_id, s_tr_page);
    s_shown_tr = MinutesGetTranscript(s_detail_id, s_tr_page);
    s_shown_tr_state = MinutesTranscriptState(s_detail_id, s_tr_page);
    if (s_shown_tr) {
        s_tr_pages = s_shown_tr->pages;
    }
    RequestView(View::Transcript);
}

static void OnTranscriptClicked(lv_event_t*) {
    s_tr_pages = 0;
    OpenTranscript(1, false);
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
    Refresh();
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
            if (delta > 0 && s_shown_tr && s_tr_page < s_tr_pages) {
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

static void OnBackClicked(lv_event_t*) {
    if (!GoBack()) {
        ScreenNavigateBack();
    }
}

static bool OnVkKey(const char* key) {
    if (std::strcmp(key, "vk_home") == 0) {
        if (s_ui.notice != nullptr) {
            HideNotice();  // 返回键先收起提醒
            return true;
        }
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
        HideNotice();
        OpenDetail(open);
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (s_ui.notice != nullptr && now - s_notice_at_us >= kNoticeShowUs) {
        HideNotice();
    }
    // 前台轮询新纪要（后台提醒是下一阶段）；配置没好时不轮询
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
    s_notice = {};
    s_shown_list.reset();
    s_shown_detail.reset();
    s_shown_tr.reset();
    s_doc.Clear();
    s_tr_doc.Clear();
    SyncPowerHolds();
}

lv_obj_t* MinutesScreen::Create() {
    s_ui = {};
    s_notice = {};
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
    s_ui.top = status_bar.height;
    // 视图区铺满整屏（各视图自己从状态栏下方开始排），切视图时整块清空
    s_ui.frame = Box(scr, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(s_ui.frame, 0, 0);
    lv_obj_move_to_index(s_ui.frame, 0);  // 压在状态栏下面，不挡它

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
