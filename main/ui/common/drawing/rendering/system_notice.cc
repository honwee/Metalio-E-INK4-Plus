#include <cstdio>
#include <ctime>
#include "assets/lang_config.h"
#include "assets/lang_screen.h"
#include "boards/common/board/board.h"
#include "sysmgmt/system_state.h"
#include "ui/common/drawing/display.h"
#include "sysmgmt/power/standby_presentation.h"
#include "sysmgmt/system_notice.h"

void UiShowSystemAlert(const char* status, const char* message, const char* emotion) {
    auto display = Board::GetInstance().GetDisplay();
    // message / emotion 原先只在已移除的对话页上显示；顶栏只显示状态文案
    (void)message;
    (void)emotion;
    display->SetStatus(status);
}

void UiRestoreIdleStatus() {
    auto display = Board::GetInstance().GetDisplay();
    // 固定文案页：不刷时钟
    if (!display->AllowsIdleStatusClock()) {
        const char* text = display->GetIdleStatusFixedText();
        display->SetStatus((text != nullptr && text[0] != '\0') ? text : LangString_STANDBY);
        return;
    }

    // 首页等 Idle：直接显示时钟
    time_t now = time(nullptr);
    struct tm tm_info = {};
    if (localtime_r(&now, &tm_info) != nullptr && tm_info.tm_year >= (2025 - 1900)) {
        char time_str[16];
        strftime(time_str, sizeof(time_str), "%H:%M", &tm_info);
        display->SetStatus(time_str);
    } else {
        display->SetStatus("--:--");
    }
}

void UiDismissSystemAlert() {
    if (SystemState::GetInstance().Device() == kDeviceStateIdle) {
        UiRestoreIdleStatus();
    }
}

void UiRestoreProvisioningStatus() {
    if (SystemState::GetInstance().Device() != kDeviceStateWifiConfiguring) {
        return;
    }
    auto* display = Board::GetInstance().GetDisplay();
    if (display == nullptr) {
        return;
    }
    display->SetStatus(LangString_WIFI_CONFIG_MODE);
}
