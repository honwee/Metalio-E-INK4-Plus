#include <cstdio>
#include <lvgl.h>
#include <esp_log.h>
#include "sdkconfig.h"
#include "config.h"
#include "assets/lang_config.h"
#include "ui/common/drawing/adapter/lv_adapter_display.h"
#include "ui/apps/cloud/cloud_screen.h"
#include "ui/apps/settings/settings_screen.h"
#include "ui/apps/settings/esim/esim_screen.h"
#include "ui/application_ui.h"
#include "ui/common/runtime/display_ui.h"
#include "ui/common/runtime/dev_bridge.h"
#include "ui/common/widgets/touch_missing_screen.h"
#include "business/diagnostics/aging_test.h"
#include "business/haptics/haptic_preferences.h"
#include "business/reader/book_home_snapshot.h"
#include "business/reader/book_reader_prefs.h"
#include "business/reader/book_tap_zones.h"
#include "business/wallpaper/wallpaper_active.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/apps/settings/settings_test/settings_test_screens.h"
#include "boards/common/board/board.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/apps/book/book_nav.h"
#include "ui/apps/book/reader/book_reader_body.h"
#include "ui/apps/book/book_screen.h"
#include "ui/apps/settings/network/network_screen.h"
#include "ui/apps/standby/standby_screen.h"
#include "ui/apps/minutes/minutes_screen.h"
#include "ui/apps/muse/muse_screen.h"
#include "ui/apps/remote/remote_screen.h"
#include "ui/common/widgets/muse_desk.h"
#include "ui/apps/telephony/phone_screen.h"
#include "ui/apps/wallpaper/wallpaper_screen.h"
#include "ui/home/home_screen.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/binding_dispatch.h"
#include "ui/common/runtime/input/input_dispatch.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "sysmgmt/power/standby_presentation.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "business/telephony/phone_call.h"
#include "business/telephony/sms_service.h"
#include "assets/lang_sms.h"
#include "assets/lang_esim.h"
#include "assets/lang_remote.h"
#include "ui/common/widgets/screen_common.h"

static constexpr const char* TAG = "ApplicationUi";

struct UiApplicationEntry {
    UiAppId id; // 内置应用标识
    const char* icon_path; // 首页展示图标
    const char* const* name; // 语言资源槽，动态名称由查询入口处理
    lv_obj_t* (*create)(); // 创建应用首屏
};

static const UiApplicationEntry kApplications[] = {
    {UiAppId::Muse, "A:ic_app_home_muse.spng", &LangString_HOME_APP_MUSE, MuseScreen::Create},
    {UiAppId::Book, "A:ic_app_home_book.spng", &LangString_HOME_APP_BOOK, BookScreen::Create},
    {UiAppId::Wallpaper, "A:ic_app_home_wallpaper.spng", &LangString_HOME_APP_WALLPAPER, WallpaperScreen::Create},
    {UiAppId::Cloud, "A:ic_app_home_cloud.spng", &LangString_HOME_APP_CLOUD, CloudScreen::Create},
    {UiAppId::Settings, "A:ic_app_home_setting.spng", &LangString_HOME_APP_SETTINGS, SettingsScreen::Create},
    {UiAppId::Minutes, "A:ic_app_home_minutes.spng", &LangString_HOME_APP_MINUTES, MinutesScreen::Create},
    {UiAppId::Remote, "A:ic_app_home_remote.spng", &LangString_HOME_APP_REMOTE, RemoteScreen::Create},
    #if BOARD_HAS_CELLULAR_VOICE && !CONFIG_PRODUCT_GLOBAL
    {UiAppId::Phone, "A:ic_app_home_phone.spng", &LangString_HOME_APP_PHONE, PhoneScreen::Create},
    #endif
    {UiAppId::Esim, "A:ic_app_home_esim.spng", &LangString_HOME_APP_ESIM, EsimScreen::Create},
};
static bool s_cellular_hardware = false; // 首次建屏传入的硬件能力，运行期不变
static lv_obj_t* s_pending_origin = nullptr; // 请求来源，仅用于比较，不解引用
static UiAppId s_pending_app = UiAppId::None; // 等待待机硬件及唤醒首帧完成的应用请求

static const UiApplicationEntry* FindApplication(UiAppId id) {
    if ((id == UiAppId::Phone || id == UiAppId::Esim) && !s_cellular_hardware) {
        return nullptr;
    }
    for (const auto& entry : kApplications) {
        if (entry.id == id) {
            return &entry;
        }
    }
    return nullptr;
}

static void OpenNetworkSettings() {
    if (ScreenIsHome() && Board::GetInstance().GetNetworkStatus().kind == NetworkKind::Wifi &&
        !Board::GetInstance().IsNetworkReady()) {
        ScreenNavigateTo(NetworkScreen::Create);
    }
}

UiAppInfo UiGetAppInfo(UiAppId id) {
    const auto* entry = FindApplication(id);
    if (entry == nullptr) {
        return {};
    }
    return {entry->icon_path, *entry->name};
}

bool UiOpenApp(UiAppId id) {
    const auto* entry = FindApplication(id);
    if (entry == nullptr) {
        ESP_LOGW(TAG, "operation=open_app result=unknown id=%u", static_cast<unsigned>(id));
        return false;
    }
    if (StandbyPresentation::IsActive() || StandbyPresentation::IsResuming()) {
        s_pending_app = id;
        s_pending_origin = lv_screen_active();
        if (StandbyPresentation::IsActive()) {
            StandbyPresentation::RequestWake();
        }
        return true;
    }
    s_pending_app = UiAppId::None;
    if (UiInputNavigationBlocked()) {
        return false;
    }
    ScreenNavigateTo(entry->create);
    return true;
}

static void PollApplicationNavigation() {
    if (s_pending_app != UiAppId::None) {
        if (s_pending_origin != lv_screen_active()) {
            s_pending_app = UiAppId::None;
        } else if (!StandbyPresentation::IsActive() && !StandbyPresentation::IsResuming()) {
            UiOpenApp(s_pending_app);
        }
    }
}

static lv_obj_t* CreateStartupPage(bool touch_ready, bool defer_restore, bool cellular_hardware,
                                   DisplayUiScreenFactory& pending) {
    s_cellular_hardware = cellular_hardware;
    pending = nullptr;
    if (!touch_ready) {
        return TouchMissingScreen::Create();
    }
    if (AgingTestLoadBootState()) {
        if (defer_restore) {
            pending = SettingsTestAgingScreen::CreateBootResume;
            return lv_obj_create(nullptr);
        }
        return SettingsTestAgingScreen::CreateBootResume();
    }
    if (defer_restore && BookScreen::LoadBootResume()) {
        pending = BookScreen::CreateBootResume;
        return lv_obj_create(nullptr);
    }
    return HomeScreen::Create();
}

static void PrepareApplicationNavigation() {
    MuseScreen::PrepareLeave();
    ReleaseReaderForSystemHome();
}

#if BOARD_HAS_CELLULAR_VOICE && !CONFIG_PRODUCT_GLOBAL
// 在通话工作任务中调用：重置无操作计时并投递到 UI 线程打开电话页，电话页自行切到来电视图
static void OnIncomingCall() {
    PowerPolicy::GetInstance().NotifyUserActivity();
    const uint32_t call_id = PhoneCallGetSnapshot().call_id;
    if (!ScreenLvAsyncUrgent([](void* context) {
            const auto call = PhoneCallGetSnapshot();
            if (call.call_id != static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context)) ||
                !call.incoming || call.phase != PhoneCallPhase::Incoming) {
                return;
            }
            if (!PhoneScreen::IsActive() && !UiOpenApp(UiAppId::Phone)) {
                ESP_LOGW(TAG, "operation=incoming_call stage=open_app result=blocked");
            }
        }, reinterpret_cast<void*>(static_cast<uintptr_t>(call_id)))) {
        ESP_LOGW(TAG, "operation=incoming_call stage=schedule result=unavailable");
    }
}

// 在短信任务中调用：只投递到 UI 线程；待机时不提示也不唤醒，未读数留在短信分栏
static void OnNewSms(uint32_t count) {
    if (!ScreenLvAsync(
            [](void* context) {
                if (StandbyPresentation::IsActive()) {
                    return;
                }
                char text[96];
                std::snprintf(text, sizeof(text), LangString_SMS_NEW_TOAST_FMT,
                              static_cast<unsigned>(reinterpret_cast<uintptr_t>(context)));
                ScreenShowToast(text);
            },
            reinterpret_cast<void*>(static_cast<uintptr_t>(count)))) {
        ESP_LOGW(TAG, "operation=sms_toast stage=schedule result=unavailable");
    }
}
#endif

void UiInitializeApplications() {
    BookInstallMissingFontHint();
    DisplayUiConfigure({CreateStartupPage, BookScreen::PreparePowerOff, nullptr});
    ScreenConfigureNavigation({HomeScreen::Create, PrepareApplicationNavigation, StandbyPresentation::IsActive,
                               OpenNetworkSettings, PollApplicationNavigation});
#if BOARD_HAS_CELLULAR_VOICE && !CONFIG_PRODUCT_GLOBAL
    PhoneCallSetIncomingListener(OnIncomingCall);
    SmsSetNewMessageListener(OnNewSms);
#endif
    MuseScreen::InstallNotifications();
    MinutesScreen::InstallHooks();
    EsimUiInstallNotifications();
    // 待机桌搭简报：登记「新简报到达」钩子并在后台打开 SD 大字体、预热字形（SD 还没挂好时等简报读入后再做）
    MuseDeskPrepare();
    // AI 键（默认 BOOT）：任何页面打开 Muse；在 Muse 页面时把按下/抬起交给页面（按住说话的预留入口）
    BindingDispatchConfigureAi({MuseScreen::IsActive,
                                [] {
                                    HapticPulseIfEnabled();
                                    UiOpenApp(UiAppId::Muse);
                                },
                                MuseScreen::OnTalkKey});
    DevBridgeInit();
}


void UiLoadApplicationPreferences() {
    // 板级挂载与 JSON 导入已完成；须在显示和触摸线程创建前预读 Flash。
    HomeScreen::LoadCardStyle();
    UiFontRestore();
    BookReaderPrefsEnsureLoaded();
    BookTapZonesEnsureLoaded();
    HapticIsEnabled();
    Wallpaper_HydrateFromNvsNow();
    BookHomeSnapshotHydrateFromNvs();
}

void UiRollbackPowerOff() {
    if (StandbyPresentation::IsActive()) {
        StandbyPresentation::FinishWake();
    }
    if (auto* display = LVAdapterDisplay::Instance()) {
        display->CancelPowerOff();
    }
    ScreenLoadReplace(HomeScreen::Create());
}

void UiPrepareStandbyOverlay() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::PrepareOverlay);
    if (auto* display = LVAdapterDisplay::Instance()) {
        display->PrepareWallpaperOverlay();
    }
}

void UiPauseStandbyApplications() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::PauseApplications);
}

void UiPauseStandbyViews() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::PauseViews);
    if (auto* display = LVAdapterDisplay::Instance()) {
        display->PauseStandbyBackgroundWork();
    }
}

void UiResumeStandbyCalibration() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::ResumeCalibration);
}

void UiResumeStandbyApplications() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::ResumeApplications);
}

void UiResumeStandbyViews() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::ResumeViews);
    if (auto* display = LVAdapterDisplay::Instance()) {
        display->ResumeStandbyBackgroundWork();
    }
}

void UiPauseWallpaperDecode(bool paused) {
    UiPageLifecycle::NotifyPower(paused ? UiPagePowerEvent::PauseImages : UiPagePowerEvent::ResumeImages);
}

void UiFinishStandbyResume() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::FinishResume);
}

void UiStopTransferForStandby() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::StopTransfers);
}
