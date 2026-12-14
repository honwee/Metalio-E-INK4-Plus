#include <cstdio>
#include <cstring>
#include "assets/lang_cellular.h"
#include "assets/lang_charging.h"
#include "business/network/network_settings.h"
#include "boards/common/power/cx25601n/charger_control.h"
#include "ui/apps/settings/settings_tabs.h"
#include "assets/lang_config.h"
#include "assets/lang_hotspot.h"
#include "assets/lang_muse.h"
#include "business/muse/muse_service.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/apps/standby/standby_muse.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "ui/common/drawing/font/ui_fonts.h"

static constexpr int kCurrentCount = sizeof(kChargeCurrentOptionsMa) / sizeof(kChargeCurrentOptionsMa[0]);

static constexpr PowerCpuMode kCpuModes[] = {
    PowerCpuMode::Saving,
    PowerCpuMode::Normal,
    PowerCpuMode::Performance,
};
static constexpr int kCpuModeCount = sizeof(kCpuModes) / sizeof(kCpuModes[0]);
static constexpr int kNetGraceCount =
    sizeof(kPowerPolicyNetGraceOptionsSec) / sizeof(kPowerPolicyNetGraceOptionsSec[0]);

static constexpr int kStandbyOffCount =
    sizeof(kPowerPolicyStandbyOffOptionsSec) / sizeof(kPowerPolicyStandbyOffOptionsSec[0]);

struct SettingsPowerTabPowerUi {
    lv_obj_t* charging_rows[kCurrentCount] = {};
    lv_obj_t* charging_error = nullptr;
    lv_obj_t* cpu_mode_rows[kCpuModeCount] = {};
    lv_obj_t* cpu_mode_hint = nullptr;
    lv_obj_t* grace_rows[kNetGraceCount] = {};
    lv_obj_t* standby_off_rows[kStandbyOffCount] = {};
    lv_obj_t* keep_cell_status = nullptr;  // 「待机时保持信号」未生效或已退回时的说明
};

static SettingsPowerTabPowerUi s_ui;

static const char* StandbyOffOptionTitle(int sec, char* buffer, size_t size) {
    switch (sec) {
        case 3600:
            return LangString_SETTINGS_POWER_1_HOUR;
        case 10800:
            return LangString_SETTINGS_POWER_3_HOURS;
        case 86400:
            return LangString_SETTINGS_POWER_24_HOURS;
        case 1800:
            return LangString_SETTINGS_POWER_30_MIN;
        case 0x7FFFFFFF:
            return LangString_HOTSPOT_AUTO_OFF_NEVER;
        default:
            std::snprintf(buffer, size, LangString_SETTINGS_POWER_SECONDS_FMT, sec);
            return buffer;
    }
}

static const char* SecOptionTitle(int sec, char* buffer, size_t size) {
    switch (sec) {
        case 0:
            return LangString_SETTINGS_POWER_OFF_NEVER;
        case 30:
            return LangString_SETTINGS_POWER_30_SEC;
        case 60:
            return LangString_SETTINGS_POWER_60_SEC;
        case 120:
            return LangString_SETTINGS_POWER_120_SEC;
        default:
            std::snprintf(buffer, size, LangString_SETTINGS_POWER_SECONDS_FMT, sec);
            return buffer;
    }
}

static void RefreshCharging() {
    const int current = ChargerControl_GetChargeCurrentMa();
    for (int i = 0; i < kCurrentCount; ++i) {
        SettingsSetListRowCurrent(s_ui.charging_rows[i], kChargeCurrentOptionsMa[i] == current);
    }
}

static void OnCurrentClicked(lv_event_t* e) {
    const int ma = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    const bool ok = ChargerControl_SetChargeCurrentMa(ma);
    lv_label_set_text(s_ui.charging_error, ok ? "" : LangString_SETTINGS_CHARGING_FAILED);
    lv_obj_set_flag(s_ui.charging_error, LV_OBJ_FLAG_HIDDEN, ok);
    RefreshCharging();
}

static void BuildCharging(lv_obj_t* page) {
    SettingsCreateSectionTitle(page, LangString_SETTINGS_CHARGING_CURRENT);
    auto* group = SettingsCreateListGroup(page);
    for (int i = 0; i < kCurrentCount; ++i) {
        const int ma = kChargeCurrentOptionsMa[i];
        char title[24];
        std::snprintf(title, sizeof(title), "%d mA", ma);
        s_ui.charging_rows[i] = SettingsCreateListRow(group, title, "", OnCurrentClicked, kChargeCurrentOptionsMa[i], false);
    }
    s_ui.charging_error = lv_label_create(page);
    lv_label_set_text(s_ui.charging_error, "");
    lv_obj_add_flag(s_ui.charging_error, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_text_font(s_ui.charging_error, UiFont(), 0);
    lv_obj_set_width(s_ui.charging_error, lv_pct(100));
    lv_label_set_long_mode(s_ui.charging_error, LV_LABEL_LONG_WRAP);
    RefreshCharging();
}

static void RefreshOptions() {
    auto& pp = PowerPolicy::GetInstance();
    const auto cpu_mode = pp.GetCpuMode();
    const int grace_s = pp.GetNetGraceSec();
    const int standby_off_s = pp.GetStandbyToShutdownSec();

    for (int i = 0; i < kCpuModeCount; ++i) {
        if (s_ui.cpu_mode_rows[i] != nullptr) {
            SettingsSetListRowCurrent(s_ui.cpu_mode_rows[i], kCpuModes[i] == cpu_mode);
        }
    }
    if (s_ui.cpu_mode_hint != nullptr) {
        const char* hint = LangString_SETTINGS_POWER_CPU_NORMAL_HINT;
        if (cpu_mode == PowerCpuMode::Saving) {
            hint = LangString_SETTINGS_POWER_CPU_SAVING_HINT;
        } else if (cpu_mode == PowerCpuMode::Performance) {
            hint = LangString_SETTINGS_POWER_CPU_PERFORMANCE_HINT;
        }
        lv_label_set_text(s_ui.cpu_mode_hint, hint);
    }
    for (int i = 0; i < kNetGraceCount; ++i) {
        if (s_ui.grace_rows[i] != nullptr) {
            SettingsSetListRowCurrent(s_ui.grace_rows[i], kPowerPolicyNetGraceOptionsSec[i] == grace_s);
        }
    }
    for (int i = 0; i < kStandbyOffCount; ++i) {
        if (s_ui.standby_off_rows[i] != nullptr) {
            SettingsSetListRowCurrent(s_ui.standby_off_rows[i], kPowerPolicyStandbyOffOptionsSec[i] == standby_off_s);
        }
    }
}

static void OnCpuModeClicked(lv_event_t* e) {
    const auto mode = static_cast<PowerCpuMode>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    PowerPolicy::GetInstance().SetCpuMode(mode);
    RefreshOptions();
}

static void OnNetGraceClicked(lv_event_t* e) {
    const int sec = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (PowerPolicy::GetInstance().GetNetGraceSec() == sec) {
        return;
    }
    PowerPolicy::GetInstance().SetNetGraceSec(sec);
    RefreshOptions();
}

static void OnStandbyOffClicked(lv_event_t* e) {
    const int sec = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    PowerPolicy::GetInstance().SetStandbyToShutdownSec(sec);
    RefreshOptions();
}

// 「待机时保持信号」状态说明：已退回官方行为时写原因；打开了但当前不是 4G 时提示不生效
static void RefreshKeepCellStatus() {
    if (s_ui.keep_cell_status == nullptr) {
        return;
    }
    auto& pp = PowerPolicy::GetInstance();
    char text[192] = "";
    const auto fallback = pp.GetStandbyKeepCellularFallback();
    if (pp.GetStandbyKeepCellular() && fallback != StandbyKeepCellFallback::None) {
        const char* reason = fallback == StandbyKeepCellFallback::WakeConfig  ? LangString_SETTINGS_POWER_KEEP_CELL_FB_WAKE
                             : fallback == StandbyKeepCellFallback::WakeStorm ? LangString_SETTINGS_POWER_KEEP_CELL_FB_STORM
                                                                              : LangString_SETTINGS_POWER_KEEP_CELL_FB_BUSY;
        std::snprintf(text, sizeof(text), LangString_SETTINGS_POWER_KEEP_CELL_FALLBACK_FMT, reason);
    } else if (pp.GetStandbyKeepCellular() && !pp.StandbyKeepsCellular()) {
        std::snprintf(text, sizeof(text), "%s", LangString_SETTINGS_POWER_KEEP_CELL_INACTIVE);
    }
    lv_label_set_text(s_ui.keep_cell_status, text);
    lv_obj_set_flag(s_ui.keep_cell_status, LV_OBJ_FLAG_HIDDEN, text[0] == '\0');
}

static void BuildKeepCellular(lv_obj_t* page) {
    if (!NetworkSettingsSupportsCellular()) {
        return;
    }
    auto* section = SettingsCreateSection(page, nullptr);
    auto* toggle = SettingsCreateToggle(SettingsCreateListGroup(section), LangString_SETTINGS_POWER_KEEP_CELL,
                                        [](lv_event_t* event) {
                                            const bool on = lv_obj_has_state(lv_event_get_current_target_obj(event),
                                                                             LV_STATE_CHECKED);
                                            PowerPolicy::GetInstance().SetStandbyKeepCellular(on);
                                            RefreshKeepCellStatus();
                                        });
    lv_obj_set_state(toggle, LV_STATE_CHECKED, PowerPolicy::GetInstance().GetStandbyKeepCellular());
    SettingsCreateSectionHint(section, LangString_SETTINGS_POWER_KEEP_CELL_HINT);
    s_ui.keep_cell_status = SettingsCreateSectionHint(section, "");
    RefreshKeepCellStatus();
}

void SettingsPowerTab_Build(lv_obj_t* page) {
    s_ui = {};
    lv_obj_set_style_pad_row(page, kSettingsSectionGap, 0);
    auto* cpu = SettingsCreateSection(page, LangString_SETTINGS_POWER_CPU_MODE_TITLE);
    auto* cpu_group = SettingsCreateListGroup(cpu);
    const char* mode_titles[] = {
        LangString_SETTINGS_POWER_CPU_SAVING,
        LangString_SETTINGS_POWER_CPU_NORMAL,
        LangString_SETTINGS_POWER_CPU_PERFORMANCE,
    };
    for (int i = 0; i < kCpuModeCount; ++i) {
        s_ui.cpu_mode_rows[i] = SettingsCreateListRow(cpu_group, mode_titles[i], "", OnCpuModeClicked,
                                                     static_cast<int>(kCpuModes[i]), false);
    }
    s_ui.cpu_mode_hint = SettingsCreateSectionHint(cpu, "");
    auto* network = SettingsCreateSection(page, LangString_SETTINGS_POWER_NET_GRACE_TITLE);
    auto* network_group = SettingsCreateListGroup(network);
    for (int i = 0; i < kNetGraceCount; ++i) {
        char title[32];
        const int seconds = kPowerPolicyNetGraceOptionsSec[i];
        s_ui.grace_rows[i] = SettingsCreateListRow(network_group, SecOptionTitle(seconds, title, sizeof(title)), "",
                                                   OnNetGraceClicked, seconds, false);
    }
    SettingsCreateSectionHint(network, LangString_SETTINGS_POWER_NET_GRACE_HINT);
    auto* shutdown = SettingsCreateSection(page, LangString_SETTINGS_POWER_OFF_TITLE);
    auto* shutdown_group = SettingsCreateListGroup(shutdown);
    for (int i = 0; i < kStandbyOffCount; ++i) {
        char title[32];
        const int seconds = kPowerPolicyStandbyOffOptionsSec[i];
        s_ui.standby_off_rows[i] = SettingsCreateListRow(shutdown_group,
            StandbyOffOptionTitle(seconds, title, sizeof(title)), "", OnStandbyOffClicked, seconds, false);
    }
    SettingsCreateSectionHint(shutdown, LangString_SETTINGS_POWER_OFF_HINT);
    BuildCharging(SettingsCreateSection(page, nullptr));
    auto* standby = SettingsCreateSection(page, LangString_SETTINGS_POWER_STANDBY_TITLE);
    auto* standby_group = SettingsCreateListGroup(standby);
    char duration[32];
    const bool minutes = BOARD_IDLE_TO_STANDBY_SECONDS % 60 == 0;
    const char* format = minutes ? (LangString_SETTINGS_D_MIN) :
                                  LangString_SETTINGS_POWER_SECONDS_FMT;
    std::snprintf(duration, sizeof(duration), format,
                  minutes ? BOARD_IDLE_TO_STANDBY_SECONDS / 60 : BOARD_IDLE_TO_STANDBY_SECONDS);
    auto* standby_row = SettingsCreateListRow(standby_group, duration, "", nullptr, 0, false);
    SettingsSetListRowCurrent(standby_row, true);
    char hint[128];
    std::snprintf(hint, sizeof(hint), LangString_SETTINGS_POWER_STANDBY_HINT, duration);
    SettingsCreateSectionHint(standby, hint);
    // 待机样式「Muse 简报」：与 Muse 设置视图里的是同一个开关；关闭即恢复原来的待机样式（壁纸或经典页）
    auto* standby_brief = SettingsCreateToggle(SettingsCreateListGroup(standby), LangString_MUSE_STANDBY_BRIEF,
                                               [](lv_event_t* event) {
                                                   const bool enabled = lv_obj_has_state(
                                                       lv_event_get_current_target_obj(event), LV_STATE_CHECKED);
                                                   if (StandbyMuse_Enabled() != enabled) {
                                                       MuseSetStandbyBriefPref(enabled);
                                                   }
                                               });
    lv_obj_set_state(standby_brief, LV_STATE_CHECKED, StandbyMuse_Enabled());
    SettingsCreateSectionHint(standby, LangString_MUSE_STANDBY_BRIEF_HINT);
    BuildKeepCellular(page);
    RefreshOptions();
}

void SettingsPowerTab_Reset() {
    s_ui = {};
}
