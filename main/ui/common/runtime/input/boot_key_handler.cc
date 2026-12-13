/**
 * @brief 电源键分发
 */
#include <esp_log.h>
#include "sysmgmt/update/update_presentation.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/common/runtime/input/boot_key_handler.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "boards/common/storage/usb_virtual_disk.h"
#include "business/network/hotspot_service.h"
#include "business/telephony/phone_call.h"
#include "assets/lang_hotspot.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"

#define TAG "BootKey"

static bool OtaBlocks() {
    return OtaUpgradeScreen::IsActive();
}

static void EnterStandbyAsync(void* /*arg*/) {
    StandbyPresentation::Show();
}

void PowerKey_OnClick() {
    if (OtaBlocks()) {
        return;
    }
    if (StandbyPresentation::IsActive()) {
        StandbyPresentation::RequestWake();
        return;
    }
    auto& usb = UsbVirtualDisk::GetInstance();
    if (usb.IsGadgetActive() || usb.IsBusy()) {
        ESP_LOGI(TAG, "power standby deferred: USB owns SD");
        return;
    }
    // 个人热点开启时待机（浅睡）会断开电脑的网络：只熄灭前光代替待机，关闭热点后恢复原行为
    if (HotspotScreenOff()) {
        ESP_LOGI(TAG, "power short during hotspot -> light off");
        ScreenLvAsync([](void*) { ScreenShowToast(LangString_HOTSPOT_STANDBY_BLOCKED); });
        return;
    }
    // 通话期间策略保持 Full，待机界面会冻结刷新却等不到关屏；先挂断再待机
    if (PhoneCallGetSnapshot().phase != PhoneCallPhase::Idle) {
        ESP_LOGI(TAG, "power short during call -> hangup");
        PhoneCallHangup("power_key");
    }
    ESP_LOGI(TAG, "power short -> standby");
    PowerPolicy::GetInstance().PreparePowerKeyStandby();
    if (!ScreenLvAsyncUrgent(EnterStandbyAsync)) {
        ScreenLvAsync(EnterStandbyAsync);
    }
}
