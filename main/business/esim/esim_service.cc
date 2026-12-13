#include "business/esim/esim_service.h"

#include <cstdio>
#include <mutex>
#include <new>
#include <optional>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "config.h"
#include "assets/lang_config.h"
#include "assets/lang_esim.h"
#include "assets/lang_screen.h"
#include "boards/common/board/dual_network_board.h"
#include "boards/common/board/nt26_board.h"
#include "business/network/network_settings.h"
#include "business/telephony/phone_call.h"
#include "infra/storage/settings.h"
#include "infra/tasks/task_create.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/system_control.h"
#include "sysmgmt/tasks/task_executor.h"

static constexpr const char* TAG = "Esim";
static constexpr const char* kNvsNamespace = "esim";

static std::mutex s_mutex;
static std::weak_ptr<EsimRequest> s_request;
static std::shared_ptr<const EsimSnapshot> s_snapshot;
static std::atomic<EsimGuardState> s_guard{EsimGuardState::Idle};
static std::atomic<int64_t> s_guard_deadline_us{0};
static std::atomic<bool> s_auto_rollback{false};
static std::atomic<void (*)()> s_rollback_listener{nullptr};

// ---------- 模组访问 ----------

static Nt26Board* SimBoard() {
    auto& board = Board::GetInstance();
    auto* dual = dynamic_cast<DualNetworkBoard*>(&board);
    return dynamic_cast<Nt26Board*>(dual ? &dual->GetCurrentBoard() : &board);
}

// 把 Nt26Board 的 AT 收集接口适配给 ES10 层；中间行（+CCHO/+CGLA）随应答一起收集
class Nt26AtPort : public esim::AtPort {
public:
    explicit Nt26AtPort(Nt26Board& board) : board_(board) {}
    bool Exec(const std::string& command, std::string& response, uint32_t timeout_ms) override {
        response.clear();
        last_ = board_.SendAtCommandCollectUntil(command, response, timeout_ms, "OK\r\n", true);
        if (last_ == ESP_ERR_INVALID_STATE) {
            modem_gone_ = true;
        }
        return last_ == ESP_OK;
    }
    bool modem_gone() const { return modem_gone_; }

private:
    Nt26Board& board_;
    esp_err_t last_ = ESP_OK;
    bool modem_gone_ = false;
};

static void SleepMs(uint32_t ms) {
    vTaskDelay(pdMS_TO_TICKS(ms));
}

static int ParseSimSlot(const std::string& response) {
    size_t pos = response.find("\"SimSlot\"");
    if (pos == std::string::npos || (pos = response.find(',', pos)) == std::string::npos) {
        return -1;
    }
    pos = response.find_first_not_of(" \t", pos + 1);
    if (pos == std::string::npos || (response[pos] != '0' && response[pos] != '1')) {
        return -1;
    }
    return response[pos] - '0';
}

// 事务开始前的共同检查（须已持有 NetworkModemSession）
static EsimFail CheckModem(Nt26Board* board, Nt26AtPort& port) {
    if (board == nullptr || NetworkSettingsCurrentType() != NetworkType::CELLULAR) {
        return EsimFail::NotCellular;
    }
    if (!board->IsUserEnabled()) {
        return EsimFail::CellularOff;
    }
#if BOARD_HAS_CELLULAR_VOICE
    if (PhoneCallGetSnapshot().phase != PhoneCallPhase::Idle) {
        return EsimFail::CallActive;
    }
#endif
    std::string response;
    if (!port.Exec("AT+ECSIMCFG?", response, 5000) && port.modem_gone()) {
        return EsimFail::ModemNotReady;
    }
    // 查询失败时退回设置页保存的卡槽快照
    const int slot = ParseSimSlot(response);
    if (slot == 1 || (slot < 0 && NetworkSettingsSimSlot() != 0)) {
        return EsimFail::InternalSlot;
    }
    return EsimFail::None;
}

// ---------- 回滚记录（本地 NVS，ICCID 不写日志） ----------

static bool SavePending(const std::string& previous, int aid_index) {
    Settings settings(kNvsNamespace, true);
    return settings.SetString("rb_prev", previous) && settings.SetInt("rb_aid", aid_index) &&
           settings.SetInt("rb_pend", 1) && settings.Commit();
}

static void ClearPending() {
    Settings settings(kNvsNamespace, true);
    settings.EraseKey("rb_pend");
    settings.EraseKey("rb_prev");
    settings.EraseKey("rb_aid");
    if (!settings.Commit()) {
        ESP_LOGW(TAG, "operation=guard stage=clear result=save_failed");
    }
}

// ---------- 各操作 ----------

static void SetSnapshot(std::shared_ptr<const EsimSnapshot> snapshot) {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_snapshot = std::move(snapshot);
}

static void RunProbe(EsimRequest& r, Nt26AtPort& port) {
    r.progress.store(EsimProgress::Reading, std::memory_order_release);
    esim::ScanResult scan = esim::Scan(port);
    r.cme = scan.last_cme;
    r.sw = scan.last_sw;
    if (port.modem_gone()) {
        r.fail = EsimFail::ModemNotReady;
    } else if (scan.fail == esim::ScanFail::NoSim) {
        r.fail = EsimFail::NoSim;
    } else if (scan.fail == esim::ScanFail::NotEuicc) {
        r.fail = EsimFail::NotEuicc;
    } else if (scan.fail == esim::ScanFail::ModemRejected) {
        r.fail = EsimFail::ModemRejected;
    }
    size_t aid_count = 0;
    const esim::IsdrAid* table = esim::IsdrAidTable(aid_count);
    for (const auto& d : scan.domains) {
        ESP_LOGI(TAG, "operation=probe aid=%s eid_len=%u profiles=%u profiles_error=%d notes=%d free_nvm=%u",
                 table[d.aid_index].name, static_cast<unsigned>(d.eid.size()), static_cast<unsigned>(d.profiles.size()),
                 d.profiles_error, d.notifications, static_cast<unsigned>(d.info.free_nvm));
    }
    ESP_LOGI(TAG, "operation=probe result=%s tried=%d domains=%u cme=%d sw=%04X", EsimFailCode(r.fail), scan.tried,
             static_cast<unsigned>(scan.domains.size()), scan.last_cme, scan.last_sw);
    if (r.fail != EsimFail::None) {
        return;
    }
    auto snapshot = std::make_shared<EsimSnapshot>();
    snapshot->domains = std::move(scan.domains);
    snapshot->estk_sku = std::move(scan.estk_sku);
    snapshot->estk_firmware = std::move(scan.estk_firmware);
    snapshot->tried = scan.tried;
    r.snapshot = snapshot;
    SetSnapshot(snapshot);
    r.ok = true;
}

// 启用（或回滚）：读列表核对 → 登记回滚 → EnableProfile(refresh=false) → 关通道 → CFUN 0/1 → 重启
static void RunEnable(EsimRequest& r, Nt26AtPort& port, bool rollback) {
    esim::Bytes target;
    if (!esim::IccidToBcd(r.iccid, target)) {
        r.fail = EsimFail::BadInput;
        return;
    }
    r.progress.store(EsimProgress::Reading, std::memory_order_release);
    esim::ApduChannel channel(port);
    if (!esim::OpenIsdr(channel, r.aid_index)) {
        r.fail = port.modem_gone() ? EsimFail::ModemNotReady : EsimFail::Channel;
        r.cme = channel.last_cme();
        return;
    }
    std::vector<esim::ProfileInfo> profiles;
    const int list_error = esim::ReadProfiles(channel, profiles);
    if (list_error != 0) {
        r.fail = list_error > 0 ? EsimFail::CardRefused : EsimFail::Channel;
        r.card_code = list_error;
        r.sw = channel.last_sw();
        return;
    }
    const esim::ProfileInfo* wanted = nullptr;
    std::string previous;
    for (const auto& p : profiles) {
        if (p.iccid == r.iccid) {
            wanted = &p;
        }
        if (p.state == esim::ProfileState::Enabled) {
            previous = p.iccid;
        }
    }
    if (wanted == nullptr) {
        r.fail = EsimFail::NotFound;
        return;
    }
    if (wanted->state == esim::ProfileState::Enabled) {
        r.fail = EsimFail::AlreadyEnabled;
        return;
    }
    bool guarded = false;
    if (rollback || previous.empty()) {
        ClearPending();
    } else if (SavePending(previous, r.aid_index)) {
        guarded = true;
    } else {
        r.fail = EsimFail::SaveFailed;
        return;
    }
    r.progress.store(EsimProgress::Enabling, std::memory_order_release);
    const int code = esim::EnableProfileWithRetry(channel, target, SleepMs, r.attempts);
    r.sw = channel.last_sw();
    channel.Close();
    vTaskDelay(pdMS_TO_TICKS(200));  // 给卡一点时间完成内部切换
    ESP_LOGI(TAG, "operation=%s stage=enable result=%s code=%d attempts=%d guarded=%d", rollback ? "rollback" : "enable",
             esim::Es10EnableResultName(code), code, r.attempts, int(guarded));
    if (code != 0) {
        r.card_code = code;
        r.fail = code < 0 ? EsimFail::Channel : EsimFail::CardRefused;
        if (code > 0 && guarded) {
            ClearPending();  // 卡明确拒绝，配置未变，无需回滚
        }
        // 传输失败时无法确定卡是否已切换：保留回滚记录，重启后若联网正常会自动清除
        return;
    }
    // 卡已切换：按切卡槽的路子让模组重新读卡，再重启整机，让短信/Muse/通话按新卡重新初始化
    r.progress.store(EsimProgress::Offline, std::memory_order_release);
    std::string response;
    const bool offline = port.Exec("AT+CFUN=0", response, 8000);
    vTaskDelay(pdMS_TO_TICKS(500));
    r.progress.store(EsimProgress::Online, std::memory_order_release);
    bool online = port.Exec("AT+CFUN=1", response, 15000);
    if (!online) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        online = port.Exec("AT+CFUN=1", response, 15000);
    }
    if (!offline || !online) {
        // 卡上的启用已生效，仍然重启，由开机流程重新拉起模组
        ESP_LOGW(TAG, "operation=enable stage=radio offline=%d online=%d", int(offline), int(online));
    }
    r.ok = true;
    r.reboot_at_us.store(esp_timer_get_time() + 3200000, std::memory_order_release);
    r.progress.store(EsimProgress::Restart, std::memory_order_release);
    vTaskDelay(pdMS_TO_TICKS(3200));
}

static void RunNickname(EsimRequest& r, Nt26AtPort& port) {
    esim::Bytes target;
    if (!esim::IccidToBcd(r.iccid, target) || r.nickname.size() > esim::kNicknameMaxBytes ||
        !esim::Utf8Valid(r.nickname)) {
        r.fail = EsimFail::BadInput;
        return;
    }
    r.progress.store(EsimProgress::Reading, std::memory_order_release);
    esim::ApduChannel channel(port);
    if (!esim::OpenIsdr(channel, r.aid_index)) {
        r.fail = port.modem_gone() ? EsimFail::ModemNotReady : EsimFail::Channel;
        r.cme = channel.last_cme();
        return;
    }
    const int code = esim::SetNickname(channel, target, r.nickname);
    r.sw = channel.last_sw();
    ESP_LOGI(TAG, "operation=nickname result=%d bytes=%u", code, static_cast<unsigned>(r.nickname.size()));
    if (code != 0) {
        r.card_code = code;
        r.fail = code < 0 ? EsimFail::Channel : code == 1 ? EsimFail::NotFound : EsimFail::CardRefused;
        return;
    }
    std::vector<esim::ProfileInfo> profiles;
    const int list_error = esim::ReadProfiles(channel, profiles);
    channel.Close();
    r.ok = true;
    std::shared_ptr<const EsimSnapshot> current = EsimLastSnapshot();
    if (list_error == 0 && current) {
        auto updated = std::make_shared<EsimSnapshot>(*current);
        for (auto& d : updated->domains) {
            if (d.aid_index == r.aid_index) {
                d.profiles = std::move(profiles);
                d.profiles_error = 0;
            }
        }
        r.snapshot = updated;
        SetSnapshot(updated);
    }
}

static void Execute(EsimRequest& r) {
    Nt26Board* board = SimBoard();
    if (board == nullptr) {
        r.fail = EsimFail::NotCellular;
        return;
    }
    // 短信等会话只短暂占用模组，等一会儿再放弃
    std::optional<NetworkModemSession> session;
    const int64_t deadline = esp_timer_get_time() + 5000000;
    while (true) {
        session.emplace();
        if (*session) {
            break;
        }
        session.reset();
        if (esp_timer_get_time() > deadline) {
            r.fail = EsimFail::Busy;
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    Nt26AtPort port(*board);
    r.fail = CheckModem(board, port);
    if (r.fail != EsimFail::None) {
        ESP_LOGW(TAG, "operation=check result=%s", EsimFailCode(r.fail));
        return;
    }
    switch (r.operation) {
        case EsimOperation::Probe:
            RunProbe(r, port);
            break;
        case EsimOperation::Enable:
            RunEnable(r, port, false);
            break;
        case EsimOperation::Rollback:
            RunEnable(r, port, true);
            break;
        case EsimOperation::Nickname:
            RunNickname(r, port);
            break;
    }
}

static EsimRequestPtr Submit(std::shared_ptr<EsimRequest> request) try {
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto current = s_request.lock();
    if (current && !current->completed.load(std::memory_order_acquire)) {
        return {};
    }
    if (!TaskExecutor::Schedule([request] {
        {
            PowerNeedHold hold(PowerNeed::StandbyInhibit);
            try {
                Execute(*request);
            } catch (const std::bad_alloc&) {
                request->ok = false;
                request->fail = EsimFail::NoMemory;
                ESP_LOGE(TAG, "operation=execute result=no_memory");
            }
        }
        const bool reboot = request->ok && (request->operation == EsimOperation::Enable ||
                                            request->operation == EsimOperation::Rollback);
        if (request->operation == EsimOperation::Rollback) {
            s_guard.store(request->ok ? EsimGuardState::Idle : EsimGuardState::Offered, std::memory_order_release);
        }
        request->completed.store(true, std::memory_order_release);
        if (reboot) {
            SystemRequestReboot();
        }
    }, TaskDomain::Network)) {
        return {};
    }
    s_request = request;
    return request;
} catch (const std::bad_alloc&) {
    ESP_LOGE(TAG, "operation=submit result=no_memory");
    return {};
}

EsimRequestPtr EsimSubmitProbe() try {
    auto r = std::make_shared<EsimRequest>();
    r->operation = EsimOperation::Probe;
    return Submit(r);
} catch (const std::bad_alloc&) {
    return {};
}

EsimRequestPtr EsimSubmitEnable(int aid_index, const std::string& iccid) try {
    auto r = std::make_shared<EsimRequest>();
    r->operation = EsimOperation::Enable;
    r->aid_index = aid_index;
    r->iccid = iccid;
    return Submit(r);
} catch (const std::bad_alloc&) {
    return {};
}

EsimRequestPtr EsimSubmitNickname(int aid_index, const std::string& iccid, const std::string& nickname) try {
    auto r = std::make_shared<EsimRequest>();
    r->operation = EsimOperation::Nickname;
    r->aid_index = aid_index;
    r->iccid = iccid;
    r->nickname = nickname;
    return Submit(r);
} catch (const std::bad_alloc&) {
    return {};
}

EsimRequestPtr EsimSubmitRollback() try {
    auto r = std::make_shared<EsimRequest>();
    r->operation = EsimOperation::Rollback;
    {
        Settings settings(kNvsNamespace);
        r->iccid = settings.GetString("rb_prev", "");
        r->aid_index = settings.GetInt("rb_aid", -1);
    }
    if (r->iccid.empty() || r->aid_index < 0) {
        r->fail = EsimFail::NoPrevious;
        r->completed.store(true);
        return r;
    }
    auto submitted = Submit(r);
    if (submitted) {
        s_guard.store(EsimGuardState::RollingBack, std::memory_order_release);
    }
    return submitted;
} catch (const std::bad_alloc&) {
    return {};
}

EsimRequestPtr EsimCurrent() {
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto r = s_request.lock();
    return r && !r->completed.load(std::memory_order_acquire) ? r : EsimRequestPtr{};
}

std::shared_ptr<const EsimSnapshot> EsimLastSnapshot() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_snapshot;
}

bool EsimSlotLooksReady() {
    return NetworkSettingsSupportsSim() && NetworkSettingsCurrentType() == NetworkType::CELLULAR &&
           NetworkCellularIsEnabled() && NetworkSettingsSimSlot() == 0;
}

const char* EsimFailText(EsimFail fail) {
    switch (fail) {
        case EsimFail::None: return "";
        case EsimFail::NotCellular: return LangString_ESIM_FAIL_NOT_CELLULAR;
        case EsimFail::CellularOff: return LangString_ESIM_FAIL_CELL_OFF;
        case EsimFail::InternalSlot: return LangString_ESIM_FAIL_INTERNAL;
        case EsimFail::ModemNotReady: return LangString_ESIM_FAIL_MODEM;
        case EsimFail::Busy: return LangString_ESIM_FAIL_BUSY;
        case EsimFail::CallActive: return LangString_ESIM_FAIL_CALL;
        case EsimFail::NoSim: return LangString_ESIM_FAIL_NO_SIM;
        case EsimFail::NotEuicc: return LangString_ESIM_FAIL_NOT_EUICC;
        case EsimFail::ModemRejected: return LangString_ESIM_FAIL_MODEM_REJECTED;
        case EsimFail::Channel: return LangString_ESIM_FAIL_CHANNEL;
        case EsimFail::NotFound: return LangString_ESIM_FAIL_NOT_FOUND;
        case EsimFail::AlreadyEnabled: return LangString_ESIM_FAIL_ALREADY;
        case EsimFail::CardRefused: return LangString_ESIM_FAIL_CHANNEL;
        case EsimFail::NoPrevious: return LangString_ESIM_FAIL_NO_PREVIOUS;
        case EsimFail::Radio: return LangString_ESIM_FAIL_RADIO;
        case EsimFail::SaveFailed: return LangString_COMMON_SAVE_FAILED;
        case EsimFail::BadInput: return LangString_ESIM_NICK_TOO_LONG;
        case EsimFail::NoMemory: return LangString_COMMON_MEMORY_RETRY;
    }
    return "";
}

const char* EsimFailCode(EsimFail fail) {
    switch (fail) {
        case EsimFail::None: return "ok";
        case EsimFail::NotCellular: return "not_cellular";
        case EsimFail::CellularOff: return "cellular_off";
        case EsimFail::InternalSlot: return "internal_slot";
        case EsimFail::ModemNotReady: return "modem_not_ready";
        case EsimFail::Busy: return "busy";
        case EsimFail::CallActive: return "call_active";
        case EsimFail::NoSim: return "no_sim";
        case EsimFail::NotEuicc: return "not_euicc";
        case EsimFail::ModemRejected: return "modem_rejected";
        case EsimFail::Channel: return "channel_failed";
        case EsimFail::NotFound: return "not_found";
        case EsimFail::AlreadyEnabled: return "already_enabled";
        case EsimFail::CardRefused: return "card_refused";
        case EsimFail::NoPrevious: return "no_previous";
        case EsimFail::Radio: return "radio_failed";
        case EsimFail::SaveFailed: return "save_failed";
        case EsimFail::BadInput: return "bad_input";
        case EsimFail::NoMemory: return "no_memory";
    }
    return "unknown";
}

std::string EsimRequestErrorText(const EsimRequest& request) {
    if (request.fail == EsimFail::CardRefused && request.card_code >= 0) {
        char text[160];
        std::snprintf(text, sizeof(text), LangString_ESIM_FAIL_CARD_FMT,
                      request.operation == EsimOperation::Nickname ? "set_nickname"
                                                                   : esim::Es10EnableResultName(request.card_code));
        return text;
    }
    return EsimFailText(request.fail);
}

// ---------- 回滚守护 ----------

EsimGuardState EsimGuardGetState() {
    return s_guard.load(std::memory_order_acquire);
}

int EsimGuardSecondsLeft() {
    if (s_guard.load(std::memory_order_acquire) != EsimGuardState::Watching) {
        return 0;
    }
    const int64_t left = s_guard_deadline_us.load() - esp_timer_get_time();
    return left > 0 ? static_cast<int>(left / 1000000) : 0;
}

void EsimGuardKeep() {
    s_guard.store(EsimGuardState::Idle, std::memory_order_release);
    if (!TaskExecutor::Schedule([] { ClearPending(); }, TaskDomain::Storage)) {
        ESP_LOGW(TAG, "operation=guard_keep stage=submit result=failed");
    }
}

bool EsimAutoRollbackEnabled() {
    return s_auto_rollback.load(std::memory_order_acquire);
}

void EsimSetAutoRollback(bool enabled) {
    s_auto_rollback.store(enabled, std::memory_order_release);
    if (!TaskExecutor::Schedule([enabled] {
        Settings settings(kNvsNamespace, true);
        if (!settings.SetInt("auto_rb", enabled ? 1 : 0) || !settings.Commit()) {
            ESP_LOGW(TAG, "operation=auto_rollback stage=save result=failed");
        }
    }, TaskDomain::Storage)) {
        ESP_LOGW(TAG, "operation=auto_rollback stage=submit result=failed");
    }
}

void EsimSetRollbackListener(void (*listener)()) {
    s_rollback_listener.store(listener, std::memory_order_release);
}

static void GuardTask(void*) {
    ESP_LOGI(TAG, "operation=guard stage=start timeout_s=%d auto=%d", kEsimGuardSeconds, int(EsimAutoRollbackEnabled()));
    while (s_guard.load(std::memory_order_acquire) == EsimGuardState::Watching) {
        auto* board = SimBoard();
        if (board == nullptr || NetworkSettingsCurrentType() != NetworkType::CELLULAR || !board->IsUserEnabled()) {
            // 用户换了网络模式或关了 4G：不再判断这次切换
            ESP_LOGI(TAG, "operation=guard result=cancelled");
            s_guard.store(EsimGuardState::Idle, std::memory_order_release);
            ClearPending();
            break;
        }
        if (Board::GetInstance().IsNetworkReady()) {
            ESP_LOGI(TAG, "operation=guard result=online");
            s_guard.store(EsimGuardState::Idle, std::memory_order_release);
            ClearPending();
            break;
        }
        if (esp_timer_get_time() >= s_guard_deadline_us.load()) {
            ESP_LOGW(TAG, "operation=guard result=timeout auto=%d", int(EsimAutoRollbackEnabled()));
            s_guard.store(EsimGuardState::Offered, std::memory_order_release);
            if (auto* listener = s_rollback_listener.load(std::memory_order_acquire)) {
                listener();
            }
            if (EsimAutoRollbackEnabled() && !EsimSubmitRollback()) {
                ESP_LOGW(TAG, "operation=guard stage=auto_rollback result=submit_failed");
            }
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    vTaskDelete(nullptr);
}

void EsimServiceInit() {
    bool pending = false;
    {
        Settings settings(kNvsNamespace);
        s_auto_rollback.store(settings.GetInt("auto_rb", 0) == 1, std::memory_order_release);
        pending = settings.GetInt("rb_pend", 0) == 1;
    }
    if (!pending || SimBoard() == nullptr) {
        return;
    }
    s_guard_deadline_us.store(esp_timer_get_time() + int64_t(kEsimGuardSeconds) * 1000000);
    s_guard.store(EsimGuardState::Watching, std::memory_order_release);
    if (FirmwareCreateTask(GuardTask, "esim_guard", 4096, nullptr, 2, nullptr, tskNO_AFFINITY, 0) != pdPASS) {
        // 守护起不来时退化为提示：让界面显示切回入口
        s_guard.store(EsimGuardState::Offered, std::memory_order_release);
        ESP_LOGW(TAG, "operation=guard stage=create result=failed");
    }
}
