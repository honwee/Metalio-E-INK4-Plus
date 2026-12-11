#include "ui/apps/mos/mos_screen.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <cJSON.h>
#include <esp_log.h>
#include "boards/common/input/input.h"
#include "infra/storage/key_bindings.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/kiosk.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"

namespace {

const char* TAG = "Mos";
constexpr char kScreenId[] = "mos";

// ---------- 数据（网关 /device/data 的 JSON；显示用的文字由网关排好）----------
struct SessionRow {
    std::string id, name, sub, right1, right2;
    bool working = false;
};
struct QuotaWindow {
    std::string label;
    int percent = 0;
};
struct QuotaRow {
    std::string name, sub, reset;
    bool hot = false;
    std::vector<QuotaWindow> windows;
};
struct BalanceRow {
    std::string name, value, note;
};
struct MosData {
    std::string sessions_note, quota_note;
    std::vector<SessionRow> sessions;
    std::vector<QuotaRow> quota;
    std::vector<BalanceRow> balances;
};

enum class View { Sessions, Quota, Standby, Terminal };

// ---------- 布局（普通页面 680 宽）----------
constexpr int kTabsH = 64;
constexpr int kFooterH = 44;
constexpr int kSessionRowH = 96;
constexpr int kQuotaRowH = 92;
constexpr int kBalanceRowH = 70;
constexpr int kPadX = 18;
constexpr int kTerminalCols[] = {56, 72, 44};  // 终端字号三档：中、小、大

struct RowWidgets {
    lv_obj_t* box = nullptr;
    lv_obj_t* dot = nullptr;
    lv_obj_t* labels[4] = {};
    lv_obj_t* fills[2] = {};
    lv_obj_t* percents[2] = {};
};

struct Ui {
    lv_obj_t* screen = nullptr;
    lv_obj_t* tabs[2] = {};
    lv_obj_t* tab_line = nullptr;
    lv_obj_t* note = nullptr;
    lv_obj_t* list = nullptr;
    lv_obj_t* cursor = nullptr;
    lv_obj_t* footer = nullptr;
    std::vector<RowWidgets> rows;
    View built = View::Standby;  // 当前列表是按哪一页搭的
    int built_page = -1;
    int list_h = 0;
};

Ui s_ui;
std::unique_ptr<MosData> s_data;
UiPageLifecycle s_page;
View s_view = View::Sessions;
int s_sel[2] = {0, 0};          // 会话页、额度页各自的选中行
std::string s_sel_session;      // 选中会话的 id：数据刷新后排序变了也跟得住
std::string s_term_id;
int s_term_cols = 0;            // kTerminalCols 的下标
int s_term_offset = 0;          // 终端向上翻了多少行

lv_color_t Fg() { return UiColorForeground(); }
lv_color_t Bg() { return UiColorBackground(); }

lv_obj_t* Box(lv_obj_t* parent, int x, int y, int w, int h) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_size(box, w, h);
    lv_obj_clear_flag(box, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    return box;
}

lv_obj_t* Text(lv_obj_t* parent, int x, int y, int w, const char* text, UiFontRole role,
               lv_text_align_t align = LV_TEXT_ALIGN_LEFT) {
    const lv_font_t* font = UiFont(role);
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, Fg(), 0);
    lv_obj_set_style_text_align(label, align, 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_size(label, w, lv_font_get_line_height(font));
    lv_label_set_text(label, text);
    return label;
}

// 文字没变就不动控件：墨水屏上每次失效都是一次可见的局部刷新
void SetText(lv_obj_t* label, const std::string& text) {
    if (label && std::strcmp(lv_label_get_text(label), text.c_str()) != 0) {
        lv_label_set_text(label, text.c_str());
    }
}

int Tab() { return s_view == View::Quota ? 1 : 0; }

int RowCount() {
    if (!s_data) {
        return 0;
    }
    return static_cast<int>(Tab() == 0 ? s_data->sessions.size() : s_data->quota.size());
}

int RowsPerPage() {
    return std::max(1, s_ui.list_h / (Tab() == 0 ? kSessionRowH : kQuotaRowH));
}

void PlaceCursor() {
    if (!s_ui.cursor) {
        return;
    }
    const int count = RowCount();
    if (count == 0) {
        lv_obj_add_flag(s_ui.cursor, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    const int row_h = Tab() == 0 ? kSessionRowH : kQuotaRowH;
    lv_obj_clear_flag(s_ui.cursor, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_size(s_ui.cursor, LV_HOR_RES - 8, row_h + 2);
    lv_obj_set_pos(s_ui.cursor, 4, (s_sel[Tab()] % RowsPerPage()) * row_h - 1);
    lv_obj_move_foreground(s_ui.cursor);
}

void OnRowClicked(lv_event_t* event);

void BuildSessionRow(int slot, const SessionRow& row) {
    RowWidgets widgets;
    widgets.box = Box(s_ui.list, 0, slot * kSessionRowH, LV_HOR_RES, kSessionRowH);
    lv_obj_set_style_border_side(widgets.box, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(widgets.box, 1, 0);
    lv_obj_set_style_border_color(widgets.box, Fg(), 0);
    lv_obj_add_flag(widgets.box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(widgets.box, OnRowClicked, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<intptr_t>(slot)));
    widgets.dot = Box(widgets.box, kPadX + 2, (kSessionRowH - 22) / 2, 22, 22);
    lv_obj_set_style_radius(widgets.dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(widgets.dot, 3, 0);
    lv_obj_set_style_border_color(widgets.dot, Fg(), 0);
    lv_obj_set_style_bg_color(widgets.dot, Fg(), 0);
    lv_obj_set_style_bg_opa(widgets.dot, row.working ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    widgets.labels[0] = Text(widgets.box, 62, 10, 420, row.name.c_str(), UiFontRole::Emphasis);
    widgets.labels[1] = Text(widgets.box, 62, 52, 420, row.sub.c_str(), UiFontRole::Caption);
    widgets.labels[2] = Text(widgets.box, 490, 10, LV_HOR_RES - 490 - kPadX, row.right1.c_str(), UiFontRole::Body, LV_TEXT_ALIGN_RIGHT);
    widgets.labels[3] = Text(widgets.box, 490, 52, LV_HOR_RES - 490 - kPadX, row.right2.c_str(), UiFontRole::Caption, LV_TEXT_ALIGN_RIGHT);
    s_ui.rows.push_back(widgets);
}

void UpdateSessionRow(RowWidgets& widgets, const SessionRow& row) {
    SetText(widgets.labels[0], row.name);
    SetText(widgets.labels[1], row.sub);
    SetText(widgets.labels[2], row.right1);
    SetText(widgets.labels[3], row.right2);
    const lv_opa_t opa = row.working ? LV_OPA_COVER : LV_OPA_TRANSP;
    if (lv_obj_get_style_bg_opa(widgets.dot, LV_PART_MAIN) != opa) {
        lv_obj_set_style_bg_opa(widgets.dot, opa, 0);
    }
}

constexpr int kBarX = 284, kBarW = 160, kBarH = 16;

void BuildQuotaRow(int slot, const QuotaRow& row) {
    RowWidgets widgets;
    widgets.box = Box(s_ui.list, 0, slot * kQuotaRowH, LV_HOR_RES, kQuotaRowH);
    lv_obj_set_style_border_side(widgets.box, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(widgets.box, 1, 0);
    lv_obj_set_style_border_color(widgets.box, Fg(), 0);
    widgets.labels[0] = Text(widgets.box, kPadX, 12, 214, row.name.c_str(), UiFontRole::CaptionEmphasis);
    if (row.hot) {  // 快用完的账号：名字反白
        lv_obj_set_style_bg_color(widgets.labels[0], Fg(), 0);
        lv_obj_set_style_bg_opa(widgets.labels[0], LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(widgets.labels[0], Bg(), 0);
        lv_obj_set_style_pad_hor(widgets.labels[0], 6, 0);
        lv_obj_set_width(widgets.labels[0], LV_SIZE_CONTENT);
        lv_obj_set_style_max_width(widgets.labels[0], 214, 0);
    }
    widgets.labels[1] = Text(widgets.box, kPadX, 50, 214, row.sub.c_str(), UiFontRole::Caption);
    const int count = std::min<int>(2, row.windows.size());
    const int line_h = lv_font_get_line_height(UiFont(UiFontRole::Caption));
    for (int i = 0; i < count; ++i) {
        const int y = count == 2 ? 12 + i * 38 : (kQuotaRowH - line_h) / 2;
        Text(widgets.box, 238, y, 44, row.windows[i].label.c_str(), UiFontRole::Caption);
        lv_obj_t* bar = Box(widgets.box, kBarX, y + (line_h - kBarH) / 2, kBarW, kBarH);
        lv_obj_set_style_border_width(bar, 2, 0);
        lv_obj_set_style_border_color(bar, Fg(), 0);
        widgets.fills[i] = Box(bar, 0, 0, kBarW * std::clamp(row.windows[i].percent, 0, 100) / 100, kBarH);
        lv_obj_set_style_bg_color(widgets.fills[i], Fg(), 0);
        lv_obj_set_style_bg_opa(widgets.fills[i], LV_OPA_COVER, 0);
        char text[8];
        snprintf(text, sizeof(text), "%d%%", row.windows[i].percent);
        widgets.percents[i] = Text(widgets.box, kBarX + kBarW + 4, y, 70, text, UiFontRole::Caption, LV_TEXT_ALIGN_RIGHT);
    }
    widgets.labels[2] = Text(widgets.box, 524, (kQuotaRowH - line_h) / 2, LV_HOR_RES - 524 - kPadX, row.reset.c_str(),
                             UiFontRole::Caption, LV_TEXT_ALIGN_RIGHT);
    s_ui.rows.push_back(widgets);
}

void SetHeader() {
    if (!s_ui.note) {
        return;
    }
    const int tab = Tab();
    for (int i = 0; i < 2; ++i) {
        lv_obj_set_style_text_font(s_ui.tabs[i], UiFont(i == tab ? UiFontRole::Emphasis : UiFontRole::Body), 0);
    }
    lv_obj_set_pos(s_ui.tab_line, kPadX + tab * 96, kTabsH - 8);
    SetText(s_ui.note, !s_data ? std::string("正在连接网关…") : (tab == 0 ? s_data->sessions_note : s_data->quota_note));
}

void SetFooter() {
    if (!s_ui.footer) {
        return;
    }
    const int count = RowCount();
    const int per_page = RowsPerPage();
    char text[96];
    if (count > per_page) {
        snprintf(text, sizeof(text), "%s    %d / %d", Tab() == 0 ? "音量键选择  AI 键打开终端" : "音量键选择",
                 s_sel[Tab()] / per_page + 1, (count + per_page - 1) / per_page);
    } else {
        snprintf(text, sizeof(text), "%s", Tab() == 0 ? "音量键选择    AI 键打开终端    左右键换页" : "右列是重置时间    左右键换页");
    }
    SetText(s_ui.footer, text);
}

// 重搭当前页的列表。只在换页、翻页或行数变了时调用；数据小变动走 Refresh 原地改文字。
void Rebuild() {
    if (!s_ui.list) {
        return;
    }
    lv_obj_clean(s_ui.list);
    s_ui.rows.clear();
    s_ui.cursor = nullptr;
    s_ui.built = s_view;
    const int tab = Tab();
    const int count = RowCount();
    s_sel[tab] = std::clamp(s_sel[tab], 0, std::max(0, count - 1));
    const int per_page = RowsPerPage();
    const int first = s_sel[tab] / per_page * per_page;
    s_ui.built_page = first / per_page;
    if (s_data) {
        for (int i = first; i < std::min(count, first + per_page); ++i) {
            if (tab == 0) {
                BuildSessionRow(i - first, s_data->sessions[i]);
            } else {
                BuildQuotaRow(i - first, s_data->quota[i]);
            }
        }
        if (tab == 1 && first + per_page >= count) {  // 额度页最后一屏：余额类账号接在后面，不参与选中
            int y = (count - first) * kQuotaRowH + 14;
            for (const auto& item : s_data->balances) {
                if (y + kBalanceRowH > s_ui.list_h) {
                    break;
                }
                lv_obj_t* box = Box(s_ui.list, 0, y, LV_HOR_RES, kBalanceRowH);
                lv_obj_set_style_border_side(box, LV_BORDER_SIDE_BOTTOM, 0);
                lv_obj_set_style_border_width(box, 1, 0);
                lv_obj_set_style_border_color(box, Fg(), 0);
                Text(box, kPadX, 18, 214, item.name.c_str(), UiFontRole::CaptionEmphasis);
                Text(box, 238, 16, 200, item.value.c_str(), UiFontRole::Body);
                Text(box, 440, 18, LV_HOR_RES - 440 - kPadX, item.note.c_str(), UiFontRole::Caption, LV_TEXT_ALIGN_RIGHT);
                y += kBalanceRowH;
            }
        }
    }
    s_ui.cursor = Box(s_ui.list, 0, 0, 10, 10);
    lv_obj_set_style_border_width(s_ui.cursor, 4, 0);
    lv_obj_set_style_border_color(s_ui.cursor, Fg(), 0);
    PlaceCursor();
    SetHeader();
    SetFooter();
}

// 数据更新后调用：结构没变就原地改文字，变了才重搭
void Refresh() {
    if (!s_ui.list || s_view == View::Standby || s_view == View::Terminal) {
        return;
    }
    const int tab = Tab();
    const int count = RowCount();
    const int per_page = RowsPerPage();
    const int sel = std::clamp(s_sel[tab], 0, std::max(0, count - 1));
    const int first = sel / per_page * per_page;
    const int shown = std::max(0, std::min(count, first + per_page) - first);
    if (tab != 0 || s_ui.built != s_view || s_ui.built_page != first / per_page || shown != static_cast<int>(s_ui.rows.size())) {
        Rebuild();  // 额度页数据目前很少变，直接重搭
        return;
    }
    s_sel[tab] = sel;
    for (int i = 0; i < shown; ++i) {
        UpdateSessionRow(s_ui.rows[i], s_data->sessions[first + i]);
    }
    PlaceCursor();
    SetHeader();
    SetFooter();
}

void RememberSelection() {
    if (s_data && s_sel[0] < static_cast<int>(s_data->sessions.size())) {
        s_sel_session = s_data->sessions[s_sel[0]].id;
    }
}

void MoveSelection(int delta) {
    const int tab = Tab();
    const int count = RowCount();
    if (count == 0) {
        return;
    }
    const int per_page = RowsPerPage();
    const int old_page = s_sel[tab] / per_page;
    s_sel[tab] = (s_sel[tab] + delta + count) % count;
    if (tab == 0) {
        RememberSelection();
    }
    if (s_sel[tab] / per_page != old_page) {
        Rebuild();
    } else {
        PlaceCursor();
        SetFooter();
    }
}

void ShowNative(View view) {
    s_view = view;
    KioskShowView(nullptr);
    if (s_ui.built != view) {
        Rebuild();
    } else {
        SetHeader();
    }
}

void ShowStandby() {
    s_view = View::Standby;
    SetText(s_ui.note, "正在取待机页…");
    KioskShowView("view=standby");
}

void ShowTerminal() {
    char query[160];
    snprintf(query, sizeof(query), "view=term&sid=%s&cols=%d&off=%d", s_term_id.c_str(), kTerminalCols[s_term_cols], s_term_offset);
    KioskShowView(query);
}

void OpenTerminal() {
    if (!s_data || s_data->sessions.empty()) {
        return;
    }
    const auto& row = s_data->sessions[std::clamp<int>(s_sel[0], 0, s_data->sessions.size() - 1)];
    s_term_id = row.id;
    s_term_offset = 0;
    s_view = View::Terminal;
    SetText(s_ui.note, "正在打开 " + row.name + " …");
    ShowTerminal();
}

void Carousel(int step) {  // 待机页 ↔ 会话 ↔ 额度 循环
    static constexpr View kOrder[] = {View::Standby, View::Sessions, View::Quota};
    int index = 0;
    for (int i = 0; i < 3; ++i) {
        if (kOrder[i] == s_view) {
            index = i;
        }
    }
    const View next = kOrder[(index + step + 3) % 3];
    if (next == View::Standby) {
        ShowStandby();
    } else {
        ShowNative(next);
    }
}

void OnRowClicked(lv_event_t* event) {
    if (s_view != View::Sessions) {
        return;
    }
    const int slot = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(event)));
    const int index = s_sel[0] / RowsPerPage() * RowsPerPage() + slot;
    if (index < RowCount()) {
        s_sel[0] = index;
        RememberSelection();
        PlaceCursor();
        OpenTerminal();
    }
}

bool Owned() {
    if (KioskImageShown()) {
        return true;
    }
    const char* active = VkKey_ActiveScreen();
    return active && std::strcmp(active, kScreenId) == 0 && s_ui.screen != nullptr;
}

// 实体键与盖板触摸键的唯一处理处（原始按键，不经过系统的按键自定义）
bool OnKey(int key_value, int action) {
    if (!Owned()) {
        return false;
    }
    const auto key = static_cast<BindingKey>(key_value);
    const bool click = action == InputClick;
    const bool repeat = click || action == InputLongPress;  // 音量键长按再走一步
    if (!repeat) {
        return true;
    }
    switch (s_view) {
    case View::Standby:
        if (key == BindingKey::Next || key == BindingKey::Previous) {
            Carousel(key == BindingKey::Next ? 1 : -1);
        } else if (key == BindingKey::Boot && click) {
            ShowNative(View::Sessions);
        }
        break;
    case View::Terminal:
        if (key == BindingKey::Previous || key == BindingKey::Home) {
            ShowNative(View::Sessions);
        } else if (key == BindingKey::VolumeUp || key == BindingKey::VolumeDown) {
            const int offset = std::max(0, s_term_offset + (key == BindingKey::VolumeUp ? 20 : -20));
            if (offset != s_term_offset) {
                s_term_offset = offset;
                ShowTerminal();
            }
        } else if (key == BindingKey::Next && click) {
            s_term_cols = (s_term_cols + 1) % 3;  // 换字号
            ShowTerminal();
        } else if (key == BindingKey::Boot && click && s_term_offset != 0) {
            s_term_offset = 0;  // 回到最新一屏
            ShowTerminal();
        }
        break;
    default:
        if (key == BindingKey::VolumeUp || key == BindingKey::VolumeDown) {
            MoveSelection(key == BindingKey::VolumeUp ? -1 : 1);
        } else if (key == BindingKey::Next || key == BindingKey::Previous) {
            if (click) {
                Carousel(key == BindingKey::Next ? 1 : -1);
            }
        } else if (key == BindingKey::Boot && click && s_view == View::Sessions) {
            OpenTerminal();
        } else if (key == BindingKey::Home) {
            if (click) {
                ShowStandby();
            } else {
                ScreenLvAsync([](void*) { ScreenNavigateBack(); });  // 菜单键长按：回官方界面
            }
        }
        break;
    }
    return true;
}

// 图片视图打开时的屏幕点击
void OnTap(int, int y) {
    if (s_view == View::Standby) {
        ShowNative(View::Sessions);
    } else if (s_view == View::Terminal) {
        const int offset = std::max(0, s_term_offset + (y < LV_VER_RES / 2 ? 20 : -20));  // 点上半屏往回翻，下半屏往新翻
        if (offset != s_term_offset) {
            s_term_offset = offset;
            ShowTerminal();
        }
    }
}

// 左右滑动（系统把它转成虚拟键）：换页
bool OnVkKey(const char* key) {
    if (s_view == View::Sessions || s_view == View::Quota) {
        if (std::strcmp(key, "vk_next") == 0) {
            Carousel(1);
        } else if (std::strcmp(key, "vk_prev") == 0) {
            Carousel(-1);
        }
    }
    return true;
}

bool OnPageKey(const char*, bool) {
    return true;
}

std::string Str(const cJSON* object, const char* name) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsString(item) && item->valuestring ? item->valuestring : "";
}

// 工作任务里调用：解析成新的数据对象，再交给 UI 任务替换
void OnData(const char* json, size_t) {
    cJSON* root = cJSON_Parse(json);
    if (!root) {
        ESP_LOGW(TAG, "bad json");
        return;
    }
    auto* data = new MosData();
    const cJSON* sessions = cJSON_GetObjectItemCaseSensitive(root, "sessions");
    data->sessions_note = Str(sessions, "note");
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(sessions, "rows")) {
        SessionRow row;
        row.id = Str(item, "id");
        row.name = Str(item, "name");
        row.sub = Str(item, "sub");
        row.right1 = Str(item, "r1");
        row.right2 = Str(item, "r2");
        row.working = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "on"));
        data->sessions.push_back(std::move(row));
    }
    const cJSON* quota = cJSON_GetObjectItemCaseSensitive(root, "quota");
    data->quota_note = Str(quota, "note");
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(quota, "rows")) {
        QuotaRow row;
        row.name = Str(item, "name");
        row.sub = Str(item, "sub");
        row.reset = Str(item, "reset");
        row.hot = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "hot"));
        const cJSON* window = nullptr;
        cJSON_ArrayForEach(window, cJSON_GetObjectItemCaseSensitive(item, "win")) {
            const cJSON* label = cJSON_GetArrayItem(window, 0);
            const cJSON* percent = cJSON_GetArrayItem(window, 1);
            row.windows.push_back({cJSON_IsString(label) ? label->valuestring : "", cJSON_IsNumber(percent) ? percent->valueint : 0});
        }
        data->quota.push_back(std::move(row));
    }
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(quota, "bal")) {
        data->balances.push_back({Str(item, "name"), Str(item, "value"), Str(item, "note")});
    }
    cJSON_Delete(root);
    if (!ScreenLvAsync([](void* arg) {
            s_data.reset(static_cast<MosData*>(arg));
            for (size_t i = 0; i < s_data->sessions.size(); ++i) {  // 选中跟着会话走，不跟着行号走
                if (!s_sel_session.empty() && s_data->sessions[i].id == s_sel_session) {
                    s_sel[0] = static_cast<int>(i);
                }
            }
            Refresh();
        }, data)) {
        delete data;
    }
}

void OnScreenDeleted(lv_event_t* event) {
    if (lv_event_get_target(event) == s_ui.screen) {  // 新页 Create 之后旧页才删除：只清自己的
        s_ui = {};
    }
}

}  // namespace

lv_obj_t* MosScreen::Create() {
    s_ui = {};
    ScreenSetIsHome(false);

    lv_obj_t* scr = lv_obj_create(nullptr);
    s_ui.screen = scr;
    lv_obj_set_style_bg_color(scr, Bg(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(scr, OnScreenDeleted, LV_EVENT_DELETE, nullptr);

    const EpdStatusBar status = ScreenCreateStatusBar(scr);
    const int body_h = LV_VER_RES - status.height;
    lv_obj_t* body = Box(scr, 0, status.height, LV_HOR_RES, body_h);

    lv_obj_t* head = Box(body, 0, 0, LV_HOR_RES, kTabsH);
    lv_obj_set_style_border_side(head, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(head, 2, 0);
    lv_obj_set_style_border_color(head, Fg(), 0);
    s_ui.tabs[0] = Text(head, kPadX, 12, 90, "会话", UiFontRole::Body);
    s_ui.tabs[1] = Text(head, kPadX + 96, 12, 90, "额度", UiFontRole::Body);
    s_ui.tab_line = Box(head, kPadX, kTabsH - 8, 62, 6);
    lv_obj_set_style_bg_color(s_ui.tab_line, Fg(), 0);
    lv_obj_set_style_bg_opa(s_ui.tab_line, LV_OPA_COVER, 0);
    s_ui.note = Text(head, 220, 16, LV_HOR_RES - 220 - kPadX, "", UiFontRole::Caption, LV_TEXT_ALIGN_RIGHT);

    s_ui.list_h = body_h - kTabsH - kFooterH;
    s_ui.list = Box(body, 0, kTabsH, LV_HOR_RES, s_ui.list_h);
    s_ui.footer = Text(body, kPadX, body_h - kFooterH + 8, LV_HOR_RES - 2 * kPadX, "", UiFontRole::Caption, LV_TEXT_ALIGN_CENTER);

    VkKey_AttachScreen(scr, kScreenId,
                       VkKeyScreenDesc{MosScreen::Create, OnVkKey, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                       OnPageKey});
    s_page.Bind(scr, {});
    if (s_view == View::Standby || s_view == View::Terminal) {
        s_view = View::Sessions;  // 重建页面时图片视图已不在
    }
    s_ui.built = View::Standby;
    Rebuild();
    return scr;
}

void MosScreen::Init() {
    KioskSetDataSink(OnData);
    KioskSetInputHook(OnKey, OnTap);
    KioskSetOnReady([] {
        const char* active = VkKey_ActiveScreen();
        if (!active || std::strcmp(active, kScreenId) != 0) {
            ScreenNavigateTo(MosScreen::Create);
        }
    });
}
