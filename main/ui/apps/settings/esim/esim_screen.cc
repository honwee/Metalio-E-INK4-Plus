#include "ui/apps/settings/esim/esim_screen.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <esp_timer.h>
#include "assets/lang_config.h"
#include "assets/lang_esim.h"
#include "assets/lang_screen.h"
#include "business/esim/esim_service.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/apps/settings/settings_screen.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/modal.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/ime/zh_CN/screen_pinyin_input.h"
#include "ui/common/widgets/screen_common.h"

static constexpr const char* kScreenId = "esim";

struct EsimUi {
    lv_obj_t* scr = nullptr;
    lv_obj_t* content = nullptr;
    lv_obj_t* overlay = nullptr;      // 进度浮层（切换、改昵称）
    lv_obj_t* overlay_msg = nullptr;
    lv_obj_t* editor = nullptr;       // 昵称输入面板
    lv_obj_t* editor_input = nullptr;
    int domain = 0;                   // 当前查看的安全域（快照下标）
    bool eid_full = false;
    bool loaded = false;              // 至少完成过一次读取
    EsimFail last_fail = EsimFail::None;
    EsimRequestPtr request;
    EsimProgress shown_progress = EsimProgress::Queued;
    int shown_countdown = -2;
    EsimGuardState shown_guard = EsimGuardState::Idle;
    int shown_guard_seconds = -1;
    int action_aid = -1;              // 当前操作的配置
    std::string action_iccid;
    std::string action_name;
};

static EsimUi s_ui;
static UiPageLifecycle s_page;
static UiModal s_overlay_modal;
static UiModal s_editor_modal;

static void Rebuild();

// ---------- 文案小工具 ----------

static std::string DisplayName(const esim::ProfileInfo& p) {
    if (!p.nickname.empty()) {
        return p.nickname;
    }
    if (!p.provider.empty()) {
        return p.provider;
    }
    if (!p.name.empty()) {
        return p.name;
    }
    return LangString_ESIM_UNNAMED;
}

static const char* ClassName(esim::ProfileClass c) {
    switch (c) {
        case esim::ProfileClass::Test: return LangString_ESIM_CLASS_TEST;
        case esim::ProfileClass::Provisioning: return LangString_ESIM_CLASS_PROVISIONING;
        case esim::ProfileClass::Operational: return LangString_ESIM_CLASS_OPERATIONAL;
        default: return "";
    }
}

static const char* DomainLabel(const esim::Domain& d) {
    size_t count = 0;
    const esim::IsdrAid* table = esim::IsdrAidTable(count);
    return d.aid_index >= 0 && static_cast<size_t>(d.aid_index) < count ? table[d.aid_index].label : "?";
}

static const esim::Domain* CurrentDomain(const EsimSnapshot& snapshot) {
    if (snapshot.domains.empty()) {
        return nullptr;
    }
    const int index = std::clamp(s_ui.domain, 0, static_cast<int>(snapshot.domains.size()) - 1);
    return &snapshot.domains[index];
}

// ---------- 浮层 ----------

static void CloseOverlay() {
    s_overlay_modal.Unbind();
    if (s_ui.overlay != nullptr) {
        lv_obj_delete(s_ui.overlay);
    }
    s_ui.overlay = nullptr;
    s_ui.overlay_msg = nullptr;
}

static void OpenOverlay(const char* text) {
    if (s_ui.scr == nullptr) {
        return;
    }
    CloseOverlay();
    lv_obj_t* mask = lv_obj_create(s_ui.scr);
    lv_obj_remove_style_all(mask);
    lv_obj_set_size(mask, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(mask, 0, 0);
    ScreenApplyDotBackdrop(mask);
    lv_obj_clear_flag(mask, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(mask, LV_OBJ_FLAG_CLICKABLE);
    s_ui.overlay = mask;
    // 切换进行中不允许关闭（结果出来后由轮询关闭）
    s_overlay_modal.Bind(mask, nullptr, nullptr, UiModalPolicy::Locked);

    lv_obj_t* card = lv_obj_create(mask);
    lv_obj_remove_style_all(card);
    ScreenStyleDialogCard(card, UiSx(20));
    lv_obj_set_size(card, LV_HOR_RES - UiSx(80), LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(card, UiSy(96), 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_center(card);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t* label = lv_label_create(card);
    lv_label_set_text(label, text ? text : "");
    lv_obj_set_width(label, LV_PCT(100));
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    s_ui.overlay_msg = label;
}

static void SetOverlayText(const char* text) {
    if (s_ui.overlay_msg != nullptr && std::strcmp(lv_label_get_text(s_ui.overlay_msg), text) != 0) {
        lv_label_set_text(s_ui.overlay_msg, text);
    }
}

// ---------- 昵称输入 ----------

static void CloseEditor() {
    s_editor_modal.Unbind();
    if (s_ui.editor != nullptr) {
        lv_obj_t* editor = s_ui.editor;
        s_ui.editor = nullptr;
        s_ui.editor_input = nullptr;
        lv_obj_delete(editor);
    }
}

static void SubmitNickname() {
    if (s_ui.editor_input == nullptr) {
        return;
    }
    std::string nickname = lv_textarea_get_text(s_ui.editor_input);
    while (!nickname.empty() && nickname.back() == ' ') {
        nickname.pop_back();
    }
    while (!nickname.empty() && nickname.front() == ' ') {
        nickname.erase(0, 1);
    }
    if (nickname.size() > esim::kNicknameMaxBytes) {
        ScreenShowToast(LangString_ESIM_NICK_TOO_LONG);
        return;
    }
    CloseEditor();
    auto request = EsimSubmitNickname(s_ui.action_aid, s_ui.action_iccid, nickname);
    if (!request) {
        ScreenShowToast(LangString_ESIM_FAIL_BUSY);
        return;
    }
    s_ui.request = request;
    OpenOverlay(LangString_ESIM_NICK_SAVING);
}

static void OpenEditor(const std::string& current) {
    if (s_ui.scr == nullptr || s_ui.editor != nullptr) {
        return;
    }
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
    lv_label_set_text(title, LangString_ESIM_NICK_TITLE);
    lv_obj_set_style_text_font(title, UiFont(UiFontRole::TitleEmphasis), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, bar.height + UiSy(10));
    lv_obj_t* back = SettingsCreateBackButton(panel, [](lv_event_t*) { CloseEditor(); });
    lv_obj_set_pos(back, UiSx(6), bar.height + UiSy(2));

    lv_obj_t* field = lv_obj_create(panel);
    lv_obj_remove_style_all(field);
    lv_obj_set_size(field, LV_HOR_RES - UiSx(48), UiSy(64));
    lv_obj_set_pos(field, UiSx(24), bar.height + UiSy(68));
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
    lv_textarea_set_max_length(input, esim::kNicknameMaxBytes);  // 字符上限；字节上限在提交时核对
    lv_obj_set_scroll_dir(input, LV_DIR_HOR);
    lv_textarea_set_placeholder_text(input, LangString_ESIM_NICK_HINT);
    lv_obj_set_style_border_color(input, UiColorForeground(), LV_PART_CURSOR);
    lv_obj_set_style_border_width(input, 2, LV_PART_CURSOR);
    lv_obj_set_style_border_side(input, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR);
    lv_obj_set_style_anim_duration(input, 0, LV_PART_CURSOR);
    lv_textarea_set_text(input, current.c_str());
    lv_obj_add_state(input, LV_STATE_FOCUSED);
    s_ui.editor_input = input;

    if (ScreenPinyinInputCreate(panel, input, [] { SubmitNickname(); }) == nullptr) {
        CloseEditor();
        ScreenShowToast(LangString_COMMON_MEMORY_RETRY);
    }
}

// ---------- 操作 ----------

static void StartProbe() {
    if (s_ui.request && !s_ui.request->completed.load(std::memory_order_acquire)) {
        return;
    }
    s_ui.request = EsimSubmitProbe();
    if (!s_ui.request) {
        s_ui.request = EsimCurrent();  // 其他入口（调试通道）正在操作，等它完成
    }
}

static void ConfirmEnable() {
    char rule[200];
    std::snprintf(rule, sizeof(rule), EsimAutoRollbackEnabled() ? LangString_ESIM_RULE_AUTO_FMT : LangString_ESIM_RULE_MANUAL_FMT,
                  kEsimGuardSeconds);
    char message[512];
    std::snprintf(message, sizeof(message), LangString_ESIM_ENABLE_CONFIRM_FMT, s_ui.action_name.c_str(), rule);
    ScreenDialogAction actions[] = {
        {LangString_COMMON_CANCEL, {}},
        {LangString_ESIM_ACTION_ENABLE, [] {
            auto request = EsimSubmitEnable(s_ui.action_aid, s_ui.action_iccid);
            if (!request) {
                ScreenShowToast(LangString_ESIM_FAIL_BUSY);
                return;
            }
            s_ui.request = request;
            s_ui.shown_progress = EsimProgress::Queued;
            s_ui.shown_countdown = -2;
            OpenOverlay(LangString_ESIM_ENABLING);
        }},
    };
    ScreenShowChoiceDialog(s_ui.scr, message, actions, 2);
}

static void OnProfileClicked(lv_event_t* event) {
    const auto snapshot = EsimLastSnapshot();
    const esim::Domain* domain = snapshot ? CurrentDomain(*snapshot) : nullptr;
    const int index = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(event)));
    if (domain == nullptr || index < 0 || static_cast<size_t>(index) >= domain->profiles.size()) {
        return;
    }
    if (s_ui.request && !s_ui.request->completed.load(std::memory_order_acquire)) {
        ScreenShowToast(LangString_ESIM_FAIL_BUSY);
        return;
    }
    const esim::ProfileInfo& profile = domain->profiles[index];
    s_ui.action_aid = domain->aid_index;
    s_ui.action_iccid = profile.iccid;
    s_ui.action_name = DisplayName(profile);
    const std::string nickname = profile.nickname;
    const bool enabled = profile.state == esim::ProfileState::Enabled;
    ScreenDialogAction actions[3] = {
        {LangString_COMMON_CANCEL, {}},
        {LangString_ESIM_ACTION_NICKNAME, [nickname] { OpenEditor(nickname); }},
        {LangString_ESIM_ACTION_ENABLE, [] { ConfirmEnable(); }},
    };
    ScreenShowChoiceDialog(s_ui.scr, s_ui.action_name.c_str(), actions, enabled ? 2 : 3);
}

static void ShowRollbackChoice(lv_obj_t* parent) {
    char text[200];
    std::snprintf(text, sizeof(text), LangString_ESIM_ROLLBACK_PROMPT_FMT, kEsimGuardSeconds);
    ScreenDialogAction actions[] = {
        {LangString_ESIM_KEEP, [] { EsimGuardKeep(); }},
        {LangString_ESIM_ROLLBACK, [] {
            auto request = EsimSubmitRollback();
            if (!request || (request->completed.load() && !request->ok)) {
                ScreenShowToast(request ? EsimFailText(request->fail) : LangString_ESIM_FAIL_BUSY);
                return;
            }
            ScreenShowToast(LangString_ESIM_ROLLING_BACK);
        }},
    };
    ScreenShowChoiceDialog(parent, text, actions, 2);
}

// ---------- 构建 ----------

static lv_obj_t* CreateProfileRow(lv_obj_t* group, const esim::ProfileInfo& p, int index) {
    lv_obj_t* row = lv_obj_create(group);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(row, UiSy(51), 0);
    lv_obj_set_style_pad_hor(row, UiSx(11), 0);
    lv_obj_set_style_pad_ver(row, UiSy(9), 0);
    lv_obj_set_style_pad_row(row, UiSy(2), 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, UiColorForeground(), 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(row);
    lv_obj_add_event_cb(row, OnProfileClicked, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<intptr_t>(index)));

    const bool enabled = p.state == esim::ProfileState::Enabled;
    lv_obj_t* line = lv_obj_create(row);
    lv_obj_remove_style_all(line);
    lv_obj_set_size(line, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(line, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(line, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(line, UiSx(10), 0);
    lv_obj_clear_flag(line, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_t* title = lv_label_create(line);
    lv_label_set_text(title, DisplayName(p).c_str());
    lv_obj_set_width(title, 0);
    lv_obj_set_flex_grow(title, 1);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(title, UiFont(enabled ? UiFontRole::Emphasis : UiFontRole::Body), 0);
    lv_obj_t* state = lv_label_create(line);
    lv_label_set_text(state, enabled ? LangString_ESIM_STATE_ENABLED : LangString_ESIM_STATE_DISABLED);
    lv_obj_set_style_text_font(state, UiFont(enabled ? UiFontRole::Emphasis : UiFontRole::Caption), 0);

    std::string detail;
    if (!p.name.empty() && p.name != DisplayName(p)) {
        detail = p.name;
    }
    if (!p.provider.empty() && p.provider != DisplayName(p) && p.provider != p.name) {
        detail += (detail.empty() ? "" : " · ") + p.provider;
    }
    detail += (detail.empty() ? "" : " · ") + std::string("ICCID \xE2\x80\xA6") + esim::LastChars(p.iccid, 4);
    const char* cls = ClassName(p.profile_class);
    if (cls[0]) {
        detail += std::string(" · ") + cls;
    }
    lv_obj_t* sub = lv_label_create(row);
    lv_label_set_text(sub, detail.c_str());
    lv_obj_set_width(sub, lv_pct(100));
    lv_label_set_long_mode(sub, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(sub, UiFont(UiFontRole::Caption), 0);
    return row;
}

static void BuildGuardBanner(lv_obj_t* page) {
    const EsimGuardState guard = EsimGuardGetState();
    s_ui.shown_guard = guard;
    s_ui.shown_guard_seconds = EsimGuardSecondsLeft();
    if (guard == EsimGuardState::Idle) {
        return;
    }
    auto* section = SettingsCreateSection(page);
    if (guard == EsimGuardState::Watching) {
        char text[160];
        std::snprintf(text, sizeof(text), "%s（%d s）", LangString_ESIM_GUARD_WATCHING, s_ui.shown_guard_seconds);
        SettingsCreateSectionHint(section, text);
        return;
    }
    if (guard == EsimGuardState::RollingBack) {
        SettingsCreateSectionHint(section, LangString_ESIM_ROLLING_BACK);
        return;
    }
    SettingsCreateSectionHint(section, LangString_ESIM_GUARD_OFFER);
    auto* group = SettingsCreateListGroup(section);
    SettingsCreateListRow(group, LangString_ESIM_ROLLBACK, "", [](lv_event_t*) { ShowRollbackChoice(s_ui.scr); });
    SettingsCreateListRow(group, LangString_ESIM_KEEP, "", [](lv_event_t*) {
        EsimGuardKeep();
        Rebuild();
    }, 0, false);
}

static void BuildNeedExternal(lv_obj_t* page) {
    auto* section = SettingsCreateSection(page);
    SettingsCreateSectionHint(section, LangString_ESIM_NEED_EXTERNAL);
    auto* group = SettingsCreateListGroup(section);
    SettingsCreateListRow(group, LangString_ESIM_GO_CELLULAR, "", [](lv_event_t*) {
        ScreenNavigateTo(SettingsScreen::CreateCellular);
    });
}

static void BuildFailure(lv_obj_t* page) {
    auto* section = SettingsCreateSection(page);
    char text[200];
    if (s_ui.request && s_ui.request->operation == EsimOperation::Probe &&
        (s_ui.request->cme >= 0 || s_ui.request->sw != 0)) {
        std::snprintf(text, sizeof(text), "%s\n(CME %d, SW %04X)", EsimFailText(s_ui.last_fail), s_ui.request->cme,
                      s_ui.request->sw);
    } else {
        std::snprintf(text, sizeof(text), "%s", EsimFailText(s_ui.last_fail));
    }
    SettingsCreateSectionHint(section, text);
    auto* group = SettingsCreateListGroup(section);
    SettingsCreateListRow(group, LangString_ESIM_RELOAD, "", [](lv_event_t*) {
        StartProbe();
        Rebuild();
    });
}

static void BuildSnapshot(lv_obj_t* page, const EsimSnapshot& snapshot) {
    const esim::Domain* domain = CurrentDomain(snapshot);
    if (domain == nullptr) {
        return;
    }
    // eSTK.me 等双安全域：分组切换查看，启用只作用于当前域
    if (snapshot.domains.size() > 1) {
        auto* section = SettingsCreateSection(page, LangString_ESIM_CARD_SECTION);
        auto* group = SettingsCreateListGroup(section);
        for (size_t i = 0; i < snapshot.domains.size(); ++i) {
            char title[64];
            std::snprintf(title, sizeof(title), LangString_ESIM_CARD_FMT, static_cast<int>(i + 1),
                          DomainLabel(snapshot.domains[i]));
            auto* row = SettingsCreateListRow(group, title, "", [](lv_event_t* event) {
                s_ui.domain = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(event)));
                s_ui.eid_full = false;
                Rebuild();
            }, static_cast<intptr_t>(i), false);
            SettingsSetListRowCurrent(row, static_cast<int>(i) == s_ui.domain);
        }
    }

    auto* info = SettingsCreateSection(page);
    auto* group = SettingsCreateListGroup(info);
    const std::string eid = s_ui.eid_full ? domain->eid : esim::MaskMiddle(domain->eid, 6, 4);
    SettingsCreateListRow(group, LangString_ESIM_EID, eid.c_str(), [](lv_event_t*) {
        s_ui.eid_full = !s_ui.eid_full;
        Rebuild();
    }, 0, false);
    if (domain->info.has_resource) {
        char space[32];
        std::snprintf(space, sizeof(space), LangString_ESIM_FREE_FMT, static_cast<unsigned>(domain->info.free_nvm / 1024));
        SettingsCreateListRow(group, LangString_ESIM_FREE_SPACE, space, nullptr, 0, false);
    }
    if (!domain->info.svn.empty()) {
        SettingsCreateListRow(group, LangString_ESIM_VERSION, domain->info.svn.c_str(), nullptr, 0, false);
    }
    if (!snapshot.estk_sku.empty()) {
        const std::string product = snapshot.estk_firmware.empty() ? snapshot.estk_sku
                                                                   : snapshot.estk_sku + " " + snapshot.estk_firmware;
        SettingsCreateListRow(group, LangString_ESIM_PRODUCT, product.c_str(), nullptr, 0, false);
    }
    lv_obj_set_style_border_width(lv_obj_get_child(group, -1), 0, 0);
    if (!s_ui.eid_full) {
        SettingsCreateSectionHint(info, LangString_ESIM_EID_TAP_HINT);
    }

    auto* profiles = SettingsCreateSection(page, LangString_ESIM_PROFILES);
    if (domain->profiles_error != 0) {
        SettingsCreateSectionHint(profiles, LangString_ESIM_PROFILES_FAILED);
    } else if (domain->profiles.empty()) {
        SettingsCreateSectionHint(profiles, LangString_ESIM_NO_PROFILES);
    } else {
        auto* list = SettingsCreateListGroup(profiles);
        for (size_t i = 0; i < domain->profiles.size(); ++i) {
            CreateProfileRow(list, domain->profiles[i], static_cast<int>(i));
        }
        lv_obj_set_style_border_width(lv_obj_get_child(list, -1), 0, 0);
    }
    if (domain->notifications >= 0) {
        char text[96];
        std::snprintf(text, sizeof(text), LangString_ESIM_NOTIFICATIONS_FMT, domain->notifications);
        SettingsCreateSectionHint(profiles, text);
    }
}

static void BuildSettings(lv_obj_t* page) {
    auto* section = SettingsCreateSection(page);
    auto* group = SettingsCreateListGroup(section);
    auto* toggle = SettingsCreateToggle(group, LangString_ESIM_AUTO_ROLLBACK, [](lv_event_t* event) {
        EsimSetAutoRollback(lv_obj_has_state(lv_event_get_current_target_obj(event), LV_STATE_CHECKED));
    });
    lv_obj_set_state(toggle, LV_STATE_CHECKED, EsimAutoRollbackEnabled());
    SettingsCreateListRow(group, LangString_ESIM_RELOAD, "", [](lv_event_t*) {
        StartProbe();
        Rebuild();
    });
    lv_obj_set_style_border_width(lv_obj_get_child(group, -1), 0, 0);
    char hint[200];
    std::snprintf(hint, sizeof(hint), LangString_ESIM_AUTO_ROLLBACK_HINT_FMT, kEsimGuardSeconds);
    SettingsCreateSectionHint(section, hint);
}

static void Rebuild() {
    if (s_ui.content == nullptr) {
        return;
    }
    const lv_coord_t offset = lv_obj_get_scroll_y(s_ui.content);
    lv_obj_clean(s_ui.content);
    BuildGuardBanner(s_ui.content);
    const bool probing = s_ui.request && s_ui.request->operation == EsimOperation::Probe &&
                         !s_ui.request->completed.load(std::memory_order_acquire);
    const bool slot_issue = s_ui.last_fail == EsimFail::InternalSlot || s_ui.last_fail == EsimFail::NotCellular ||
                            s_ui.last_fail == EsimFail::CellularOff;
    const auto snapshot = EsimLastSnapshot();
    if (!probing && (slot_issue || (!s_ui.loaded && !EsimSlotLooksReady()))) {
        BuildNeedExternal(s_ui.content);
    } else if (probing && !snapshot) {
        SettingsCreateSectionHint(SettingsCreateSection(s_ui.content), LangString_ESIM_READING);
    } else if (!probing && s_ui.last_fail != EsimFail::None) {
        BuildFailure(s_ui.content);
    } else if (snapshot) {
        if (probing) {
            SettingsCreateSectionHint(SettingsCreateSection(s_ui.content), LangString_ESIM_READING);
        }
        BuildSnapshot(s_ui.content, *snapshot);
        BuildSettings(s_ui.content);
    }
    lv_obj_update_layout(s_ui.content);
    lv_obj_scroll_to_y(s_ui.content, offset, LV_ANIM_OFF);
}

// ---------- 轮询 ----------

static void PollRequest() {
    if (!s_ui.request) {
        return;
    }
    const auto& r = *s_ui.request;
    const bool done = r.completed.load(std::memory_order_acquire);
    if (r.operation == EsimOperation::Enable || r.operation == EsimOperation::Rollback) {
        if (done && !r.ok) {
            auto finished = std::move(s_ui.request);
            CloseOverlay();
            ScreenShowToast(EsimRequestErrorText(*finished).c_str());
            Rebuild();
            return;
        }
        const auto progress = r.progress.load(std::memory_order_acquire);
        const int remaining = progress == EsimProgress::Restart
                                  ? static_cast<int>(std::max<int64_t>(0, r.reboot_at_us.load() - esp_timer_get_time()) / 1000000)
                                  : -1;
        if (progress == s_ui.shown_progress && remaining == s_ui.shown_countdown) {
            return;
        }
        s_ui.shown_progress = progress;
        s_ui.shown_countdown = remaining;
        if (s_ui.overlay == nullptr) {
            OpenOverlay(LangString_ESIM_ENABLING);
        }
        char text[96];
        switch (progress) {
            case EsimProgress::Offline:
                SetOverlayText(LangString_ESIM_RADIO_OFF);
                break;
            case EsimProgress::Online:
                SetOverlayText(LangString_ESIM_RADIO_ON);
                break;
            case EsimProgress::Restart:
                std::snprintf(text, sizeof(text), LangString_ESIM_REBOOT_FMT, std::max(1, remaining));
                SetOverlayText(remaining > 0 ? text : LangString_ESIM_REBOOTING);
                break;
            default:
                SetOverlayText(r.operation == EsimOperation::Rollback ? LangString_ESIM_ROLLING_BACK
                                                                      : LangString_ESIM_ENABLING);
                break;
        }
        return;
    }
    if (!done) {
        return;
    }
    auto finished = std::move(s_ui.request);
    if (finished->operation == EsimOperation::Probe) {
        s_ui.loaded = true;
        s_ui.last_fail = finished->fail;
        if (finished->ok && finished->snapshot &&
            s_ui.domain >= static_cast<int>(finished->snapshot->domains.size())) {
            s_ui.domain = 0;
        }
        s_ui.request = std::move(finished);  // 保留结果以显示 CME/SW（已完成，不会再次轮询处理）
        Rebuild();
        s_ui.request.reset();
        return;
    }
    // 改昵称
    CloseOverlay();
    ScreenShowToast(finished->ok ? LangString_ESIM_NICK_SAVED : EsimRequestErrorText(*finished).c_str());
    Rebuild();
}

static void Poll() {
    PollRequest();
    const EsimGuardState guard = EsimGuardGetState();
    const int seconds = EsimGuardSecondsLeft();
    if (guard != s_ui.shown_guard || (guard == EsimGuardState::Watching && seconds / 10 != s_ui.shown_guard_seconds / 10)) {
        Rebuild();
    }
}

// 屏幕删除时子控件随之删除，这里只撤销登记与指针
static void Leave() {
    s_page.Unbind();
    s_overlay_modal.Unbind();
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
    if (s_ui.content != nullptr && (std::strcmp(key, "vk_prev") == 0 || std::strcmp(key, "vk_next") == 0)) {
        SettingsScrollPage(s_ui.content, std::strcmp(key, "vk_next") == 0 ? 1 : -1);
        return true;
    }
    return false;
}

lv_obj_t* EsimScreen::Create() {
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
    lv_label_set_text(title, LangString_ESIM_TITLE);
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
    VkKeyScreenDesc keys{EsimScreen::Create};
    keys.on_key = OnKey;
    VkKey_AttachScreen(scr, kScreenId, keys);
    s_page.Bind(scr, {Poll, nullptr, nullptr, 200});

    // 正在切换（例如从首页重新进入）时继续显示进度；否则外置卡槽就绪就读取卡片
    s_ui.request = EsimCurrent();
    if (!s_ui.request && EsimSlotLooksReady()) {
        StartProbe();
    }
    Rebuild();
    return scr;
}

// ---------- 蜂窝设置页入口 ----------

static void RefreshEntry(lv_obj_t* row) {
    lv_obj_t* hint = static_cast<lv_obj_t*>(lv_obj_get_user_data(row));
    const bool ready = EsimSlotLooksReady();
    const char* text = ready ? "" : LangString_ESIM_ENTRY_NEED_EXT;
    if (hint != nullptr && std::strcmp(lv_label_get_text(hint), text) != 0) {
        lv_label_set_text(hint, text);
    }
    const lv_opa_t opa = ready ? LV_OPA_COVER : LV_OPA_50;
    if (lv_obj_get_style_text_opa(row, LV_PART_MAIN) != opa) {  // 只在变化时重绘，避免墨水屏频繁刷新
        lv_obj_set_style_text_opa(row, opa, 0);
    }
}

lv_obj_t* EsimSettingsAppendEntry(lv_obj_t* list) {
    auto* row = SettingsCreateListRow(list, LangString_ESIM_TITLE, "", [](lv_event_t*) {
        if (!EsimSlotLooksReady()) {
            ScreenShowToast(LangString_ESIM_FAIL_INTERNAL);
            return;
        }
        ScreenNavigateTo(EsimScreen::Create);
    });
    // 右侧提示插在标题与箭头之间
    lv_obj_t* hint = lv_label_create(row);
    lv_obj_move_to_index(hint, 1);
    lv_label_set_text(hint, "");
    lv_obj_set_style_text_font(hint, UiFont(UiFontRole::Caption), 0);
    lv_obj_set_user_data(row, hint);
    RefreshEntry(row);
    // 切卡槽结果异步回来，定时刷新灰显状态；行删除时停止
    lv_timer_t* timer = lv_timer_create([](lv_timer_t* t) { RefreshEntry(static_cast<lv_obj_t*>(lv_timer_get_user_data(t))); },
                                        500, row);
    lv_obj_add_event_cb(row, [](lv_event_t* event) {
        lv_timer_delete(static_cast<lv_timer_t*>(lv_event_get_user_data(event)));
    }, LV_EVENT_DELETE, timer);
    return row;
}

// ---------- 全局回滚提示 ----------

void EsimUiInstallNotifications() {
    EsimSetRollbackListener([] {
        if (!ScreenLvAsync([](void*) {
                if (StandbyPresentation::IsActive() || EsimGuardGetState() != EsimGuardState::Offered) {
                    return;  // 待机不打扰；进入 eSIM 页面时有切回入口
                }
                ShowRollbackChoice(lv_screen_active());
            })) {
            // 投递失败时界面上仍有入口（eSIM 页面横幅）
        }
    });
}
