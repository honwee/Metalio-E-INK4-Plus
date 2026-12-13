#include "business/muse/muse_pairing.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <new>
#include <string>
#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <wifi_station.h>
#include "sdkconfig.h"
#include "boards/common/board/board.h"
#include "business/muse/muse_service.h"
#include "business/muse/muse_store.h"
#include "business/remote/remote_service.h"
#include "infra/tasks/task_create.h"
#include "muse_pair.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/power_lifecycle.h"

static constexpr const char* kTag = "MusePairing";
static constexpr uint32_t kTaskStackBytes = 10 * 1024;       // 内部 RAM；P-256、AES-GCM 与 NVS 落盘都在这个栈上
static constexpr int64_t kSessionLimitUs = 10LL * 60 * 1000000;  // 没人来配对时最多广播 10 分钟
static constexpr int64_t kCompleteLingerUs = 1200 * 1000;    // auth_ok 交给协议栈后再等这么久才停蓝牙

static std::mutex s_mutex;  // 保护 s_snapshot
static MusePairSnapshot s_snapshot;
static std::atomic<bool> s_running{false};
static std::atomic<bool> s_cancel{false};
static std::atomic<void (*)()> s_pending_hook{nullptr};
static std::atomic<uint32_t> s_stack_free{0};

// 下面几项只在配对任务里读写
static std::string s_sdk_token;
static bool s_provisioned = false;
static bool s_unpaired_by_phone = false;
static bool s_disconnected_after_complete = false;
static int64_t s_complete_at_us = 0;

static void Update(void (*change)(MusePairSnapshot&, intptr_t), intptr_t argument = 0) {
    std::lock_guard<std::mutex> lock(s_mutex);
    const MusePairPhase phase = s_snapshot.phase;
    const MusePairError error = s_snapshot.error;
    change(s_snapshot, argument);
    s_snapshot.running = s_running.load();
    if (phase != s_snapshot.phase || error != s_snapshot.error) {
        ESP_LOGI(kTag, "phase=%s error=%s", MusePairPhaseName(s_snapshot.phase), MusePairErrorName(s_snapshot.error));
    }
    ++s_snapshot.sequence;
}

static void SetFinal(MusePairPhase phase, MusePairError error) {
    Update(
        [](MusePairSnapshot& s, intptr_t value) {
            s.phase = static_cast<MusePairPhase>(value & 0xff);
            s.error = static_cast<MusePairError>((value >> 8) & 0xff);
        },
        static_cast<intptr_t>(phase) | (static_cast<intptr_t>(error) << 8));
}

// ---- muse_pair 的宿主回调（配对任务里执行，期间不能调用 muse_pair_*） ---------------

static bool HostIsOnline(void*) {
    return Board::GetInstance().IsNetworkReady();
}

static size_t HostNetworkName(char* out, size_t capacity, void*) {
    std::string name;
    if (Board::GetInstance().GetNetworkStatus().kind == NetworkKind::Cellular) {
        name = "Cellular";
    } else {
        name = WifiStation::GetInstance().GetSsid();
    }
    if (name.empty() || name.size() > capacity) {
        return 0;  // 组件会改用 "Current connection"
    }
    std::memcpy(out, name.data(), name.size());
    return name.size();
}

static int HostCommit(const muse_pair_creds_t* creds, void*) try {
    MuseCredentials next;
    next.access_token.assign(creds->access_token, creds->access_len);
    next.refresh_token.assign(creds->refresh_token, creds->refresh_len);
    next.node_id = creds->node_id ? creds->node_id : "";
    next.preferred_vm_id = creds->preferred_vm_id ? creds->preferred_vm_id : "";
    next.api_url = creds->api_url_v2 ? creds->api_url_v2 : "";
    next.noise_host = creds->noise_host ? creds->noise_host : "";
    const std::time_t now = std::time(nullptr);
    next.access_token_saved_at = now >= 1700000000 ? static_cast<int64_t>(now) : 0;
    const bool saved = MuseStoreSave(next);
    // 这份副本里有 token：用完覆盖
    std::fill(next.access_token.begin(), next.access_token.end(), '\0');
    std::fill(next.refresh_token.begin(), next.refresh_token.end(), '\0');
    ESP_LOGI(kTag, "operation=commit result=%s access_bytes=%u refresh_bytes=%u custom_api=%d custom_noise=%d",
             saved ? "ok" : "failed", static_cast<unsigned>(creds->access_len),
             static_cast<unsigned>(creds->refresh_len), creds->api_url_v2 != nullptr, creds->noise_host != nullptr);
    return saved ? 0 : 1;
} catch (const std::bad_alloc&) {
    return 1;
}

static int HostErase(void*) {
    return MuseStoreClear() ? 0 : 1;
}

static bool HostIsSetUp(void*) {
    // 凭据读不出来（存储错误）时也按已配对处理：重新配对同样要在设备上确认
    const MuseStoreInfo info = MuseStoreGetInfo();
    return info.paired || info.read_failed || !info.loaded;
}

static const char* HostSdkToken(size_t* length, void*) {
    if (s_sdk_token.empty()) {
        *length = 0;
        return nullptr;
    }
    *length = s_sdk_token.size();
    return s_sdk_token.data();
}

static MusePairError FromFail(muse_pair_fail_t reason) {
    switch (reason) {
        case MUSE_PAIR_FAIL_DISMISSED:
            return MusePairError::Dismissed;
        case MUSE_PAIR_FAIL_TIMEOUT:
            return MusePairError::Timeout;
        case MUSE_PAIR_FAIL_STORAGE:
            return MusePairError::Storage;
        case MUSE_PAIR_FAIL_OFFLINE:
            return MusePairError::Offline;
        case MUSE_PAIR_FAIL_NONE:
        default:
            return MusePairError::None;
    }
}

// 事件回调：在组件的锁外触发，仍在配对任务里。
static void OnPairEvent(muse_pair_event_t event, muse_pair_fail_t reason, void*) {
    switch (event) {
        case MUSE_PAIR_EV_CONNECTED:
            // 新一次尝试开始：清掉上一次的失败原因
            Update([](MusePairSnapshot& s, intptr_t) { s.error = MusePairError::None; });
            break;
        case MUSE_PAIR_EV_DISCONNECTED:
            if (s_complete_at_us != 0) {
                s_disconnected_after_complete = true;
            }
            break;
        case MUSE_PAIR_EV_CONFIRM_REQUEST:
            if (auto* hook = s_pending_hook.load()) {
                hook();
            }
            break;
        case MUSE_PAIR_EV_NO_SDK_TOKEN:
            Update([](MusePairSnapshot& s, intptr_t) { s.no_sdk_token_seen = true; });
            break;
        case MUSE_PAIR_EV_PROVISIONED:
            s_provisioned = true;
            break;
        case MUSE_PAIR_EV_COMPLETE:
            s_complete_at_us = esp_timer_get_time();
            break;
        case MUSE_PAIR_EV_FAILED:
            Update([](MusePairSnapshot& s, intptr_t value) { s.error = static_cast<MusePairError>(value); },
                   static_cast<intptr_t>(FromFail(reason)));
            break;
        case MUSE_PAIR_EV_UNPAIRED:
            s_unpaired_by_phone = true;
            break;
        case MUSE_PAIR_EV_CONFIRMED:
        case MUSE_PAIR_EV_SESSION_ENDED:
        default:
            break;
    }
}

static MusePairPhase FromState(muse_pair_state_t state) {
    switch (state) {
        case MUSE_PAIR_STATE_ADVERTISING:
            return MusePairPhase::Advertising;
        case MUSE_PAIR_STATE_CONNECTED:
            return MusePairPhase::Connected;
        case MUSE_PAIR_STATE_PAIRING:
            return MusePairPhase::Handshaking;
        case MUSE_PAIR_STATE_AWAIT_CONFIRM:
            return MusePairPhase::AwaitConfirm;
        case MUSE_PAIR_STATE_CONFIRMED:
        case MUSE_PAIR_STATE_PROVISIONED:
            return MusePairPhase::Confirmed;
        case MUSE_PAIR_STATE_STOPPED:
        case MUSE_PAIR_STATE_STARTING:
        default:
            return MusePairPhase::Preparing;
    }
}

// 把组件的状态同步到快照（只在变化时递增序号）。
static void SyncStatus() {
    muse_pair_status_t status{};
    muse_pair_get_status(&status);
    const MusePairPhase phase = FromState(status.state);
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_snapshot.phase == phase && std::strcmp(s_snapshot.device_name, status.device_name) == 0 &&
        std::strcmp(s_snapshot.node_id, status.node_id) == 0) {
        return;
    }
    if (s_snapshot.phase != phase) {
        ESP_LOGI(kTag, "phase=%s", MusePairPhaseName(phase));
    }
    s_snapshot.phase = phase;
    std::snprintf(s_snapshot.device_name, sizeof(s_snapshot.device_name), "%s", status.device_name);
    std::snprintf(s_snapshot.node_id, sizeof(s_snapshot.node_id), "%s", status.node_id);
    ++s_snapshot.sequence;
}

static void Finish(MusePairPhase phase, MusePairError error) {
    s_stack_free.store(static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)));
    s_sdk_token.assign(s_sdk_token.size(), '\0');
    s_sdk_token.clear();
    {
        // 终态与「任务已结束」一起发布：之后新的 MusePairBegin() 才能接手快照
        std::lock_guard<std::mutex> lock(s_mutex);
        s_snapshot.phase = phase;
        s_snapshot.error = error;
        s_snapshot.running = false;
        ++s_snapshot.sequence;
        s_running.store(false);
    }
    ESP_LOGI(kTag, "operation=finish phase=%s error=%s stack_free=%u", MusePairPhaseName(phase),
             MusePairErrorName(error), static_cast<unsigned>(s_stack_free.load()));
}

static void PairTask(void*) {
    s_provisioned = false;
    s_unpaired_by_phone = false;
    s_disconnected_after_complete = false;
    s_complete_at_us = 0;
    MusePairPhase final_phase = MusePairPhase::Idle;
    MusePairError final_error = MusePairError::None;
    {
        // 配对期间不因无操作进待机，并保持联网；离开作用域（蓝牙已释放）后归还
        PowerNeedHold awake(PowerNeed::StandbyInhibit);
        PowerNeedHold network(PowerNeed::ForegroundNetwork);

        // 缺 SDK token 时不进入配对：先让用户把文件放好
        const bool sd_ok = MuseStoreRefreshSdConfig();
        s_sdk_token = MuseStoreGetSdConfig().sdk_token;
        const bool have_token = !s_sdk_token.empty();
        if (!have_token) {
            final_phase = sd_ok ? MusePairPhase::MissingSdkToken : MusePairPhase::Failed;
            final_error = sd_ok ? MusePairError::None : MusePairError::SdCard;
        }
        {
            // 确保凭据快照已从 NVS 读入（is_set_up 回调只读快照）
            MuseCredentials unused;
            MuseStoreLoad(unused);
            std::fill(unused.access_token.begin(), unused.access_token.end(), '\0');
            std::fill(unused.refresh_token.begin(), unused.refresh_token.end(), '\0');
        }

        muse_pair_config_t config = {};
        config.addr_source = MUSE_PAIR_ADDR_WIFI_STA;
        config.firmware_version = esp_app_get_description()->version;
        config.device_name = nullptr;  // MuseGadget-XXXXXX
        config.name_style = MUSE_PAIR_NAME_HYPHEN;
        config.adv_mode = MUSE_PAIR_ADV_WIFI_DEVICE;
        config.host = {HostIsOnline, HostNetworkName, HostCommit, HostErase, HostIsSetUp, HostSdkToken, nullptr};
        config.on_event = OnPairEvent;
        const bool skip = !have_token || s_cancel.load();  // 缺 token 或已被取消：不启动蓝牙
        // NimBLE 同时只能有一个使用者：先让「Mac 遥控器」断开并释放协议栈（它没开时立即返回），
        // 配对结束后再恢复（见下方 RemoteServiceResumeAfterMuse）
        const bool ble_free = skip || RemoteServiceSuspendForMuse(5000);
        const muse_pair_err_t started =
            skip ? MUSE_PAIR_ERR_BUSY : !ble_free ? MUSE_PAIR_ERR_BLE : muse_pair_start(&config);
        if (started != MUSE_PAIR_OK) {
            if (!skip) {
                RemoteServiceResumeAfterMuse();
                ESP_LOGE(kTag, "operation=start result=%d", static_cast<int>(started));
                final_phase = MusePairPhase::Failed;
                final_error = started == MUSE_PAIR_ERR_NO_MEM ? MusePairError::NoMemory : MusePairError::Bluetooth;
            }
        } else {
            const int64_t started_at = esp_timer_get_time();
            for (;;) {
                const uint32_t wait_ms = muse_pair_poll();
                SyncStatus();
                const int64_t now = esp_timer_get_time();
                if (s_complete_at_us != 0 &&
                    (s_disconnected_after_complete || now - s_complete_at_us >= kCompleteLingerUs)) {
                    break;
                }
                if (s_cancel.load()) {
                    muse_pair_dismiss();  // 正在等确认时让手机立刻收到结果
                    muse_pair_poll();
                    break;
                }
                if (PowerLifecycleIsStandby()) {
                    final_phase = MusePairPhase::Failed;
                    final_error = MusePairError::Standby;
                    break;
                }
                if (!s_provisioned && now - started_at >= kSessionLimitUs) {
                    final_phase = MusePairPhase::Failed;
                    final_error = MusePairError::Timeout;
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(wait_ms >= 20 && wait_ms <= 100 ? wait_ms : 50));
            }
            // 协议栈没停下来时组件仍处于运行状态：隔一会儿再试，直到释放
            for (int attempt = 0; attempt < 10; ++attempt) {
                if (muse_pair_stop() == MUSE_PAIR_OK || muse_pair_get_state() == MUSE_PAIR_STATE_STOPPED) {
                    break;
                }
                ESP_LOGW(kTag, "operation=stop result=retry attempt=%d", attempt);
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            RemoteServiceResumeAfterMuse();
            if (s_provisioned) {
                final_phase = MusePairPhase::Succeeded;
                final_error = MusePairError::None;
            } else if (final_phase == MusePairPhase::Idle && !s_cancel.load()) {
                final_phase = MusePairPhase::Failed;
                final_error = MusePairGetSnapshot().error;
            }
        }
    }
    if (s_provisioned || s_unpaired_by_phone) {
        // 凭据换了：会话层停掉当前会话，重读凭据与地址后立即重连（含 muse_link_kick）
        MuseServiceReload();
    }
    Finish(final_phase, final_error);
    vTaskDelete(nullptr);
}

bool MusePairBegin() {
    if (s_running.exchange(true)) {
        return true;
    }
    s_cancel.store(false);
    Update([](MusePairSnapshot& s, intptr_t) {
        const uint32_t sequence = s.sequence;
        s = {};
        s.sequence = sequence;
        s.phase = MusePairPhase::Preparing;
    });
    if (FirmwareCreateTask(PairTask, "muse_pair", kTaskStackBytes, nullptr, tskIDLE_PRIORITY + 4, nullptr,
                           tskNO_AFFINITY, 0) != pdPASS) {
        s_running.store(false);
        SetFinal(MusePairPhase::Failed, MusePairError::NoMemory);
        return false;
    }
    return true;
}

void MusePairCancel() {
    if (s_running.load()) {
        s_cancel.store(true);
    } else {
        // 已经结束：把终态收起来，下次进入配对页从头开始
        Update([](MusePairSnapshot& s, intptr_t) {
            s.phase = MusePairPhase::Idle;
            s.error = MusePairError::None;
        });
    }
}

bool MusePairConfirm() {
    return s_running.load() && muse_pair_confirm();
}

bool MusePairDismiss() {
    return s_running.load() && muse_pair_dismiss();
}

MusePairSnapshot MusePairGetSnapshot() {
    std::lock_guard<std::mutex> lock(s_mutex);
    MusePairSnapshot copy = s_snapshot;
    copy.running = s_running.load();
    copy.stack_free_bytes = s_stack_free.load();
    return copy;
}

bool MusePairIsActive() {
    return s_running.load();
}

void MusePairSetPendingHook(void (*hook)()) {
    s_pending_hook.store(hook);
}

#if CONFIG_MUSE_PAIR_BENCH
bool MusePairSimulatedPress() {
    return s_running.load() && muse_pair_simulated_press();
}
#endif

const char* MusePairPhaseName(MusePairPhase phase) {
    switch (phase) {
        case MusePairPhase::Idle:
            return "idle";
        case MusePairPhase::Preparing:
            return "preparing";
        case MusePairPhase::MissingSdkToken:
            return "missing_sdk_token";
        case MusePairPhase::Advertising:
            return "advertising";
        case MusePairPhase::Connected:
            return "connected";
        case MusePairPhase::Handshaking:
            return "handshaking";
        case MusePairPhase::AwaitConfirm:
            return "await_confirm";
        case MusePairPhase::Confirmed:
            return "confirmed";
        case MusePairPhase::Succeeded:
            return "succeeded";
        case MusePairPhase::Failed:
            return "failed";
    }
    return "?";
}

const char* MusePairErrorName(MusePairError error) {
    switch (error) {
        case MusePairError::None:
            return "none";
        case MusePairError::Dismissed:
            return "dismissed";
        case MusePairError::Timeout:
            return "timeout";
        case MusePairError::Storage:
            return "storage";
        case MusePairError::Offline:
            return "offline";
        case MusePairError::Bluetooth:
            return "bluetooth";
        case MusePairError::SdCard:
            return "sd_card";
        case MusePairError::NoMemory:
            return "no_memory";
        case MusePairError::Standby:
            return "standby";
    }
    return "?";
}
