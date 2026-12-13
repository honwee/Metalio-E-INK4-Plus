#include "ui/common/widgets/hotspot_ui.h"

#include "assets/lang_config.h"
#include "assets/lang_hotspot.h"
#include "ui/common/widgets/screen_common.h"

const char* HotspotUiErrorText(HotspotResult result) {
    switch (result) {
        case HotspotResult::Ok: return nullptr;
        case HotspotResult::Unsupported: return LangString_HOTSPOT_ERR_UNSUPPORTED;
        case HotspotResult::NotCellularMode: return LangString_HOTSPOT_ERR_NOT_4G;
        case HotspotResult::CellularOff: return LangString_HOTSPOT_ERR_CELL_OFF;
        case HotspotResult::NoUplink: return LangString_HOTSPOT_ERR_NO_UPLINK;
        case HotspotResult::Busy: return LangString_HOTSPOT_ERR_BUSY;
        case HotspotResult::StartFailed: return LangString_HOTSPOT_ERR_START;
        case HotspotResult::NatFailed: return LangString_HOTSPOT_ERR_NAT;
        case HotspotResult::InvalidSsid: return LangString_HOTSPOT_ERR_SSID;
        case HotspotResult::InvalidPassword: return LangString_HOTSPOT_ERR_PASSWORD;
        case HotspotResult::SaveFailed: return LangString_COMMON_SAVE_FAILED;
    }
    return nullptr;
}

void HotspotUiToggle() {
    const bool enable = !HotspotIsActive();
    const char* error = HotspotUiErrorText(HotspotSetEnabled(enable));
    if (error) {
        ScreenShowToast(error);
    }
}
