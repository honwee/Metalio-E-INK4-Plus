#include "sms_service.h"

#include <ctime>
#include <deque>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <vector>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "boards/common/board/board.h"
#include "boards/common/board/dual_network_board.h"
#include "boards/common/board/nt26_board.h"
#include "business/network/network_settings.h"
#include "infra/tasks/task_create.h"
#include "sms_pdu.h"
#include "sms_store.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/power_lifecycle.h"

static constexpr const char* kTag = "Sms";
static constexpr uint32_t kStackBytes = 10 * 1024;      // PSRAM 栈：cJSON 与 PDU 字符串
static constexpr uint32_t kAtMs = 5000;                 // 普通短信 AT 的应答超时
static constexpr uint32_t kListMs = 20000;              // CMGL 可能较长
static constexpr uint32_t kPromptMs = 5000;             // 等「>」
static constexpr uint32_t kSendFinalMs = 60000;         // 等短信中心回执
static constexpr uint32_t kSessionWaitMs = 3000;        // 收件时等待模组占用释放
static constexpr uint32_t kSendSessionWaitMs = 10000;   // 发送时等待模组占用释放
static constexpr int64_t kPollWithUrcUs = 10LL * 60 * 1000000;  // 有 +CMTI 上报时的兜底轮询间隔
static constexpr int64_t kPollFallbackUs = 60LL * 1000000;      // CNMI 全部失败时的轮询间隔
static constexpr size_t kMaxQueued = 32;
static constexpr const char* kListDone = "OK\r\n";

// CNMI 组合依次尝试：<mode>,<mt>,<bm>,<ds>,<bfr>；mt=1 表示新短信存储后上报 +CMTI
static const char* const kCnmiModes[] = {"AT+CNMI=2,1,0,0,0", "AT+CNMI=1,1,0,0,0", "AT+CNMI=2,1"};

namespace {
enum class RequestKind : uint8_t { Send, Open, Close, Delete, Poll };
}  // namespace

namespace {
struct Request {
    RequestKind kind;
    std::string key;
    std::string number;
    std::string text;
};
}  // namespace

namespace {
struct CmtiEvent {
    std::string mem;
    int index;
};
}  // namespace

static std::mutex s_mutex;  // 保护以下共享状态
static std::deque<Request> s_requests;
static std::deque<CmtiEvent> s_cmti;
static std::deque<std::string> s_cmt;
static TaskHandle_t s_task = nullptr;
static SmsServiceStatus s_status;
static SmsSendSnapshot s_send;
static void (*s_listener)(uint32_t) = nullptr;

// 以下仅工作任务访问
static uint32_t s_configured_epoch = UINT32_MAX;
static bool s_backlog_due = true;
static int64_t s_next_poll_us = 0;
static uint32_t s_new_count = 0;

static Nt26Board* CellularBoard() {
    auto& board = Board::GetInstance();
    auto* dual = dynamic_cast<DualNetworkBoard*>(&board);
    return dynamic_cast<Nt26Board*>(dual ? &dual->GetCurrentBoard() : &board);
}

static void Wake() {
    TaskHandle_t task = s_task;
    if (task != nullptr) {
        xTaskNotifyGive(task);
    }
}

static int64_t NowEpoch() {
    const std::time_t now = std::time(nullptr);
    return now > 1704067200 ? static_cast<int64_t>(now) : 0;  // 未对时视为未知
}

template <typename F>
static void UpdateStatus(F&& update) {
    std::lock_guard<std::mutex> lock(s_mutex);
    update(s_status);
}

// 日志只记命令种类与结果，命令与应答可能含号码
static esp_err_t RunAt(Nt26Board* nt26, const std::string& cmd, std::string& resp, uint32_t timeout_ms,
                       const char* done = kListDone) {
    resp.clear();
    esp_err_t err = nt26->SendAtCommandCollectUntil(cmd, resp, timeout_ms, done);
    if (err == ESP_OK && resp.find("ERROR") != std::string::npos) {
        err = ESP_FAIL;
    }
    if (err != ESP_OK) {
        const int cms = sms::ParseCmsError(resp);
        UpdateStatus([&](SmsServiceStatus& s) {
            s.last_at_error = err;
            if (cms >= 0) {
                s.last_cms_error = cms;
            }
        });
    }
    return err;
}

static bool AcquireSession(std::optional<NetworkModemSession>& session, uint32_t wait_ms) {
    const int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(wait_ms) * 1000;
    while (true) {
        session.emplace();
        if (*session) {
            return true;
        }
        session.reset();
        if (esp_timer_get_time() >= deadline) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void ParseCpms(const std::string& resp) {
    const size_t pos = resp.find("+CPMS:");
    if (pos == std::string::npos) {
        return;
    }
    char mem[8] = {};
    int used = -1;
    int total = -1;
    if (std::sscanf(resp.c_str() + pos, "+CPMS: \"%7[^\"]\",%d,%d", mem, &used, &total) >= 1) {
        UpdateStatus([&](SmsServiceStatus& s) {
            std::snprintf(s.mem, sizeof(s.mem), "%s", mem);
            s.mem_used = used;
            s.mem_total = total;
        });
    }
}

// 设置 PDU 模式与新短信上报；CNMI 全部失败时退回定时轮询
static bool Configure(Nt26Board* nt26) {
    std::optional<NetworkModemSession> session;
    if (!AcquireSession(session, kSessionWaitMs)) {
        return false;
    }
    std::string resp;
    if (RunAt(nt26, "AT+CMGF=0", resp, kAtMs) != ESP_OK) {
        ESP_LOGW(kTag, "operation=configure stage=cmgf result=failed");
        return false;
    }
    int service = -1;
    if (RunAt(nt26, "AT+CSMS?", resp, kAtMs) == ESP_OK) {
        const size_t pos = resp.find("+CSMS:");
        if (pos != std::string::npos) {
            std::sscanf(resp.c_str() + pos, "+CSMS: %d", &service);
        }
    }
    if (RunAt(nt26, "AT+CPMS?", resp, kAtMs) == ESP_OK) {
        ParseCpms(resp);
    }
    int mode = -1;
    for (size_t i = 0; i < sizeof(kCnmiModes) / sizeof(kCnmiModes[0]); ++i) {
        if (RunAt(nt26, kCnmiModes[i], resp, kAtMs) == ESP_OK) {
            mode = static_cast<int>(i);
            break;
        }
    }
    UpdateStatus([&](SmsServiceStatus& s) {
        s.configured = true;
        s.cnmi_mode = mode;
        s.csms_service = service;
    });
    ESP_LOGI(kTag, "operation=configure result=ok cnmi_mode=%d csms=%d", mode, service);
    return true;
}

namespace {
enum class StoreOutcome : uint8_t { Stored, Skip, Failed };
}  // namespace

static StoreOutcome StorePdu(const std::string& pdu) {
    sms::Deliver deliver;
    const uint32_t hash = sms::Fnv1a(pdu);
    const int64_t now = NowEpoch();
    SmsStoreResult result;
    if (sms::DecodePdu(pdu, deliver)) {
        if (deliver.type != sms::PduType::Deliver) {
            return StoreOutcome::Skip;  // 存储里的待发/已发短信与送达报告不处理，也不删除
        }
        result = SmsStoreAppendIncoming(deliver, hash, now);
    } else {
        result = SmsStoreAppendUndecodable(pdu, hash, now);
        if (result == SmsStoreResult::Added) {
            UpdateStatus([](SmsServiceStatus& s) { ++s.undecodable; });
        }
    }
    switch (result) {
        case SmsStoreResult::Added:
            ++s_new_count;
            UpdateStatus([](SmsServiceStatus& s) { ++s.stored; });
            return StoreOutcome::Stored;
        case SmsStoreResult::Duplicate:
            UpdateStatus([](SmsServiceStatus& s) { ++s.duplicates; });
            return StoreOutcome::Stored;
        case SmsStoreResult::Failed:
        default:
            UpdateStatus([](SmsServiceStatus& s) { ++s.store_failures; });
            return StoreOutcome::Failed;
    }
}

// 已确认落盘后才删除模组/SIM 上的副本
static void DeleteStored(Nt26Board* nt26, const std::vector<int>& indexes) {
    for (int index : indexes) {
        std::optional<NetworkModemSession> session;
        if (!AcquireSession(session, kSessionWaitMs)) {
            ESP_LOGW(kTag, "operation=delete result=modem_busy; retry on next poll");
            s_backlog_due = true;
            return;
        }
        std::string resp;
        if (RunAt(nt26, "AT+CMGD=" + std::to_string(index), resp, kAtMs) == ESP_OK) {
            UpdateStatus([](SmsServiceStatus& s) { ++s.deleted; });
        } else {
            ESP_LOGW(kTag, "operation=delete result=failed");
        }
    }
}

static bool SelectMemory(Nt26Board* nt26, const std::string& mem) {
    if (mem.empty()) {
        return true;
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (mem == s_status.mem) {
            return true;
        }
    }
    // +CMTI 指向的存储与当前读取存储不同：只切换读取/删除存储（mem1）
    std::string resp;
    if (RunAt(nt26, "AT+CPMS=\"" + mem + "\"", resp, kAtMs) != ESP_OK) {
        return false;
    }
    UpdateStatus([&](SmsServiceStatus& s) { std::snprintf(s.mem, sizeof(s.mem), "%s", mem.c_str()); });
    return true;
}

// 读取 +CMTI 指向的一条；返回 false 表示稍后重试
static bool IntakeIndex(Nt26Board* nt26, const CmtiEvent& event) {
    std::string pdu;
    {
        std::optional<NetworkModemSession> session;
        if (!AcquireSession(session, kSessionWaitMs)) {
            return false;
        }
        if (!SelectMemory(nt26, event.mem)) {
            return false;
        }
        std::string resp;
        const esp_err_t err = RunAt(nt26, "AT+CMGR=" + std::to_string(event.index), resp, kAtMs);
        sms::StoredPdu stored;
        if (err != ESP_OK || !sms::ParseCmgr(resp, stored)) {
            // 该位置为空（已被轮询收走）或读取失败：交给下一次 CMGL 兜底
            if (err != ESP_OK) {
                s_backlog_due = true;
            }
            return true;
        }
        pdu = std::move(stored.pdu);
    }
    const StoreOutcome outcome = StorePdu(pdu);
    if (outcome == StoreOutcome::Failed) {
        return false;
    }
    if (outcome == StoreOutcome::Stored) {
        DeleteStored(nt26, {event.index});
    }
    return true;
}

// CMGL=4 收取全部积压；落盘成功的逐条删除
static bool IntakeAll(Nt26Board* nt26) {
    std::vector<sms::StoredPdu> list;
    {
        std::optional<NetworkModemSession> session;
        if (!AcquireSession(session, kSessionWaitMs)) {
            return false;
        }
        std::string resp;
        if (RunAt(nt26, "AT+CPMS?", resp, kAtMs) == ESP_OK) {
            ParseCpms(resp);
        }
        if (RunAt(nt26, "AT+CMGL=4", resp, kListMs) != ESP_OK) {
            ESP_LOGW(kTag, "operation=list result=failed bytes=%u", static_cast<unsigned>(resp.size()));
            return false;
        }
        list = sms::ParseCmgl(resp);
    }
    UpdateStatus([](SmsServiceStatus& s) { ++s.polls; });
    std::vector<int> done;
    bool failed = false;
    for (const auto& item : list) {
        const StoreOutcome outcome = StorePdu(item.pdu);
        if (outcome == StoreOutcome::Stored) {
            done.push_back(item.index);
        } else if (outcome == StoreOutcome::Failed) {
            failed = true;
        }
    }
    if (!list.empty()) {
        ESP_LOGI(kTag, "operation=list count=%u stored=%u", static_cast<unsigned>(list.size()),
                 static_cast<unsigned>(done.size()));
    }
    DeleteStored(nt26, done);
    return !failed;
}

static void HandleCmt(Nt26Board* nt26, const std::string& pdu, int csms_service) {
    const StoreOutcome outcome = StorePdu(pdu);
    if (outcome == StoreOutcome::Failed) {
        ESP_LOGE(kTag, "operation=cmt stage=store result=failed");
    }
    // 直接上报的短信在 CSMS 第 2+ 阶段需要确认，否则网络会重发
    if (csms_service == 1) {
        std::optional<NetworkModemSession> session;
        if (AcquireSession(session, kSessionWaitMs)) {
            std::string resp;
            RunAt(nt26, "AT+CNMA", resp, kAtMs);
        }
    }
}

static void FinishSend(SmsSendEnd end, uint8_t sent, int cms) {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_send.running = false;
    s_send.end = end;
    s_send.parts_sent = sent;
    s_send.cms_error = cms;
    ++s_send.sequence;
    s_status.sent_parts += sent;
    if (end != SmsSendEnd::Sent) {
        ++s_status.send_failures;
        if (cms >= 0) {
            s_status.last_cms_error = cms;
        }
    }
}

static void DoSend(Nt26Board* nt26, const Request& request) {
    std::vector<sms::SubmitPdu> pdus;
    std::string normalized;
    const uint8_t ref = static_cast<uint8_t>(esp_random());
    if (!sms::NormalizeNumber(request.number, normalized) ||
        !sms::EncodeSubmit(normalized, request.text, ref, pdus)) {
        FinishSend(SmsSendEnd::Failed, 0, -1);
        return;
    }
    std::string key;
    uint32_t id = 0;
    const bool recorded = SmsStoreIndexLoaded() &&
                          SmsStoreAppendOutgoing(normalized, request.text, static_cast<uint8_t>(pdus.size()), NowEpoch(), key, id);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_send.thread_key = recorded ? key : SmsThreadKey(normalized);
        ++s_send.sequence;
    }
    SmsSendEnd end = SmsSendEnd::Sent;
    uint8_t sent = 0;
    int cms = -1;
    if (nt26 == nullptr || s_configured_epoch != nt26->ModemEpoch()) {
        end = SmsSendEnd::NotReady;
    } else {
        PowerNeedHold awake(PowerNeed::StandbyInhibit);
        for (const auto& pdu : pdus) {
            std::optional<NetworkModemSession> session;
            if (!AcquireSession(session, kSendSessionWaitMs)) {
                end = SmsSendEnd::ModemBusy;
                break;
            }
            std::string resp;
            const esp_err_t err = nt26->SendAtCommandWithPrompt("AT+CMGS=" + std::to_string(pdu.tpdu_length), pdu.hex,
                                                                resp, kPromptMs, kSendFinalMs);
            session.reset();
            if (err != ESP_OK) {
                cms = sms::ParseCmsError(resp);
                end = err == ESP_ERR_TIMEOUT ? SmsSendEnd::Timeout
                      : err == ESP_ERR_INVALID_STATE ? SmsSendEnd::NotReady
                                                     : SmsSendEnd::Failed;
                break;
            }
            ++sent;
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                s_send.parts_sent = sent;
                ++s_send.sequence;
            }
            vTaskDelay(pdMS_TO_TICKS(300));
        }
    }
    ESP_LOGI(kTag, "operation=send parts=%u sent=%u end=%d cms=%d text_chars=%u", static_cast<unsigned>(pdus.size()),
             static_cast<unsigned>(sent), static_cast<int>(end), cms, static_cast<unsigned>(sms::Utf8Length(request.text)));
    if (recorded) {
        SmsStoreUpdateOutgoing(key, id, end == SmsSendEnd::Sent ? SmsSendState::Sent : SmsSendState::Failed, sent, cms);
    }
    FinishSend(end, sent, cms);
}

static void HandleLocalRequest(const Request& request) {
    switch (request.kind) {
        case RequestKind::Open:
            if (SmsStoreOpenThread(request.key)) {
                SmsStoreMarkRead(request.key);
            }
            break;
        case RequestKind::Close:
            SmsStoreCloseThread();
            break;
        case RequestKind::Delete:
            SmsStoreDeleteThread(request.key);
            break;
        case RequestKind::Poll:
            s_backlog_due = true;
            break;
        case RequestKind::Send:
            break;
    }
}

static void Worker(void*) {
    uint32_t wait_ms = 2000;
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
        wait_ms = 30000;
        // 待机保持信号：待机期间 SD 已停放、主机大多在浅睡，不读短信也不发 AT（免得反复唤醒模组与主机）；
        // +CMTI 留在队列里，短信留在模组/SIM 上，退出待机后几秒内照常收取、落盘并提示
        if (PowerLifecycleIsStandby() && PowerPolicy::GetInstance().StandbyKeepsCellular()) {
            wait_ms = 3000;
            continue;
        }
        try {
            const bool index_ready = SmsStoreIndexLoaded() || SmsStoreLoadIndex();
            if (!index_ready) {
                wait_ms = 5000;
            }
            // 先处理只涉及本地存储的请求，发送请求留到模组检查之后
            std::optional<Request> send;
            while (true) {
                Request request;
                {
                    std::lock_guard<std::mutex> lock(s_mutex);
                    if (s_requests.empty()) {
                        break;
                    }
                    request = std::move(s_requests.front());
                    s_requests.pop_front();
                }
                if (request.kind == RequestKind::Send) {
                    send = std::move(request);
                } else if (index_ready) {
                    HandleLocalRequest(request);
                }
            }

            Nt26Board* nt26 = CellularBoard();
            if (nt26 == nullptr || !nt26->IsModemReady()) {
                UpdateStatus([](SmsServiceStatus& s) { s.configured = false; });
                if (send) {
                    FinishSend(SmsSendEnd::NotReady, 0, -1);
                }
                wait_ms = 5000;
                continue;
            }
            const uint32_t epoch = nt26->ModemEpoch();
            if (s_configured_epoch != epoch) {
                UpdateStatus([](SmsServiceStatus& s) { s.configured = false; });
                if (Configure(nt26)) {
                    s_configured_epoch = epoch;
                    s_backlog_due = true;
                } else {
                    wait_ms = 10000;
                }
            }
            if (send) {
                DoSend(nt26, *send);
            }
            if (!index_ready || s_configured_epoch != epoch) {
                continue;  // 不能落盘时不收件，短信留在模组/SIM 上
            }
            int csms_service = -1;
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                csms_service = s_status.csms_service;
            }
            while (true) {
                std::string pdu;
                {
                    std::lock_guard<std::mutex> lock(s_mutex);
                    if (s_cmt.empty()) {
                        break;
                    }
                    pdu = std::move(s_cmt.front());
                    s_cmt.pop_front();
                }
                HandleCmt(nt26, pdu, csms_service);
            }
            while (true) {
                CmtiEvent event;
                {
                    std::lock_guard<std::mutex> lock(s_mutex);
                    if (s_cmti.empty()) {
                        break;
                    }
                    event = s_cmti.front();
                }
                PowerNeedHold awake(PowerNeed::StandbyInhibit);
                if (!IntakeIndex(nt26, event)) {
                    wait_ms = 5000;  // 模组忙或 SD 写入失败：保留事件稍后重试
                    break;
                }
                std::lock_guard<std::mutex> lock(s_mutex);
                if (!s_cmti.empty()) {
                    s_cmti.pop_front();
                }
            }
            const int64_t now = esp_timer_get_time();
            if (s_backlog_due || now >= s_next_poll_us) {
                PowerNeedHold awake(PowerNeed::StandbyInhibit);
                if (IntakeAll(nt26)) {
                    s_backlog_due = false;
                    int mode = -1;
                    {
                        std::lock_guard<std::mutex> lock(s_mutex);
                        mode = s_status.cnmi_mode;
                    }
                    s_next_poll_us = now + (mode < 0 ? kPollFallbackUs : kPollWithUrcUs);
                } else {
                    wait_ms = 10000;
                }
            }
            if (s_new_count > 0) {
                const uint32_t count = s_new_count;
                s_new_count = 0;
                void (*listener)(uint32_t) = nullptr;
                {
                    std::lock_guard<std::mutex> lock(s_mutex);
                    listener = s_listener;
                }
                if (listener != nullptr) {
                    listener(count);
                }
            }
            const int64_t until_poll_ms = (s_next_poll_us - esp_timer_get_time()) / 1000;
            if (until_poll_ms > 0 && until_poll_ms < wait_ms) {
                wait_ms = static_cast<uint32_t>(until_poll_ms) + 10;
            }
        } catch (const std::bad_alloc&) {
            ESP_LOGE(kTag, "operation=worker result=no_memory");
            wait_ms = 10000;
        }
    }
}

// 在模组主任务中执行：只解析和入队，不发送 AT
static void OnSmsUrc(const std::string& urc) {
    try {
        std::string mem;
        int index = -1;
        if (urc.compare(0, 6, "+CMTI:") == 0) {
            const bool parsed = sms::ParseCmti(urc, mem, index);
            std::lock_guard<std::mutex> lock(s_mutex);
            ++s_status.urc_cmti;
            if (parsed && s_cmti.size() < kMaxQueued) {
                s_cmti.push_back({mem, index});
            } else {
                // 解析失败或队列满：交给 CMGL 兜底
                s_requests.push_back({RequestKind::Poll, {}, {}, {}});
            }
        } else if (urc.compare(0, 5, "+CMT:") == 0) {
            std::string pdu;
            const bool parsed = sms::ParseCmt(urc, pdu);
            std::lock_guard<std::mutex> lock(s_mutex);
            ++s_status.urc_cmt;
            if (parsed && s_cmt.size() < kMaxQueued) {
                s_cmt.push_back(std::move(pdu));
            }
        } else {
            std::lock_guard<std::mutex> lock(s_mutex);
            ++s_status.urc_cds;
            return;
        }
    } catch (const std::bad_alloc&) {
        return;
    }
    Wake();
}

void SmsServiceInit() {
    Nt26Board* nt26 = CellularBoard();
    if (nt26 == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_task != nullptr) {
            return;
        }
    }
    nt26->SetSmsUrcCallback(OnSmsUrc);
    TaskHandle_t handle = nullptr;
    if (FirmwareCreateTask(Worker, "sms", kStackBytes, nullptr, tskIDLE_PRIORITY + 3, &handle, tskNO_AFFINITY,
                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(kTag, "operation=start stage=create_task result=no_memory");
        return;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    s_task = handle;
    s_status.running = true;
}

SmsSendRequest SmsSend(const std::string& number, const std::string& text) try {
    std::string normalized;
    if (!sms::NormalizeNumber(number, normalized)) {
        return SmsSendRequest::InvalidNumber;
    }
    const sms::TextPlan plan = sms::PlanText(text);
    if (plan.parts == 0) {
        return SmsSendRequest::Empty;
    }
    if (plan.parts > sms::kMaxSubmitParts) {
        return SmsSendRequest::TooLong;
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_task == nullptr) {
            return SmsSendRequest::Unavailable;
        }
        if (s_send.running) {
            return SmsSendRequest::Busy;
        }
        s_send.running = true;
        s_send.parts = static_cast<uint8_t>(plan.parts);
        s_send.parts_sent = 0;
        s_send.end = SmsSendEnd::None;
        s_send.cms_error = -1;
        s_send.thread_key = SmsThreadKey(normalized);
        ++s_send.sequence;
        s_requests.push_back({RequestKind::Send, {}, normalized, text});
    }
    Wake();
    return SmsSendRequest::Queued;
} catch (const std::bad_alloc&) {
    return SmsSendRequest::Unavailable;
}

SmsSendSnapshot SmsGetSendSnapshot() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_send;
}

SmsServiceStatus SmsGetStatus() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_status;
}

static void PushRequest(RequestKind kind, const std::string& key) {
    try {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_requests.size() < kMaxQueued) {
            s_requests.push_back({kind, key, {}, {}});
        }
    } catch (const std::bad_alloc&) {
        return;
    }
    Wake();
}

void SmsRequestPoll() {
    PushRequest(RequestKind::Poll, {});
}

void SmsRequestOpenThread(const std::string& key) {
    PushRequest(RequestKind::Open, key);
}

void SmsRequestCloseThread() {
    PushRequest(RequestKind::Close, {});
}

void SmsRequestDeleteThread(const std::string& key) {
    PushRequest(RequestKind::Delete, key);
}

void SmsSetNewMessageListener(void (*listener)(uint32_t)) {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_listener = listener;
}
