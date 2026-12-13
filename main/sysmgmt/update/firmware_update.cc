#include <cerrno>
#include <utility>
#include <new>
#include <sys/stat.h>
#include <unistd.h>
#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "firmware_update.h"
#include "assets/lang_config.h"
#include "assets/lang_screen.h"
#include "boards/common/board/board.h"
#include "boards/common/input/input.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "sysmgmt/audio/audio_runtime.h"
#include "infra/ota/firmware_image.h"
#include "infra/ota/firmware_ignore.h"
#include "infra/storage/sd_paths.h"
#include "sysmgmt/system_control.h"
#include "sysmgmt/system_state.h"
#include "sysmgmt/tasks/task_executor.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "ui/common/drawing/display.h"
#include "sysmgmt/update/update_presentation.h"
#include "sysmgmt/power/standby_presentation.h"
#include "sysmgmt/system_notice.h"

static constexpr const char* TAG = "FirmwareUpdate";

struct FirmwareCheckOccupancy {
    std::atomic<bool>& checking;  // 查询所有者的占用状态
    ~FirmwareCheckOccupancy() {
        checking.store(false, std::memory_order_release);
    }
};

FirmwareUpdate& FirmwareUpdate::GetInstance() {
    static FirmwareUpdate instance;
    return instance;
}

void FirmwareUpdate::Initialize(bool (*prepare_update)(), void (*resume_conversation)()) {
    prepare_update_ = prepare_update;
    resume_conversation_ = resume_conversation;
}

FirmwareCheckResult FirmwareUpdate::QueryVersion(const std::function<bool()>& still_needed) try {
    FirmwareCheckResult result;
    result.current = esp_app_get_description()->version;
    if (busy_.load(std::memory_order_acquire) || StandbyPresentation::IsActive() ||
        SystemState::GetInstance().Phase() == SystemPhase::Restarting || (still_needed && !still_needed())) {
        result.status = FirmwareCheckStatus::Deferred;
        return result;
    }
    // 自编固件没有在线升级服务（原官方云的设备配置接口已移除）：一律视为已是最新。
    // SD 卡升级（TrySdCard）与指定地址升级（RequestFromUrl/RequestManual）不受影响。
    result.status = FirmwareCheckStatus::Current;
    return result;
} catch (const std::bad_alloc&) {
    ESP_LOGE(TAG, "operation=query_firmware result=no_memory");
    return {};
}

bool FirmwareUpdate::RequestVersionCheck(std::function<bool()> still_needed,
                                         std::function<void(FirmwareCheckResult)> completed) try {
    bool idle = false;
    if (!completed || !checking_.compare_exchange_strong(idle, true)) {
        return false;
    }
    if (!TaskExecutor::Schedule(
            [this, still_needed = std::move(still_needed), completed = std::move(completed)]() {
                FirmwareCheckOccupancy occupancy{checking_};
                auto result = QueryVersion(still_needed);
                completed(std::move(result));
            },
            TaskDomain::Network)) {
        checking_.store(false, std::memory_order_release);
        return false;
    }
    return true;
} catch (const std::bad_alloc&) {
    checking_.store(false, std::memory_order_release);
    ESP_LOGE(TAG, "operation=request_firmware_check result=no_memory");
    return false;
}

void FirmwareUpdate::FinishUpgrade() {
    if (SystemState::GetInstance().Phase() == SystemPhase::Updating) {
        SystemState::GetInstance().EndUpdate();
    }
    const bool resume = restore_conversation_;
    restore_conversation_ = false;
    busy_.store(false, std::memory_order_release);
    if (resume && resume_conversation_) {
        resume_conversation_();
    }
}

bool FirmwareUpdate::RequestManual(const std::string& url) {
    return RequestFromUrl(url, esp_app_get_description()->version, LangString_OTA_MANUAL);
}

bool FirmwareUpdate::RequestFromUrl(const std::string& url, const std::string& current, const std::string& next) try {
    bool idle = false;
    if (url.empty() || prepare_update_ == nullptr || SystemState::GetInstance().Phase() == SystemPhase::Restarting ||
        !busy_.compare_exchange_strong(idle, true)) {
        return false;
    }
    if (!TaskExecutor::Schedule([this, url, current, next] { UpgradeFromUrl(url, current, next); })) {
        busy_.store(false, std::memory_order_release);
        return false;
    }
    return true;
} catch (const std::bad_alloc&) {
    busy_.store(false, std::memory_order_release);
    ESP_LOGE(TAG, "operation=request_upgrade result=no_memory");
    return false;
}

bool FirmwareUpdate::TrySdCard() try {
    if (!SdCardManager::GetInstance().IsMounted()) {
        return false;
    }

    struct stat st{};
    if (stat(SD_PATH_OTA_FIRMWARE, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        return false;
    }

    ESP_LOGI(TAG, "SD firmware found: %s (%ld bytes)", SD_PATH_OTA_FIRMWARE, static_cast<long>(st.st_size));

    bool idle = false;
    if (prepare_update_ == nullptr || !busy_.compare_exchange_strong(idle, true)) {
        return false;
    }
    struct Completion {
        FirmwareUpdate& owner;
        ~Completion() {
            owner.FinishUpgrade();
        }
    } completion{*this};
    const esp_app_desc_t* app_desc = esp_app_get_description();
    const std::string current_version = (app_desc != nullptr && app_desc->version[0] != '\0') ? app_desc->version : "—";

    // Sd 模式：立刻升级 / 取消；文案仅「SD卡发现新固件 + 当前版本」
    const auto choice = OtaConfirmDialog::ShowBlocking(current_version.c_str(), "", OtaConfirmDialog::Mode::Sd);
    if (choice != OtaConfirmDialog::Choice::Upgrade) {
        ESP_LOGI(TAG, "SD firmware upgrade cancelled; keep %s for next boot", SD_PATH_OTA_FIRMWARE);
        return false;
    }

    PowerNeedHold download(PowerNeed::OtaDownload);
    if (!PrepareExecution()) {
        return false;
    }

    InputSamplingPause touch_pause;
    // 进度页不传最新版本（空串隐藏「最新版本」行）
    if (!OtaUpgradeScreen::Show(current_version.c_str(), "")) {
        ESP_LOGW(TAG, "SD OTA upgrade UI show incomplete; continuing with keys locked");
    }
    OtaUpgradeScreen::SetProgress(0);
    UiShowSystemAlert(LangString_OTA_UPGRADE, LangString_UPGRADING, "download");
    vTaskDelay(pdMS_TO_TICKS(800));

    AudioRuntime::GetInstance().StopIfRunning();
    vTaskDelay(pdMS_TO_TICKS(500));

    FirmwareImage image;
    const bool ok = image.StartUpgradeFromFile(
        SD_PATH_OTA_FIRMWARE, [](int progress, size_t /*speed*/) { OtaUpgradeScreen::SetProgress(progress); });

    auto remove_sd_fw = []() {
        if (unlink(SD_PATH_OTA_FIRMWARE) != 0) {
            ESP_LOGW(TAG, "failed to remove %s: errno=%d", SD_PATH_OTA_FIRMWARE, errno);
        } else {
            ESP_LOGI(TAG, "removed %s", SD_PATH_OTA_FIRMWARE);
        }
    };

    if (!ok) {
        ESP_LOGE(TAG, "SD firmware upgrade failed");
        OtaUpgradeScreen::SetHint(LangString_UPGRADE_FAILED);
        vTaskDelay(pdMS_TO_TICKS(3000));
        OtaUpgradeScreen::Dismiss();
        return false;
    }

    FirmwareIgnoreClear();
    ESP_LOGI(TAG, "SD firmware upgrade successful, rebooting...");
    OtaUpgradeScreen::SetProgress(100);
    OtaUpgradeScreen::SetHint(LangString_OTA_SUCCESS_REBOOT);
    vTaskDelay(pdMS_TO_TICKS(1200));
    remove_sd_fw();
    restore_conversation_ = false;
    SystemRequestReboot();
    return true;
} catch (const std::bad_alloc&) {
    OtaUpgradeScreen::Dismiss();
    ESP_LOGE(TAG, "operation=sd_upgrade result=no_memory");
    return false;
}

bool FirmwareUpdate::UpgradeFromUrl(const std::string& url, const std::string& current_version,
                                    const std::string& new_version) try {
    struct Completion {
        FirmwareUpdate& owner;
        ~Completion() {
            owner.FinishUpgrade();
        }
    } completion{*this};
    std::string cur = current_version.empty() ? "—" : current_version;
    std::string next = new_version.empty() ? "—" : new_version;

    // Close audio channel if it's open
    PowerNeedHold download(PowerNeed::OtaDownload);
    if (!PrepareExecution()) {
        return false;
    }

    InputSamplingPause touch_pause;
    // 全屏升级页：锁键 + 版本/进度；须在非 LVGL 线程调用
    if (!OtaUpgradeScreen::Show(cur.c_str(), next.c_str())) {
        ESP_LOGW(TAG, "OTA upgrade UI show incomplete; continuing with keys locked");
    }
    OtaUpgradeScreen::SetProgress(0);

    // 顶栏文案 + 提示音；进度改由全屏页展示（墨水屏 SetChatMessage 在非百问页无效）
    UiShowSystemAlert(LangString_OTA_UPGRADE, LangString_UPGRADING, "download");
    vTaskDelay(pdMS_TO_TICKS(800));  // 给墨水首帧局刷时间

    AudioRuntime::GetInstance().StopIfRunning();
    vTaskDelay(pdMS_TO_TICKS(500));

    if (!Board::GetInstance().EnsureNetworkReady()) {
        ESP_LOGE(TAG, "Firmware upgrade aborted: network not ready");
        OtaUpgradeScreen::Dismiss();
        UiShowSystemAlert(LangString_ERROR, LangString_UPGRADE_FAILED, "circle_xmark");
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    }

    FirmwareImage image;
    bool upgrade_success =
        image.StartUpgradeFromUrl(url, [](int progress, size_t /*speed*/) { OtaUpgradeScreen::SetProgress(progress); });

    if (!upgrade_success) {
        ESP_LOGE(TAG, "Firmware upgrade failed, continuing operation...");
        OtaUpgradeScreen::Dismiss();
        UiShowSystemAlert(LangString_ERROR, LangString_UPGRADE_FAILED, "circle_xmark");
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    }

    FirmwareIgnoreClear();
    ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
    OtaUpgradeScreen::SetProgress(100);
    OtaUpgradeScreen::SetHint(LangString_OTA_SUCCESS_REBOOT);
    vTaskDelay(pdMS_TO_TICKS(1200));  // 让 100% 有机会上屏
    // 成功路径直接重启，无需 Dismiss（复位后自然清空）
    restore_conversation_ = false;
    SystemRequestReboot();
    return true;
} catch (const std::bad_alloc&) {
    OtaUpgradeScreen::Dismiss();
    ESP_LOGE(TAG, "operation=url_upgrade result=no_memory");
    return false;
}

void FirmwareUpdate::PrepareBoot() {
    FirmwareImage::MarkCurrentVersionValid();
}

bool FirmwareUpdate::PrepareExecution() {
    restore_conversation_ = prepare_update_();
    auto& audio = AudioRuntime::GetInstance();
    audio.StopIfRunning();
    const auto deadline = esp_timer_get_time() + 30000000;
    while (audio.HasWork()) {
        if (esp_timer_get_time() >= deadline) {
            ESP_LOGW(TAG, "operation=prepare_upgrade stage=audio result=busy");
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (!SystemState::GetInstance().BeginUpdate()) {
        ESP_LOGW(TAG, "operation=prepare_upgrade result=lifecycle_changed");
        return false;
    }
    return true;
}
