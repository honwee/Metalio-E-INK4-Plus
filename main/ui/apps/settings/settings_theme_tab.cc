#include "assets/lang_config.h"
#include "ui/apps/settings/settings_tabs.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/widgets/screen_frontlight.h"
#include "ui/common/widgets/screen_common.h"

// 深浅色模式（设置 → 显示与前光 → 显示模式）；首页样式只有设计方向 C 一种，不再提供选择
struct SettingsThemeUi {
    lv_obj_t* modes[2] = {};  // 白天与黑夜模式选项
};

static SettingsThemeUi s_ui;

static void RefreshThemeOptions() {
    for (int i = 0; i < 2; ++i) {
        if (s_ui.modes[i]) {
            SettingsSetListRowCurrent(s_ui.modes[i], UiThemeIsDark() == (i != 0));
        }
    }
}

static void OnModeClicked(lv_event_t* event) {
    const bool dark = reinterpret_cast<intptr_t>(lv_event_get_user_data(event)) != 0;
    if (UiThemeIsDark() != dark && UiThemeSetDark(dark)) {
        RefreshThemeOptions();
        if (dark) {
            ScreenShowToast(LangString_SETTINGS_THEME_NIGHT_HINT);
        }
    }
}

void SettingsThemeTab_Build(lv_obj_t* page) {
    s_ui = {};
    ScreenFrontlightSetChangedCallback(RefreshThemeOptions);

    auto* modes = SettingsCreateSection(page, LangString_SETTINGS_THEME_MODE);
    auto* mode_group = SettingsCreateListGroup(modes);
    s_ui.modes[0] = SettingsCreateListRow(mode_group, LangString_SETTINGS_THEME_DAY, "", OnModeClicked, 0, false);
    s_ui.modes[1] = SettingsCreateListRow(mode_group, LangString_SETTINGS_THEME_NIGHT, "", OnModeClicked, 1, false);
    RefreshThemeOptions();
}

void SettingsThemeTab_Reset() {
    ScreenFrontlightSetChangedCallback(nullptr);
    s_ui = {};
}
