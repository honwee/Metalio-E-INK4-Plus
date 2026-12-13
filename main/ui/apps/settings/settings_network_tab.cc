#include <algorithm>
#include <cstdio>
#include <string>
#include <utility>
#include <esp_timer.h>
#include <wifi_station.h>
#include "sdkconfig.h"
#include "ui/apps/settings/settings_network_tab.h"
#include "assets/lang_cellular.h"
#include "assets/lang_config.h"
#include "assets/lang_network.h"
#include "assets/lang_screen.h"
#include "boards/common/board/dual_network_board.h"
#include "business/network/network_settings.h"
#include "business/telephony/own_number.h"
#include "business/telephony/sms_pdu.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/apps/settings/settings_network_signal.h"
#include "ui/apps/settings/esim/esim_screen.h"
#include "ui/apps/settings/vowifi/vowifi_screen.h"
#include "ui/apps/settings/hotspot/hotspot_screen.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/runtime/modal.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/widgets/ime/zh_CN/screen_pinyin_input.h"

static constexpr int kSimSlotExternal = 0;
static constexpr int kSimSlotInternal = 1;

struct SettingsNetworkTabUi {
    lv_obj_t* root_scr = nullptr;
    lv_obj_t* power_btn = nullptr;  // 与快捷面板共用的当前页面网络开关
    bool cellular_page = false;          // 当前页面为蜂窝网络设置
    int power_state = -1;           // 已绘制的任务状态、网络模式与开关状态组合
    lv_obj_t* sim_ext_btn = nullptr;
    lv_obj_t* sim_int_btn = nullptr;
    lv_obj_t* overlay = nullptr;
    lv_obj_t* overlay_msg = nullptr;
    lv_obj_t* own_number_row = nullptr;    // 「本机号码」行
    lv_obj_t* own_number_value = nullptr;  // 行右侧的号码文字
    uint32_t own_number_seq = UINT32_MAX;  // 已显示的快照序号
    lv_obj_t* number_panel = nullptr;      // 手动填写面板（含键盘）
    lv_obj_t* number_input = nullptr;
};

static SettingsNetworkTabUi s_ui;
static UiPageLifecycle s_page;
static NetworkSettingsRequest s_request;
static NetworkSettingsProgress s_shown_progress = NetworkSettingsProgress::Queued;
static int s_shown_countdown = -1;
static uint32_t s_power_update_ms = 0;

static UiModal s_window_modal;

static void RefreshOwnNumber();

static bool IsCellNetwork() {
    return NetworkSettingsCurrentType() == NetworkType::CELLULAR;
}

static bool NetworkSettingsBusy() {
    return s_request && (!s_request->completed.load(std::memory_order_acquire) ||
                         (s_request->operation == NetworkSettingsOperation::SwitchNetwork && s_request->ok));
}

static const char* SimSlotName(int slot) {
    return (slot == kSimSlotInternal) ? LangString_SETTINGS_NET_SIM_INT : LangString_SETTINGS_NET_SIM_EXT;
}

static void CloseOverlay() {
    if (s_ui.overlay != nullptr) {
        lv_obj_delete(s_ui.overlay);
    }
    s_ui.overlay = nullptr;
    s_ui.overlay_msg = nullptr;
}

static void OpenOverlay(const char* msg) {
    if (s_ui.root_scr == nullptr) {
        return;
    }
    CloseOverlay();

    lv_obj_t* mask = lv_obj_create(s_ui.root_scr);
    lv_obj_remove_style_all(mask);
    lv_obj_set_size(mask, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(mask, 0, 0);
    ScreenApplyDotBackdrop(mask);
    lv_obj_set_style_border_width(mask, 0, 0);
    lv_obj_clear_flag(mask, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(mask, LV_OBJ_FLAG_CLICKABLE);
    s_ui.overlay = mask;
    s_window_modal.Bind(mask, [](void*) { CloseOverlay(); });

    lv_obj_t* card = lv_obj_create(mask);
    lv_obj_remove_style_all(card);
    ScreenStyleDialogCard(card, UiSx(20));
    lv_obj_set_size(card, LV_HOR_RES - UiSx(80), LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(card, UiSy(96), 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_center(card);
    lv_obj_set_style_radius(card, 12, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* lbl = lv_label_create(card);
    s_ui.overlay_msg = lbl;
    lv_label_set_text(lbl, msg != nullptr ? msg : "");
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
}

static void SetOverlayText(const char* msg) {
    if (s_ui.overlay_msg != nullptr) {
        lv_label_set_text(s_ui.overlay_msg, msg != nullptr ? msg : "");
    }
}

static void RefreshSimUi() {
    if (s_ui.sim_ext_btn == nullptr || s_ui.sim_int_btn == nullptr) {
        return;
    }
    const int slot = NetworkSettingsSimSlot();
    const bool ext = (slot == kSimSlotExternal);
    SettingsSetListRowCurrent(s_ui.sim_ext_btn, ext);
    SettingsSetListRowCurrent(s_ui.sim_int_btn, !ext);
}

static void RefreshNetworkPower(lv_timer_t* /*timer*/) {
    if (!s_ui.power_btn) {
        return;
    }
    const auto phase = s_ui.cellular_page ? NetworkCellularGetSwitchState() : NetworkWifiGetSwitchState();
    const bool changing_mode = NetworkSettingsBusy() && s_request->operation == NetworkSettingsOperation::SwitchNetwork;
    const bool cellular = changing_mode ? s_request->target_type == NetworkType::CELLULAR : IsCellNetwork();
    const bool selected = s_ui.cellular_page == cellular;
    const bool enabled = selected && (changing_mode || (s_ui.cellular_page ? NetworkCellularIsEnabled()
                                                                         : WifiStation::GetInstance().IsUserEnabled()));
    const bool busy = phase == NetworkWifiSwitchState::kSwitching || NetworkSettingsBusy();
    const int state = static_cast<int>(phase) * 8 + selected * 4 + enabled * 2 + busy;
    if (state == s_ui.power_state) {
        return;
    }
    s_ui.power_state = state;
    lv_obj_set_state(s_ui.power_btn, LV_STATE_CHECKED, enabled);
    lv_obj_set_state(s_ui.power_btn, LV_STATE_DISABLED, busy);
    for (auto* button : {s_ui.sim_ext_btn, s_ui.sim_int_btn}) {
        if (button) {
            lv_obj_set_state(button, LV_STATE_DISABLED, busy || !enabled);
        }
    }
    if (phase == NetworkWifiSwitchState::kFailed) {
        ScreenShowToast(LangString_QUICK_FAILED);
    }
}

static void RefreshNetworkOptions() {
    RefreshSimUi();
    s_ui.power_state = -1;
    RefreshNetworkPower(nullptr);
}

static void ConfirmNetworkSwitch(NetworkType target) {
    RefreshNetworkOptions();
    if (s_ui.overlay != nullptr) {
        return;
    }
    char message[192];
    std::snprintf(message, sizeof(message), LangString_NETWORK_SWITCH_CONFIRM_FMT,
                  target == NetworkType::CELLULAR ? LangString_COMMON_CELLULAR_4G : LangString_COMMON_WIFI);
    ScreenDialogAction actions[] = {
        {LangString_COMMON_CANCEL, {}},
        {LangString_NETWORK_SWITCH_CONFIRM, [target] {
            if (NetworkSettingsBusy() || NetworkSettingsCurrentType() == target) {
                RefreshNetworkOptions();
                return;
            }
            s_request = NetworkSettingsSwitchType(target);
            if (!s_request) {
                ScreenShowToast(LangString_COMMON_SAVE_FAILED);
            }
            RefreshNetworkOptions();
        }}
    };
    s_ui.overlay = ScreenShowChoiceDialog(s_ui.root_scr, message, actions, 2);
    if (s_ui.overlay) {
        lv_obj_add_event_cb(s_ui.overlay, [](lv_event_t* event) {
            if (lv_event_get_target_obj(event) == s_ui.overlay) {
                s_ui.overlay = nullptr;
            }
        }, LV_EVENT_DELETE, nullptr);
    }
}

static void OnNetworkPowerClicked(lv_event_t*) {
    if (NetworkSettingsBusy()) {
        RefreshNetworkOptions();
        return;
    }
    if (s_ui.cellular_page != IsCellNetwork()) {
        ConfirmNetworkSwitch(s_ui.cellular_page ? NetworkType::CELLULAR : NetworkType::WIFI);
        return;
    } else if (s_ui.cellular_page) {
        NetworkCellularToggle();
    } else {
        NetworkWifiToggle();
    }
    RefreshNetworkOptions();
}

static void ScheduleSimSlotQuery() {
    s_request = NetworkSettingsCurrent();
    if (!s_request) {
        s_request = NetworkSettingsQuerySim();
    }
    if (!s_request) {
        ScreenShowToast(LangString_SETTINGS_NET_SIM_TASK_FAIL);
    }
}

static void ScheduleSimSwitch(int target_slot) {
    if (NetworkSettingsBusy() || NetworkSettingsSimSlot() == target_slot) {
        return;
    }
    if (!IsCellNetwork() || !NetworkSettingsSupportsSim()) {
        ScreenShowToast(LangString_SETTINGS_NET_NOT_4G);
        return;
    }
    s_request = NetworkSettingsSwitchSim(target_slot);
    RefreshNetworkOptions();
    if (s_request) {
        s_shown_progress = NetworkSettingsProgress::Queued;
        s_shown_countdown = -1;
        char text[80];
        std::snprintf(text, sizeof(text), LangString_SETTINGS_NET_SWITCH_SIM_CFUN0_FMT, SimSlotName(target_slot));
        OpenOverlay(text);
    } else {
        ScreenShowToast(LangString_SETTINGS_NET_SIM_TASK_FAIL);
    }
}

static void PollNetworkSettings() {
    RefreshOwnNumber();
    const auto now = lv_tick_get();
    if (now - s_power_update_ms >= 500) {
        s_power_update_ms = now;
        RefreshNetworkPower(nullptr);
    }
    if (!s_request) {
        return;
    }
    if (s_request->completed.load(std::memory_order_acquire)) {
        // 板卡在重启后才改变活动网络，成功结果继续保持目标界面。
        if (s_request->operation == NetworkSettingsOperation::SwitchNetwork && s_request->ok) {
            return;
        }
        auto result = std::move(s_request);
        RefreshNetworkOptions();
        if (!result->ok) {
            CloseOverlay();
            ScreenShowToast(result->error);
        }
        return;
    }
    if (s_request->operation != NetworkSettingsOperation::SwitchSim) {
        return;
    }
    const auto progress = s_request->progress.load(std::memory_order_acquire);
    const int remaining = progress == NetworkSettingsProgress::Restart
                              ? static_cast<int>(std::max<int64_t>(0, s_request->reboot_at_us.load() - esp_timer_get_time()) / 1000000)
                              : -1;
    if (progress == s_shown_progress && remaining == s_shown_countdown) {
        return;
    }
    s_shown_progress = progress;
    s_shown_countdown = remaining;
    if (!s_ui.overlay) {
        OpenOverlay(LangString_SETTINGS_NET_CFUN0);
    }
    char text[160];
    if (progress == NetworkSettingsProgress::Select) {
        char command[64];
        std::snprintf(command, sizeof(command), "AT+ECSIMCFG=SimSlot,%d", s_request->target_slot);
        std::snprintf(text, sizeof(text), LangString_SETTINGS_NET_SWITCH_SIM_FMT, SimSlotName(s_request->target_slot), command);
        SetOverlayText(text);
    } else if (progress == NetworkSettingsProgress::Online) {
        SetOverlayText(LangString_SETTINGS_NET_CFUN1);
    } else if (progress == NetworkSettingsProgress::Restart) {
        char headline[64];
        std::snprintf(headline, sizeof(headline), LangString_SETTINGS_NET_SWITCHED_FMT, SimSlotName(s_request->target_slot));
        std::snprintf(text, sizeof(text), LangString_SETTINGS_NET_REBOOT_COUNT_FMT, headline, std::max(1, remaining));
        SetOverlayText(remaining > 0 ? text : LangString_SETTINGS_NET_REBOOTING);
    } else {
        SetOverlayText(LangString_SETTINGS_NET_CFUN0);
    }
}

static void OnSimExtClicked(lv_event_t* /*e*/) {
    ScheduleSimSwitch(kSimSlotExternal);
}

static void OnSimIntClicked(lv_event_t* /*e*/) {
    ScheduleSimSwitch(kSimSlotInternal);
}

static void BuildSimSection(lv_obj_t* page) {
    auto* section = SettingsCreateSection(page, LangString_SETTINGS_NET_SIM_TITLE);
    auto* sim_list = SettingsCreateListGroup(section);
    s_ui.sim_ext_btn = SettingsCreateListRow(sim_list, LangString_SETTINGS_NET_SIM_EXT, "", OnSimExtClicked, 0, false);
    s_ui.sim_int_btn = SettingsCreateListRow(sim_list, LangString_SETTINGS_NET_SIM_INT, "", OnSimIntClicked, 0, false);
    EsimSettingsAppendEntry(sim_list);
    VowifiSettingsAppendEntry(sim_list);
}

// ---- 本机号码 --------------------------------------------------------------------------
// 优先 SIM 上的号码（AT+CNUM）；为空时可手动填写，按 ICCID 绑定。号码不写日志。

static void RefreshOwnNumber() {
    if (s_ui.own_number_value == nullptr) {
        return;
    }
    const OwnNumberSnapshot snap = OwnNumberGet();
    if (snap.sequence == s_ui.own_number_seq) {
        return;
    }
    s_ui.own_number_seq = snap.sequence;
    std::string text;
    if (!snap.number.empty()) {
        text = sms::FormatPhoneDisplay(snap.number);
    } else if (snap.loading) {
        text = LangString_SETTINGS_NET_OWN_NUMBER_READING;
    } else {
        text = LangString_SETTINGS_NET_OWN_NUMBER_UNKNOWN;
        if (snap.sim_known) {
            text += " · ";
            text += LangString_SETTINGS_NET_OWN_NUMBER_FILL;
        }
    }
    lv_label_set_text(s_ui.own_number_value, text.c_str());
}

static void CloseOwnNumberEditor() {
    if (s_ui.number_panel != nullptr) {
        lv_obj_t* panel = s_ui.number_panel;
        s_ui.number_panel = nullptr;
        s_ui.number_input = nullptr;
        lv_obj_delete(panel);
    }
}

static void SaveOwnNumber() {
    if (s_ui.number_input == nullptr) {
        return;
    }
    const std::string text = lv_textarea_get_text(s_ui.number_input);
    switch (OwnNumberSetManual(text)) {
        case OwnNumberSave::Queued:
            CloseOwnNumberEditor();
            RefreshOwnNumber();
            break;
        case OwnNumberSave::Invalid:
            ScreenShowToast(LangString_SETTINGS_NET_OWN_NUMBER_INVALID);
            break;
        case OwnNumberSave::NoSim:
            CloseOwnNumberEditor();
            ScreenShowToast(LangString_SETTINGS_NET_OWN_NUMBER_NO_SIM);
            break;
        case OwnNumberSave::Busy:
            ScreenShowToast(LangString_COMMON_SAVE_FAILED);
            break;
    }
}

static void OpenOwnNumberEditor() {
    if (s_ui.number_panel != nullptr || s_ui.root_scr == nullptr) {
        return;
    }
    const OwnNumberSnapshot snap = OwnNumberGet();
    if (snap.source == OwnNumberSource::Sim) {
        return;  // SIM 上有号码时以 SIM 为准
    }
    if (!snap.sim_known) {
        ScreenShowToast(LangString_SETTINGS_NET_OWN_NUMBER_NO_SIM);
        return;
    }
    lv_obj_t* panel = lv_obj_create(s_ui.root_scr);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(panel, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(panel, kSettingsContentPad, 0);
    lv_obj_set_style_pad_row(panel, UiSy(12), 0);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(panel, [](lv_event_t* event) {
        if (lv_event_get_target(event) == s_ui.number_panel) {
            s_ui.number_panel = nullptr;
            s_ui.number_input = nullptr;
        }
    }, LV_EVENT_DELETE, nullptr);
    s_ui.number_panel = panel;

    lv_obj_t* title = lv_label_create(panel);
    lv_label_set_text(title, LangString_SETTINGS_NET_OWN_NUMBER);
    lv_obj_set_style_text_font(title, UiFont(), 0);

    lv_obj_t* field = lv_obj_create(panel);
    lv_obj_remove_style_all(field);
    lv_obj_set_size(field, lv_pct(100), UiSy(64));
    lv_obj_set_style_border_width(field, kScreenBorderW, 0);
    lv_obj_set_style_border_color(field, UiColorForeground(), 0);
    lv_obj_set_style_radius(field, UiSx(14), 0);
    lv_obj_set_style_pad_hor(field, UiSx(14), 0);
    lv_obj_clear_flag(field, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* input = lv_textarea_create(field);
    lv_obj_remove_style_all(input);
    lv_obj_set_size(input, lv_pct(100), UiFont()->line_height + UiSy(8));
    lv_obj_align(input, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_text_font(input, UiFont(), 0);
    lv_obj_set_style_text_color(input, UiColorForeground(), 0);
    lv_textarea_set_one_line(input, true);
    lv_textarea_set_max_length(input, 22);
    lv_textarea_set_accepted_chars(input, "+0123456789 -");
    lv_obj_set_scroll_dir(input, LV_DIR_HOR);
    lv_textarea_set_placeholder_text(input, LangString_SETTINGS_NET_OWN_NUMBER_INPUT_HINT);
    lv_obj_set_style_border_color(input, UiColorForeground(), LV_PART_CURSOR);
    lv_obj_set_style_border_width(input, 2, LV_PART_CURSOR);
    lv_obj_set_style_border_side(input, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR);
    lv_obj_set_style_anim_duration(input, 0, LV_PART_CURSOR);
    lv_obj_add_state(input, LV_STATE_FOCUSED);
    if (snap.source == OwnNumberSource::Manual) {
        lv_textarea_set_text(input, snap.number.c_str());
    }
    s_ui.number_input = input;

    lv_obj_t* hint = lv_label_create(panel);
    lv_label_set_text(hint, LangString_SETTINGS_NET_OWN_NUMBER_HINT);
    lv_obj_set_width(hint, lv_pct(100));
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(hint, UiFont(UiFontRole::Caption), 0);

    // 键盘贴底，空着提交表示清除手动号码
    if (ScreenPinyinInputCreate(panel, input, [] { SaveOwnNumber(); }) == nullptr) {
        CloseOwnNumberEditor();
        ScreenShowToast(LangString_COMMON_SAVE_FAILED);
    }
}

static void OnOwnNumberClicked(lv_event_t*) {
    OpenOwnNumberEditor();
}

static void BuildOwnNumberSection(lv_obj_t* page) {
    auto* section = SettingsCreateSection(page, nullptr);
    auto* group = SettingsCreateListGroup(section);
    s_ui.own_number_row = SettingsCreateListRow(group, LangString_SETTINGS_NET_OWN_NUMBER, "--", OnOwnNumberClicked, 0, true);
    s_ui.own_number_value = lv_obj_get_child(s_ui.own_number_row, 1);
    s_ui.own_number_seq = UINT32_MAX;
    // 「待机时保持信号」开关在电源页，这里只显示状态
    auto* keep = SettingsCreateListRow(group, LangString_SETTINGS_POWER_KEEP_CELL,
                                       PowerPolicy::GetInstance().GetStandbyKeepCellular() ? LangString_COMMON_ON
                                                                                           : LangString_COMMON_OFF,
                                       nullptr, 0, false);
    (void)keep;
    SettingsCreateSectionHint(section, LangString_SETTINGS_NET_KEEP_CELL_WHERE);
    OwnNumberRefresh();
    RefreshOwnNumber();
}

bool SettingsNetworkTab_Back() {
    if (s_ui.number_panel != nullptr) {
        CloseOwnNumberEditor();
        return true;
    }
    return false;
}

void SettingsNetworkTab_BuildWifi(lv_obj_t* page) {
    s_ui = {};
    s_ui.root_scr = lv_obj_get_screen(page);
    s_request = NetworkSettingsCurrent();
    s_page.Bind(page, {PollNetworkSettings, nullptr, SettingsNetworkTab_Reset, 100}, true);
    s_ui.power_btn = SettingsCreateToggle(page, LangString_COMMON_WIFI, OnNetworkPowerClicked);
    RefreshNetworkPower(nullptr);
}

void SettingsNetworkTab_Reset() {
    s_page.Unbind();
    s_request.reset();
    CloseOverlay();
    CloseOwnNumberEditor();
    s_ui = {};
}

const char* SettingsNetworkTab_CurrentName() {
    return IsCellNetwork() ? LangString_COMMON_CELLULAR_4G : LangString_COMMON_WIFI;
}

void SettingsNetworkTab_BuildCellular(lv_obj_t* page) {
    s_ui = {};
    s_ui.cellular_page = true;
    s_ui.root_scr = lv_obj_get_screen(page);
    s_page.Bind(page, {PollNetworkSettings, nullptr, SettingsNetworkTab_Reset, 100}, true);
    if (!NetworkSettingsSupportsCellular()) {
        return;
    }
    auto* controls = SettingsCreateListGroup(page);
    s_ui.power_btn = SettingsCreateToggle(controls, LangString_COMMON_CELLULAR_4G, OnNetworkPowerClicked);
    // 个人热点：把 4G 分享给电脑（需 4G 模式）
    if (HotspotSettingsAppendEntry(controls) != nullptr) {
        lv_obj_set_style_border_width(lv_obj_get_child(controls, -1), 0, 0);
    }
    BuildSimSection(page);
    ScheduleSimSlotQuery();
    RefreshNetworkOptions();
    auto* info = SettingsCreateSection(page, LangString_SETTINGS_NETWORK_INFORMATION);
    SettingsNetworkSignal_Build(info, true, true);
    BuildOwnNumberSection(page);
}
