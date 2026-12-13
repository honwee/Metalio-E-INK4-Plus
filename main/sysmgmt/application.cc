#include <new>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <ssid_manager.h>
#include "infra/tasks/task_create.h"
#include "ui/common/widgets/weather_view.h"
#include "ui/application_ui.h"
#include "application.h"
#include "assets/lang_config.h"
#include "assets/lang_screen.h"
#include "boards/common/board/board.h"
#include "sysmgmt/storage/user_config.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "boards/common/storage/sd_log_writer.h"
#include "business/vowifi/vowifi_service.h"
#include "business/muse/muse_service.h"
#include "business/telephony/phone_call.h"
#include "business/telephony/sms_service.h"
#include "business/esim/esim_service.h"
#include "business/network/hotspot_service.h"
#include "config.h"
#include "sdkconfig.h"
#include "business/weather/weather_cache.h"
#include "sysmgmt/audio/audio_runtime.h"
#include "infra/diagnostics/firmware_memory.h"
#include "infra/platform/system_info.h"
#include "infra/network/time/ntp_server.h"
#include "sysmgmt/time/network_time.h"
#include "sysmgmt/system_control.h"
#include "sysmgmt/system_state.h"
#include "sysmgmt/tasks/task_executor.h"
#include "sysmgmt/update/firmware_update.h"
#include "ui/common/drawing/display.h"
#include "ui/common/drawing/font/fontpack_lvgl.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "business/reader/book_reader_prefs.h"
#include "business/reader/book_tap_zones.h"
#include "ui/common/widgets/screen_common.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "sysmgmt/system_notice.h"

static constexpr const char* TAG = "Application";
static constexpr EventBits_t kClock = 1;

bool Application::InitializeRuntime() {
    event_group_ = xEventGroupCreate();
    if (event_group_ == nullptr) {
        ESP_LOGE(TAG, "operation=start stage=event_group result=no_memory");
        return false;
    }
    const esp_timer_create_args_t args = {
        .callback =
            [](void* context) {
                auto* app = static_cast<Application*>(context);
                xEventGroupSetBits(app->event_group_, kClock);
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "system_tick",
        .skip_unhandled_events = true,
    };
    const auto result = esp_timer_create(&args, &clock_timer_handle_);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "operation=start stage=clock_create code=%d", static_cast<int>(result));
        vEventGroupDelete(event_group_);
        event_group_ = nullptr;
        return false;
    }
    // 重启/升级前没有需要收尾的会话；音频由 SystemControl / FirmwareUpdate 自行停止
    SystemControlInitialize([] {});
    FirmwareUpdate::GetInstance().Initialize([] { return false; }, nullptr);
    return true;
}

bool Application::StartDispatcher() {
    if (FirmwareCreateTask([](void* context) { static_cast<Application*>(context)->MainEventLoop(); }, "main_event_loop", 3072,
                    this, 3, &dispatcher_, tskNO_AFFINITY, 0) != pdPASS) {
        ESP_LOGE(TAG, "operation=start stage=dispatcher result=no_memory");
        return false;
    }
    const auto result = esp_timer_start_periodic(clock_timer_handle_, 1000000);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "operation=start stage=clock_start code=%d", static_cast<int>(result));
        vTaskDelete(dispatcher_);
        dispatcher_ = nullptr;
        return false;
    }
    return true;
}

void Application::FinishStartup(bool completed) {
    SystemState::GetInstance().SetStartupBusy(false);
    if (!completed) {
        SystemState::GetInstance().FailStartup();
    }
}

void Application::MainEventLoop() {
    for (;;) {
        const auto bits = xEventGroupWaitBits(event_group_, kClock, pdTRUE, pdFALSE, portMAX_DELAY);
        if (bits & kClock) {
            DispatchClockTick();
        }
        AudioRuntime::GetInstance().RetryPendingReleases();
        SystemControlPoll();
    }
}

void Application::BootStandbyCheckpoint() {
    SystemState::GetInstance().SetStartupBusy(true);
    if (StandbyPresentation::IsActive() || SystemState::GetInstance().Phase() == SystemPhase::Updating ||
        SystemState::GetInstance().Phase() == SystemPhase::Restarting) {
        SystemState::GetInstance().SetStartupBusy(false);
        ESP_LOGI(TAG, "boot paused for standby (SD/network initialization deferred)");
        while (StandbyPresentation::IsActive() || SystemState::GetInstance().Phase() == SystemPhase::Updating ||
               SystemState::GetInstance().Phase() == SystemPhase::Restarting) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        SystemState::GetInstance().SetStartupBusy(true);
    }
}

bool Application::Start() try {
    UiInitializeApplications();
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) {
        ESP_LOGE(TAG, "operation=start result=already_started");
        return false;
    }
    struct StartupGuard {
        Application& owner;
        bool completed = false;
        ~StartupGuard() {
            owner.FinishStartup(completed);
        }
    } startup{*this};
    if (!InitializeRuntime()) {
        return false;
    }
    BootStandbyCheckpoint();
    BoardConfigurePreferences([] {
        UserConfigInitialize();
        LangInitFromNvs();
        NtpServer::GetInstance().Initialize();
        UiLoadApplicationPreferences();
    });
    auto& board = Board::GetInstance();
    // SD 运行日志使用公共存储路径，默认开启。
    // 挂载且开启时，Flash coredump 导出成功后擦除原槽。
    SdLogWriter_Start();
    // The 470 SD logger exports crashes on its existing internal-stack worker.

    SystemState::GetInstance().PublishDevice(kDeviceStateStarting);
    // 在本地启动阶段检测摄像头，不依赖联网或云端初始化。
    board.GetCamera();

    /* Setup the display */
    auto display = board.GetDisplay();
    if (display == nullptr) {
        ESP_LOGE(TAG, "operation=start stage=display result=unavailable");
        return false;
    }

    // 在内部 DRAM 栈初始化字库映射并预热系统界面字体角色。
    fontpack_lv_ensure_ready();
    UiFont();

    ESP_LOGI(TAG, "%s", SystemInfo::GetUserAgent().c_str());

    if (!StartDispatcher()) {
        display->SetStatus(LangString_ERROR);
        return false;
    }
    FirmwareUpdate::GetInstance().PrepareBoot();
    BootStandbyCheckpoint();
    FirmwareUpdate::GetInstance().TrySdCard();
    BootStandbyCheckpoint();

#if BOARD_HAS_CELLULAR_VOICE && !CONFIG_PRODUCT_GLOBAL
    // 须在模组启动前注册，首次联网即可接收来电
    PhoneCallInit();
    // 短信：注册 +CMTI 等通知并启动短信任务，模组就绪后自行下发 CNMI 并收积压
    SmsServiceInit();
    // VoWiFi 远程 SIM 执行器：常驻任务，4G 联网且 SD 上有 vowifi.txt 时才连接中继
    VowifiServiceInit();
#endif
    // eSIM：上次切换配置后待确认联网时，启动回滚守护
    EsimServiceInit();
    // 个人热点：读取网络名、密码与自动关闭设置（主任务内部 RAM 栈读 NVS）
    HotspotServiceInit();
    /* 有已存 WiFi：等保网时长；失败不 SoftAP。无 SSID 跳过联网，到设置→网络机上配网 */
    board.StartNetwork();
    BootStandbyCheckpoint();
    // Wi-Fi 已启动（握手的随机数需要射频）：起 Muse 会话任务，未配对时它只是空等
    MuseServiceStart();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);

    BootStandbyCheckpoint();

    // 校时：服务内部判断开关与联网状态，失败由系统节拍每 10 秒重试
    TimeServiceSyncNetwork();
    BootStandbyCheckpoint();

    AudioRuntime::GetInstance().StopIfUnused();

    SystemState::GetInstance().PublishDevice(kDeviceStateIdle);
    UiRestoreIdleStatus();
    // Core readiness must not wait for optional weather HTTP requests.
    SystemState::GetInstance().MarkReady();
    ESP_LOGI(TAG, "Boot core ready");
    FirmwareMemoryCheckpoint("boot-complete");

    ESP_LOGI(TAG, "Boot background warmup begin");
    BootStandbyCheckpoint();
    // 天气：每天开机拉一次，写入 NVS；当天后续走缓存
    WeatherEnsureCached();
    WeatherView_Refresh();
    ESP_LOGI(TAG, "Boot background warmup complete");
    startup.completed = true;
    return true;
} catch (const std::bad_alloc&) {
    ESP_LOGE(TAG, "operation=start result=no_memory");
    return false;
}

void Application::DispatchClockTick() {
    const int tick = clock_ticks_.fetch_add(1) + 1;
    if (!status_work_queued_.exchange(true)) {
        if (!ScreenLvAsync(
                [](void* context) {
                    auto* app = static_cast<Application*>(context);
                    static bool sd_error_notified = false;
                    if (!sd_error_notified && SdCardManager::GetInstance().HasIoError() && !StandbyPresentation::IsActive()) {
                        ScreenShowToast(LangString_STORAGE_IO_ERROR);
                        sd_error_notified = true;
                    }
                    if (auto* display = Board::GetInstance().GetDisplay()) {
                        display->UpdateStatusBar();
                    }
                    app->status_work_queued_.store(false, std::memory_order_release);
                },
                this, false)) {
            status_work_queued_.store(false);
        }
    }
    if (SystemState::GetInstance().IsReady() && tick % 30 == 0 && !StandbyPresentation::IsActive() &&
        !storage_retry_queued_.exchange(true)) {
        if (!TaskExecutor::Schedule(
                [this]() {
                    struct Completion {
                        std::atomic<bool>& queued;
                        ~Completion() {
                            queued.store(false, std::memory_order_release);
                        }
                    } completion{storage_retry_queued_};
                    SsidManager::GetInstance().RetryStorage();
                    UserConfigRetry();
                },
                TaskDomain::Storage)) {
            storage_retry_queued_.store(false);
        }
    }
    // 定期触发补校与失败重试，校时服务统一判断开关、网络及重试间隔。
    if (SystemState::GetInstance().IsReady() && tick % 10 == 0 && !StandbyPresentation::IsActive()) {
        TimeServiceSyncNetwork();
    }
    // 天气（Open-Meteo）：每分钟问一次，缓存一小时内新鲜或没联网时不发请求
    if (SystemState::GetInstance().IsReady() && tick % 60 == 30 && !StandbyPresentation::IsActive()) {
        WeatherView_RequestEnsure();
    }
    if (SystemState::GetInstance().Phase() == SystemPhase::Running && !StandbyPresentation::IsActive()) {
        UiTryStartBootReadingSync();
    }
}
