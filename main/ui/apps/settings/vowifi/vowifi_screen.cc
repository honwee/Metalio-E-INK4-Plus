#include "ui/apps/settings/vowifi/vowifi_screen.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include "assets/lang_vowifi.h"
#include "business/network/network_settings.h"
#include "business/telephony/own_number.h"
#include "business/telephony/sms_pdu.h"
#include "business/vowifi/vowifi_service.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"

static constexpr const char* kScreenId = "vowifi";

struct VowifiUi {
    lv_obj_t* scr = nullptr;
    lv_obj_t* content = nullptr;
    uint32_t shown_sequence = UINT32_MAX;
    bool shown_keep = false;
};

static VowifiUi s_ui;
static UiPageLifecycle s_page;

// ---------- 文案 ----------

static const char* ServerStateText(const std::string& state) {
    if (state == "registered") return LangString_VOWIFI_SERVER_REGISTERED;
    if (state == "expiring") return LangString_VOWIFI_SERVER_EXPIRING;
    if (state == "expired") return LangString_VOWIFI_SERVER_EXPIRED;
    if (state == "unregistered") return LangString_VOWIFI_SERVER_UNREGISTERED;
    if (state == "starting") return LangString_VOWIFI_SERVER_STARTING;
    if (state == "stopped") return LangString_VOWIFI_SERVER_STOPPED;
    if (state == "unavailable") return LangString_VOWIFI_SERVER_UNAVAILABLE;
    return LangString_VOWIFI_SERVER_UNKNOWN;
}

static const char* EndText(vowifi::SessionEnd end) {
    switch (end) {
        case vowifi::SessionEnd::AuthRejected: return LangString_VOWIFI_END_AUTH;
        case vowifi::SessionEnd::ProofMismatch: return LangString_VOWIFI_END_PROOF;
        case vowifi::SessionEnd::UpgradeFailed: return LangString_VOWIFI_END_UPGRADE;
        case vowifi::SessionEnd::IdleTimeout:
        case vowifi::SessionEnd::HandshakeTimeout: return LangString_VOWIFI_END_TIMEOUT;
        case vowifi::SessionEnd::PeerClosed: return LangString_VOWIFI_END_CLOSED;
        case vowifi::SessionEnd::Stopped: return LangString_VOWIFI_END_STOPPED;
        default: return LangString_VOWIFI_END_NET;
    }
}

// 状态行的核心短语（不含「VoWiFi：」前缀）
static std::string ShortStatus(const VowifiSnapshot& s, bool with_number) {
    if (!s.enabled) {
        return LangString_VOWIFI_ST_OFF;
    }
    switch (s.link) {
        case VowifiLinkState::Disabled: return LangString_VOWIFI_ST_OFF;
        case VowifiLinkState::NoConfig: return LangString_VOWIFI_ST_NO_CONFIG;
        case VowifiLinkState::NeedCellular: return LangString_VOWIFI_ST_NEED_4G;
        case VowifiLinkState::WaitNetwork: return LangString_VOWIFI_ST_WAIT_NET;
        case VowifiLinkState::Standby: return LangString_VOWIFI_ST_STANDBY;
        case VowifiLinkState::Connecting:
        case VowifiLinkState::Handshaking: return LangString_VOWIFI_ST_CONNECTING;
        case VowifiLinkState::Backoff: return LangString_VOWIFI_ST_OFFLINE;
        case VowifiLinkState::Connected:
            break;
    }
    if (s.open_channels > 0 || s.auth_pending) {
        return LangString_VOWIFI_ST_AUTHING;
    }
    if (s.server_state == "registered") {
        std::string text = LangString_VOWIFI_ST_REGISTERED;
        if (with_number) {
            const OwnNumberSnapshot own = OwnNumberGet();
            if (!own.number.empty()) {
                text += " · " + sms::FormatPhoneDisplay(own.number);
            }
        }
        return text;
    }
    return LangString_VOWIFI_ST_CONNECTED;
}

std::string VowifiPhoneStatusText() {
    const std::string core = ShortStatus(VowifiGetSnapshot(), true);
    char text[160];
    std::snprintf(text, sizeof(text), LangString_VOWIFI_PHONE_FMT, core.c_str());
    return text;
}

bool VowifiUiAvailable() {
    return NetworkSettingsSupportsCellular();
}

static std::string FormatEpoch(int64_t epoch) {
    if (epoch <= 0) {
        return "--";
    }
    const std::time_t t = static_cast<std::time_t>(epoch);
    std::tm tm {};
    localtime_r(&t, &tm);
    char text[32];
    std::strftime(text, sizeof(text), "%m-%d %H:%M", &tm);
    return text;
}

static std::string AuthText(const VowifiSnapshot& s) {
    if (!s.last_auth.valid) {
        return LangString_VOWIFI_AUTH_NONE;
    }
    char result[96];
    switch (s.last_auth.result) {
        case vowifi::AuthResult::Success:
            std::snprintf(result, sizeof(result), "%s", LangString_VOWIFI_AUTH_SUCCESS);
            break;
        case vowifi::AuthResult::SyncFailure:
            std::snprintf(result, sizeof(result), "%s", LangString_VOWIFI_AUTH_SYNC);
            break;
        case vowifi::AuthResult::MacFailure:
            std::snprintf(result, sizeof(result), "%s", LangString_VOWIFI_AUTH_MAC);
            break;
        case vowifi::AuthResult::CardError:
            std::snprintf(result, sizeof(result), LangString_VOWIFI_AUTH_CARD_FMT, s.last_auth.sw);
            break;
        default:
            std::snprintf(result, sizeof(result), "%s", LangString_VOWIFI_AUTH_FAILED);
            break;
    }
    char ms[32];
    std::snprintf(ms, sizeof(ms), LangString_VOWIFI_AUTH_MS_FMT, static_cast<unsigned>(s.last_auth.ms));
    return FormatEpoch(s.last_auth_epoch) + " · " + ms + " · " + result;
}

// ---------- 构建 ----------

static void Rebuild() {
    if (s_ui.content == nullptr) {
        return;
    }
    const VowifiSnapshot s = VowifiGetSnapshot();
    s_ui.shown_sequence = s.sequence;
    s_ui.shown_keep = VowifiKeepsInStandby();
    const lv_coord_t offset = lv_obj_get_scroll_y(s_ui.content);
    lv_obj_clean(s_ui.content);

    SettingsCreateSectionHint(SettingsCreateSection(s_ui.content), LangString_VOWIFI_INTRO);

    // 中继
    auto* relay = SettingsCreateSection(s_ui.content);
    auto* group = SettingsCreateListGroup(relay);
    SettingsCreateListRow(group, LangString_VOWIFI_ROW_RELAY, ShortStatus(s, false).c_str(), nullptr, 0, false);
    if (s.link == VowifiLinkState::Connected) {
        SettingsCreateListRow(group, LangString_VOWIFI_ROW_SINCE, FormatEpoch(s.connected_epoch).c_str(), nullptr, 0,
                              false);
        SettingsCreateListRow(group, LangString_VOWIFI_ROW_SERVER, ServerStateText(s.server_state), nullptr, 0, false);
    } else if (s.last_end != vowifi::SessionEnd::None) {
        SettingsCreateListRow(group, LangString_VOWIFI_ROW_LAST_END, EndText(s.last_end), nullptr, 0, false);
    }
    lv_obj_set_style_border_width(lv_obj_get_child(group, -1), 0, 0);
    if (s.enabled && s.link == VowifiLinkState::NoConfig) {
        const char* hint = s.config == VowifiConfigState::Invalid ? LangString_VOWIFI_BAD_CONFIG
                           : s.config == VowifiConfigState::NoSd ? LangString_VOWIFI_NO_SD
                                                                 : LangString_VOWIFI_NO_CONFIG_HINT;
        SettingsCreateSectionHint(relay, hint);
    } else if (s.enabled && s.link == VowifiLinkState::NeedCellular) {
        SettingsCreateSectionHint(relay, LangString_VOWIFI_NEED_4G_HINT);
    }

    // 鉴权（只显示时间、耗时与结果类别，不显示任何卡数据）
    auto* auth = SettingsCreateSection(s_ui.content);
    group = SettingsCreateListGroup(auth);
    SettingsCreateListRow(group, LangString_VOWIFI_ROW_LAST_AUTH, AuthText(s).c_str(), nullptr, 0, false);
    char count[16];
    std::snprintf(count, sizeof(count), "%u", static_cast<unsigned>(s.auth_count));
    SettingsCreateListRow(group, LangString_VOWIFI_ROW_AUTH_COUNT, count, nullptr, 0, false);
    lv_obj_set_style_border_width(lv_obj_get_child(group, -1), 0, 0);

    // 开关
    auto* settings = SettingsCreateSection(s_ui.content);
    group = SettingsCreateListGroup(settings);
    auto* toggle = SettingsCreateToggle(group, LangString_VOWIFI_TOGGLE, [](lv_event_t* event) {
        VowifiSetEnabled(lv_obj_has_state(lv_event_get_current_target_obj(event), LV_STATE_CHECKED));
    });
    lv_obj_set_state(toggle, LV_STATE_CHECKED, s.enabled);
    if (s.enabled) {
        SettingsCreateListRow(group, LangString_VOWIFI_RECONNECT, "", [](lv_event_t*) {
            VowifiReconnect();
            ScreenShowToast(LangString_VOWIFI_RECONNECTING);
        });
    }
    lv_obj_set_style_border_width(lv_obj_get_child(group, -1), 0, 0);
    SettingsCreateSectionHint(settings, s_ui.shown_keep ? LangString_VOWIFI_STANDBY_KEEP : LangString_VOWIFI_STANDBY_DROP);

    lv_obj_update_layout(s_ui.content);
    lv_obj_scroll_to_y(s_ui.content, offset, LV_ANIM_OFF);
}

static void Poll() {
    // 只在内容变化时重建，避免墨水屏频繁刷新
    if (VowifiGetSnapshot().sequence != s_ui.shown_sequence || VowifiKeepsInStandby() != s_ui.shown_keep) {
        Rebuild();
    }
}

static void Leave() {
    s_page.Unbind();
    s_ui = {};
}

static bool OnKey(const char* key) {
    if (key == nullptr) {
        return false;
    }
    if (std::strcmp(key, "vk_home") == 0) {
        ScreenNavigateBack();
        return true;
    }
    if (s_ui.content != nullptr && (std::strcmp(key, "vk_prev") == 0 || std::strcmp(key, "vk_next") == 0)) {
        SettingsScrollPage(s_ui.content, std::strcmp(key, "vk_next") == 0 ? 1 : -1);
        return true;
    }
    return false;
}

lv_obj_t* VowifiScreen::Create() {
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
    lv_label_set_text(title, LangString_VOWIFI_TITLE);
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
    VkKeyScreenDesc keys{VowifiScreen::Create};
    keys.on_key = OnKey;
    VkKey_AttachScreen(scr, kScreenId, keys);
    s_page.Bind(scr, {Poll, nullptr, nullptr, 500});
    Rebuild();
    return scr;
}

// ---------- 蜂窝设置页入口 ----------

static void RefreshEntry(lv_obj_t* row) {
    lv_obj_t* hint = static_cast<lv_obj_t*>(lv_obj_get_user_data(row));
    if (hint == nullptr) {
        return;
    }
    const std::string text = ShortStatus(VowifiGetSnapshot(), false);
    if (text != lv_label_get_text(hint)) {  // 只在变化时重绘
        lv_label_set_text(hint, text.c_str());
    }
}

lv_obj_t* VowifiSettingsAppendEntry(lv_obj_t* list) {
    auto* row = SettingsCreateListRow(list, LangString_VOWIFI_TITLE, "", [](lv_event_t*) {
        ScreenNavigateTo(VowifiScreen::Create);
    });
    lv_obj_t* hint = lv_label_create(row);
    lv_obj_move_to_index(hint, 1);
    lv_label_set_text(hint, "");
    lv_obj_set_style_text_font(hint, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_user_data(row, hint);
    RefreshEntry(row);
    lv_timer_t* timer = lv_timer_create([](lv_timer_t* t) { RefreshEntry(static_cast<lv_obj_t*>(lv_timer_get_user_data(t))); },
                                        1000, row);
    lv_obj_add_event_cb(row, [](lv_event_t* event) {
        lv_timer_delete(static_cast<lv_timer_t*>(lv_event_get_user_data(event)));
    }, LV_EVENT_DELETE, timer);
    return row;
}
