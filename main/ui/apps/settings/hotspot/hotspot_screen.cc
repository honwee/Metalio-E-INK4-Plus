#include "ui/apps/settings/hotspot/hotspot_screen.h"

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <string>
#include "assets/lang_config.h"
#include "assets/lang_hotspot.h"
#include "assets/lang_screen.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/modal.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/hotspot_ui.h"
#include "ui/common/widgets/screen_keyboard.h"

static constexpr const char* kScreenId = "hotspot";
static constexpr uint32_t kUsageRefreshMs = 5000;  // 流量数字最多 5 秒刷一次，减少墨水屏局刷

enum class EditorField : uint8_t { Name, Password };

struct HotspotUi {
    lv_obj_t* scr = nullptr;
    lv_obj_t* content = nullptr;
    lv_obj_t* toggle = nullptr;
    lv_obj_t* status = nullptr;        // 开关下方的状态说明
    lv_obj_t* ssid_value = nullptr;
    lv_obj_t* password_value = nullptr;
    lv_obj_t* clients_value = nullptr;
    lv_obj_t* usage_value = nullptr;
    lv_obj_t* auto_off_rows[3] = {};
    lv_obj_t* editor = nullptr;        // 网络名 / 密码输入面板
    lv_obj_t* editor_input = nullptr;
    lv_obj_t* editor_keyboard = nullptr;
    EditorField editor_field = EditorField::Name;
    bool show_password = false;
    uint32_t shown_revision = 0;
    uint32_t usage_shown_ms = 0;
    HotspotState shown_state = HotspotState::Off;
};

static HotspotUi s_ui;
static UiPageLifecycle s_page;
static UiModal s_editor_modal;

// 整数运算格式化（printf 不一定支持浮点），保留一位小数
static void FormatBytes(uint64_t bytes, char* out, size_t size) {
    static constexpr const char* kUnits[] = {"KB", "MB", "GB"};
    if (bytes < 1024) {
        std::snprintf(out, size, "%u B", static_cast<unsigned>(bytes));
        return;
    }
    uint64_t unit = 1024;
    int index = 0;
    while (index < 2 && bytes >= unit * 1024) {
        unit *= 1024;
        ++index;
    }
    const uint64_t tenths = (bytes * 10 + unit / 2) / unit;
    std::snprintf(out, size, "%u.%u %s", static_cast<unsigned>(tenths / 10), static_cast<unsigned>(tenths % 10),
                  kUnits[index]);
}

static void SetLabel(lv_obj_t* label, const char* text) {
    // 文字不变时不碰控件，避免墨水屏无谓刷新
    if (label != nullptr && std::strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

static std::string StatusText(const HotspotSnapshot& snap) {
    char text[160];
    switch (snap.state) {
        case HotspotState::Starting:
            return LangString_HOTSPOT_STATUS_STARTING;
        case HotspotState::Stopping:
            return LangString_HOTSPOT_STATUS_STOPPING;
        case HotspotState::On:
            if (snap.idle_off_seconds >= 0) {
                std::snprintf(text, sizeof(text), LangString_HOTSPOT_AUTO_OFF_LEFT_FMT, (snap.idle_off_seconds + 59) / 60);
                return text;
            }
            std::snprintf(text, sizeof(text), LangString_HOTSPOT_STATUS_ON_FMT, snap.channel);
            return text;
        case HotspotState::Off:
            break;
    }
    if (snap.auto_closed) {
        return LangString_HOTSPOT_AUTO_CLOSED;
    }
    const char* error = HotspotUiErrorText(snap.last_error);
    return error ? error : LangString_HOTSPOT_CONNECT_HINT;
}

static void Refresh(bool force_usage) {
    if (s_ui.content == nullptr) {
        return;
    }
    const HotspotSnapshot snap = HotspotGetSnapshot();
    const uint32_t now = lv_tick_get();
    const bool changed = snap.revision != s_ui.shown_revision;
    if (changed) {
        s_ui.shown_revision = snap.revision;
        const bool on = snap.state == HotspotState::On || snap.state == HotspotState::Starting;
        lv_obj_set_state(s_ui.toggle, LV_STATE_CHECKED, on);
        lv_obj_set_state(s_ui.toggle, LV_STATE_DISABLED,
                         snap.state == HotspotState::Starting || snap.state == HotspotState::Stopping);
        SetLabel(s_ui.ssid_value, snap.ssid.c_str());
        if (snap.password.empty()) {
            SetLabel(s_ui.password_value, LangString_HOTSPOT_PASSWORD_PENDING);
        } else {
            SetLabel(s_ui.password_value, s_ui.show_password ? snap.password.c_str() : LangString_HOTSPOT_PASSWORD_HIDDEN);
        }
        char clients[48];
        std::snprintf(clients, sizeof(clients), LangString_HOTSPOT_CLIENTS_FMT, snap.state == HotspotState::On ? snap.clients : 0,
                      kHotspotMaxClients);
        SetLabel(s_ui.clients_value, clients);
        for (int i = 0; i < 3; ++i) {
            SettingsSetListRowCurrent(s_ui.auto_off_rows[i], kHotspotAutoOffOptions[i] == snap.auto_off_minutes);
        }
    }
    // 状态说明含自动关闭倒计时（按分钟变化），每次都比对文字
    SetLabel(s_ui.status, StatusText(snap).c_str());
    if (force_usage || changed || now - s_ui.usage_shown_ms >= kUsageRefreshMs) {
        s_ui.usage_shown_ms = now;
        char up[24], down[24], usage[80];
        FormatBytes(snap.uplink_bytes, up, sizeof(up));
        FormatBytes(snap.downlink_bytes, down, sizeof(down));
        std::snprintf(usage, sizeof(usage), LangString_HOTSPOT_USAGE_FMT, up, down);
        SetLabel(s_ui.usage_value, usage);
    }
    // 开启失败时弹一次提示（启动在后台完成，结果异步回来）
    if (s_ui.shown_state == HotspotState::Starting && snap.state == HotspotState::Off) {
        if (const char* error = HotspotUiErrorText(snap.last_error)) {
            ScreenShowToast(error);
        }
    }
    s_ui.shown_state = snap.state;
}

// ---------- 网络名 / 密码输入 ----------

static void CloseEditor() {
    s_editor_modal.Unbind();
    if (s_ui.editor != nullptr) {
        lv_obj_t* editor = s_ui.editor;
        s_ui.editor = nullptr;
        s_ui.editor_input = nullptr;
        s_ui.editor_keyboard = nullptr;
        lv_obj_delete(editor);
    }
}

static void SubmitEditor() {
    if (s_ui.editor_input == nullptr) {
        return;
    }
    const std::string text = lv_textarea_get_text(s_ui.editor_input);
    const HotspotSnapshot snap = HotspotGetSnapshot();
    const bool name = s_ui.editor_field == EditorField::Name;
    const std::string ssid = name ? text : snap.ssid;
    const std::string password = name ? std::string() : text;
    const char* error = HotspotUiErrorText(HotspotValidate(ssid, password));
    if (error == nullptr && !name && password.empty()) {
        error = LangString_HOTSPOT_ERR_PASSWORD;
    }
    if (error == nullptr) {
        error = HotspotUiErrorText(HotspotSetCredentials(ssid, password));
    }
    if (error) {
        ScreenShowToast(error);
        return;
    }
    if (!name) {
        s_ui.show_password = true;  // 刚改过，直接显示便于核对
    }
    CloseEditor();
    ScreenShowToast(LangString_HOTSPOT_SAVED);
}

static void OnKeyboard(ScreenKeyboardEvent event, const char* text, void*) {
    if (s_ui.editor_input == nullptr) {
        return;
    }
    switch (event) {
        case ScreenKeyboardEvent::kInsert:
            if (text != nullptr) {
                lv_textarea_add_text(s_ui.editor_input, text);
            }
            break;
        case ScreenKeyboardEvent::kBackspace:
            lv_textarea_delete_char(s_ui.editor_input);
            break;
        case ScreenKeyboardEvent::kClear:
            lv_textarea_set_text(s_ui.editor_input, "");
            break;
        case ScreenKeyboardEvent::kConfirm:
            SubmitEditor();
            break;
    }
}

static void OpenEditor(EditorField field) {
    if (s_ui.scr == nullptr || s_ui.editor != nullptr) {
        return;
    }
    const HotspotSnapshot snap = HotspotGetSnapshot();
    s_ui.editor_field = field;
    const bool name = field == EditorField::Name;
    lv_obj_t* panel = lv_obj_create(s_ui.scr);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(panel, 0, 0);
    lv_obj_set_style_bg_color(panel, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);
    s_ui.editor = panel;
    s_editor_modal.Bind(panel, [](void*) { CloseEditor(); });

    const auto bar = ScreenCreateStatusBar(panel);
    lv_obj_t* title = lv_label_create(panel);
    lv_label_set_text(title, name ? LangString_HOTSPOT_EDIT_NAME_TITLE : LangString_HOTSPOT_EDIT_PASSWORD_TITLE);
    lv_obj_set_style_text_font(title, UiFont(UiFontRole::TitleEmphasis), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, bar.height + UiSy(10));
    lv_obj_t* back = SettingsCreateBackButton(panel, [](lv_event_t*) { CloseEditor(); });
    lv_obj_set_pos(back, UiSx(6), bar.height + UiSy(2));

    lv_obj_t* field_box = lv_obj_create(panel);
    lv_obj_remove_style_all(field_box);
    lv_obj_set_size(field_box, LV_HOR_RES - UiSx(48), UiSy(64));
    lv_obj_set_pos(field_box, UiSx(24), bar.height + UiSy(68));
    lv_obj_set_style_border_width(field_box, kScreenBorderW, 0);
    lv_obj_set_style_border_color(field_box, UiColorForeground(), 0);
    lv_obj_set_style_radius(field_box, UiSx(14), 0);
    lv_obj_set_style_pad_hor(field_box, UiSx(14), 0);
    lv_obj_clear_flag(field_box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* input = lv_textarea_create(field_box);
    lv_obj_remove_style_all(input);
    lv_obj_set_size(input, lv_pct(100), UiFont()->line_height + UiSy(8));
    lv_obj_align(input, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_text_font(input, UiFont(), 0);
    lv_obj_set_style_text_color(input, UiColorForeground(), 0);
    lv_textarea_set_one_line(input, true);
    lv_textarea_set_max_length(input, name ? 32 : 63);
    lv_obj_set_scroll_dir(input, LV_DIR_HOR);
    lv_obj_set_style_border_color(input, UiColorForeground(), LV_PART_CURSOR);
    lv_obj_set_style_border_width(input, 2, LV_PART_CURSOR);
    lv_obj_set_style_border_side(input, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR);
    lv_obj_set_style_anim_duration(input, 0, LV_PART_CURSOR);
    lv_textarea_set_text(input, name ? snap.ssid.c_str() : snap.password.c_str());
    lv_obj_add_state(input, LV_STATE_FOCUSED);
    s_ui.editor_input = input;

    lv_obj_t* hint = lv_label_create(panel);
    lv_label_set_text(hint, name ? LangString_HOTSPOT_EDIT_NAME_HINT : LangString_HOTSPOT_EDIT_PASSWORD_HINT);
    lv_obj_set_width(hint, LV_HOR_RES - UiSx(48));
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(hint, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_pos(hint, UiSx(24), bar.height + UiSy(144));

    // 与 Wi-Fi 密码页同一套底部键盘（勾选键提交）
    s_ui.editor_keyboard = ScreenKeyboardCreate(panel, OnKeyboard);
    if (s_ui.editor_keyboard == nullptr) {
        CloseEditor();
        ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
        return;
    }
    ScreenKeyboardReset(s_ui.editor_keyboard);
    lv_obj_move_foreground(s_ui.editor_keyboard);
}

// ---------- 页面 ----------

static void BuildContent(lv_obj_t* page) {
    auto* main_section = SettingsCreateSection(page);
    auto* main_group = SettingsCreateListGroup(main_section);
    s_ui.toggle = SettingsCreateToggle(main_group, LangString_HOTSPOT_TITLE, [](lv_event_t*) {
        HotspotUiToggle();
        s_ui.shown_revision = 0;  // 立即按真实状态回显（失败时开关弹回）
        Refresh(false);
    });
    lv_obj_set_style_border_width(lv_obj_get_child(main_group, -1), 0, 0);
    s_ui.status = SettingsCreateSectionHint(main_section, "");

    auto* network_section = SettingsCreateSection(page);
    auto* network_group = SettingsCreateListGroup(network_section);
    auto* ssid_row = SettingsCreateListRow(network_group, LangString_HOTSPOT_NAME, " ",
                                           [](lv_event_t*) { OpenEditor(EditorField::Name); });
    s_ui.ssid_value = lv_obj_get_child(ssid_row, 1);
    auto* password_row = SettingsCreateListRow(network_group, LangString_HOTSPOT_PASSWORD, "", [](lv_event_t*) {
        s_ui.show_password = !s_ui.show_password;
        s_ui.shown_revision = 0;
        Refresh(false);
    }, 0, false);
    s_ui.password_value = lv_obj_get_child(password_row, 1);
    SettingsCreateListRow(network_group, LangString_HOTSPOT_EDIT_PASSWORD, "",
                          [](lv_event_t*) { OpenEditor(EditorField::Password); });
    lv_obj_set_style_border_width(lv_obj_get_child(network_group, -1), 0, 0);

    auto* info_section = SettingsCreateSection(page);
    auto* info_group = SettingsCreateListGroup(info_section);
    s_ui.clients_value = lv_obj_get_child(SettingsCreateListRow(info_group, LangString_HOTSPOT_CLIENTS, "", nullptr, 0, false), 1);
    s_ui.usage_value = lv_obj_get_child(SettingsCreateListRow(info_group, LangString_HOTSPOT_USAGE, "", nullptr, 0, false), 1);
    lv_obj_set_style_border_width(lv_obj_get_child(info_group, -1), 0, 0);
    SettingsCreateSectionHint(info_section, LangString_HOTSPOT_ROAMING_HINT);

    auto* auto_section = SettingsCreateSection(page, LangString_HOTSPOT_AUTO_OFF);
    auto* auto_group = SettingsCreateListGroup(auto_section);
    for (int i = 0; i < 3; ++i) {
        char title[32];
        if (kHotspotAutoOffOptions[i] == 0) {
            std::snprintf(title, sizeof(title), "%s", LangString_HOTSPOT_AUTO_OFF_NEVER);
        } else {
            std::snprintf(title, sizeof(title), LangString_HOTSPOT_AUTO_OFF_MIN_FMT, kHotspotAutoOffOptions[i]);
        }
        s_ui.auto_off_rows[i] = SettingsCreateListRow(auto_group, title, "", [](lv_event_t* event) {
            const auto minutes = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(event)));
            if (const char* error = HotspotUiErrorText(HotspotSetAutoOffMinutes(minutes))) {
                ScreenShowToast(error);
            }
            Refresh(false);
        }, kHotspotAutoOffOptions[i], false);
    }
    lv_obj_set_style_border_width(lv_obj_get_child(auto_group, -1), 0, 0);
}

static void Leave() {
    s_page.Unbind();
    s_editor_modal.Unbind();
    s_ui = {};
}

static bool OnKey(const char* key) {
    if (key == nullptr) {
        return false;
    }
    if (std::strcmp(key, "vk_home") == 0) {
        if (s_ui.editor != nullptr) {
            CloseEditor();
            return true;
        }
        ScreenNavigateBack();
        return true;
    }
    if (s_ui.editor == nullptr && s_ui.content != nullptr &&
        (std::strcmp(key, "vk_prev") == 0 || std::strcmp(key, "vk_next") == 0)) {
        SettingsScrollPage(s_ui.content, std::strcmp(key, "vk_next") == 0 ? 1 : -1);
        return true;
    }
    return false;
}

lv_obj_t* HotspotScreen::Create() {
    s_ui = {};
    lv_obj_t* scr = lv_obj_create(nullptr);
    s_ui.scr = scr;
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(scr, UiFont(), 0);
    lv_obj_set_style_text_color(scr, UiColorForeground(), 0);

    const auto status = ScreenCreateStatusBar(scr);
    lv_obj_t* header = lv_obj_create(scr);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, LV_HOR_RES, UiSy(52));
    lv_obj_set_pos(header, 0, status.height);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* title = lv_label_create(header);
    lv_label_set_text(title, LangString_HOTSPOT_TITLE);
    lv_obj_set_style_text_font(title, UiFont(UiFontRole::TitleEmphasis), 0);
    lv_obj_center(title);
    lv_obj_t* back = SettingsCreateBackButton(header, [](lv_event_t*) { ScreenNavigateBack(); });
    lv_obj_align(back, LV_ALIGN_LEFT_MID, UiSx(6), 0);

    lv_obj_t* content = lv_obj_create(scr);
    lv_obj_remove_style_all(content);
    const int top = status.height + UiSy(52);
    const int side_inset = UiSx(8);
    lv_obj_set_pos(content, side_inset, top);
    lv_obj_set_size(content, LV_HOR_RES - 2 * side_inset, LV_VER_RES - top - UiSy(16));
    lv_obj_set_style_pad_hor(content, UiSx(16) - 6, 0);
    lv_obj_set_style_pad_ver(content, UiSy(16), 0);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, kSettingsSectionGap, 0);
    SettingsAttachPagedScroll(content);
    s_ui.content = content;
    lv_obj_add_event_cb(scr, [](lv_event_t* event) {
        if (lv_event_get_target_obj(event) == s_ui.scr) {
            Leave();
        }
    }, LV_EVENT_DELETE, nullptr);

    ScreenSetIsHome(false);
    VkKeyScreenDesc keys{HotspotScreen::Create};
    keys.on_key = OnKey;
    VkKey_AttachScreen(scr, kScreenId, keys);
    s_page.Bind(scr, {[] { Refresh(false); }, nullptr, nullptr, 500});

    BuildContent(content);
    s_ui.shown_state = HotspotGetSnapshot().state;
    Refresh(true);
    return scr;
}

// ---------- 蜂窝设置页入口 ----------

static void RefreshEntry(lv_obj_t* row) {
    lv_obj_t* value = static_cast<lv_obj_t*>(lv_obj_get_user_data(row));
    const auto state = HotspotGetSnapshot().state;
    const char* text = state == HotspotState::On         ? LangString_COMMON_ON
                       : state == HotspotState::Starting ? LangString_HOTSPOT_STATUS_STARTING
                       : state == HotspotState::Stopping ? LangString_HOTSPOT_STATUS_STOPPING
                       : HotspotCheckUplink() == HotspotResult::NotCellularMode ? LangString_HOTSPOT_ENTRY_NEED_4G
                                                                                 : LangString_COMMON_OFF;
    SetLabel(value, text);
}

lv_obj_t* HotspotSettingsAppendEntry(lv_obj_t* list) {
    if (!HotspotSupported()) {
        return nullptr;
    }
    auto* row = SettingsCreateListRow(list, LangString_HOTSPOT_TITLE, " ", [](lv_event_t*) {
        ScreenNavigateTo(HotspotScreen::Create);
    });
    lv_obj_set_user_data(row, lv_obj_get_child(row, 1));
    RefreshEntry(row);
    lv_timer_t* timer = lv_timer_create([](lv_timer_t* t) { RefreshEntry(static_cast<lv_obj_t*>(lv_timer_get_user_data(t))); },
                                        1000, row);
    lv_obj_add_event_cb(row, [](lv_event_t* event) {
        lv_timer_delete(static_cast<lv_timer_t*>(lv_event_get_user_data(event)));
    }, LV_EVENT_DELETE, timer);
    return row;
}
