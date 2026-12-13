#include "own_number.h"

#include <cstdio>
#include <mutex>
#include <new>
#include <optional>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_timer.h>
#include "boards/common/board/board.h"
#include "boards/common/board/dual_network_board.h"
#include "boards/common/board/nt26_board.h"
#include "business/network/network_settings.h"
#include "infra/storage/settings.h"
#include "sms_pdu.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/tasks/task_executor.h"

static constexpr const char* kNs = "telephony";          // 与来电铃声设置同一命名空间
static constexpr const char* kIccidKey = "own_iccid_h";  // 绑定的 ICCID 哈希（不存 ICCID 原文）
static constexpr const char* kNumberKey = "own_num";     // 手动填写的号码（已规范化）
static constexpr uint32_t kCnumTimeoutMs = 3000;
static constexpr int64_t kSessionWaitUs = 3 * 1000 * 1000;  // 等信号采样等短操作让出模组

static std::mutex s_mutex;  // 保护以下状态
static OwnNumberSnapshot s_snapshot;
static std::string s_iccid;       // 当前 ICCID，只在内存
static std::string s_sim_number;  // AT+CNUM 结果
static std::string s_manual;      // 与当前 ICCID 匹配的手动号码
static bool s_refreshing = false;

static Nt26Board* CellularBoard() {
    auto& board = Board::GetInstance();
    auto* dual = dynamic_cast<DualNetworkBoard*>(&board);
    return dynamic_cast<Nt26Board*>(dual ? &dual->GetCurrentBoard() : &board);
}

static std::string IccidHash(const std::string& iccid) {
    char buffer[12];
    std::snprintf(buffer, sizeof(buffer), "%08lx", static_cast<unsigned long>(sms::Fnv1a("own:" + iccid)));
    return buffer;
}

// 调用方持有 s_mutex
static void PublishLocked() {
    s_snapshot.sim_known = !s_iccid.empty();
    s_snapshot.country_code = sms::CountryCodeFromIccid(s_iccid);
    if (!s_sim_number.empty()) {
        s_snapshot.source = OwnNumberSource::Sim;
        std::string normalized;
        // 本国格式（07…）在国家码已知时换成国际格式，便于统一显示
        s_snapshot.number = s_sim_number[0] != '+' &&
                                    sms::NormalizeOwnNumber(s_sim_number, s_snapshot.country_code, normalized)
                                ? normalized
                                : s_sim_number;
    } else if (!s_manual.empty()) {
        s_snapshot.source = OwnNumberSource::Manual;
        s_snapshot.number = s_manual;
    } else {
        s_snapshot.source = OwnNumberSource::Unknown;
        s_snapshot.number.clear();
    }
    ++s_snapshot.sequence;
}

static void RefreshJob() {
    std::string iccid;
    std::string cnum;
    bool cnum_read = false;
    {
        PowerNeedHold awake(PowerNeed::StandbyInhibit);
        Nt26Board* nt26 = CellularBoard();
        if (nt26 != nullptr && nt26->IsUserEnabled()) {
            iccid = nt26->GetIccid();
            std::optional<NetworkModemSession> modem;
            const int64_t deadline = esp_timer_get_time() + kSessionWaitUs;
            while (true) {
                modem.emplace();
                if (*modem || esp_timer_get_time() >= deadline) {
                    break;
                }
                modem.reset();
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            if (*modem && nt26->IsModemReady()) {
                std::string resp;
                if (nt26->SendAtCommand("AT+CNUM", resp, kCnumTimeoutMs) == ESP_OK) {
                    cnum_read = true;
                    if (!sms::ParseCnum(resp, cnum)) {
                        cnum.clear();  // SIM 上没存 MSISDN
                    }
                }
            }
        }
    }
    std::string manual;
    if (!iccid.empty()) {
        Settings settings(kNs, false);
        if (settings.GetString(kIccidKey) == IccidHash(iccid)) {
            manual = settings.GetString(kNumberKey);
        }
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!iccid.empty() || s_iccid.empty()) {
        // 模组暂时不可用（ICCID 读不到）时保留上次结果
        if (iccid != s_iccid) {
            s_sim_number.clear();
        }
        s_iccid = iccid;
        if (cnum_read) {
            s_sim_number = cnum;
        }
        s_manual = manual;
    }
    s_snapshot.loading = false;
    s_refreshing = false;
    PublishLocked();
}

void OwnNumberRefresh() {
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_refreshing) {
            return;
        }
        s_refreshing = true;
        s_snapshot.loading = true;
        ++s_snapshot.sequence;
    }
    bool scheduled = false;
    try {
        scheduled = TaskExecutor::Schedule(RefreshJob, TaskDomain::Network);
    } catch (const std::bad_alloc&) {
        scheduled = false;
    }
    if (!scheduled) {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_refreshing = false;
        s_snapshot.loading = false;
        ++s_snapshot.sequence;
    }
}

OwnNumberSnapshot OwnNumberGet() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_snapshot;
}

OwnNumberSave OwnNumberSetManual(const std::string& input) try {
    std::string iccid;
    std::string country;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        iccid = s_iccid;
        country = s_snapshot.country_code;
    }
    if (iccid.empty()) {
        return OwnNumberSave::NoSim;
    }
    std::string normalized;
    bool has_content = false;
    for (char c : input) {
        if (c != ' ' && c != '\t') {
            has_content = true;
            break;
        }
    }
    if (has_content && !sms::NormalizeOwnNumber(input, country, normalized)) {
        return OwnNumberSave::Invalid;
    }
    const std::string hash = IccidHash(iccid);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_iccid == iccid) {
            s_manual = normalized;
            PublishLocked();
        }
    }
    // NVS 只能在内部 RAM 栈的存储任务里写
    if (!TaskExecutor::Schedule(
            [hash, normalized] {
                Settings settings(kNs, true);
                if (normalized.empty()) {
                    settings.SetString(kIccidKey, "");
                    settings.SetString(kNumberKey, "");
                } else {
                    settings.SetString(kIccidKey, hash);
                    settings.SetString(kNumberKey, normalized);
                }
                settings.Commit();
            },
            TaskDomain::Storage)) {
        return OwnNumberSave::Busy;
    }
    return OwnNumberSave::Queued;
} catch (const std::bad_alloc&) {
    return OwnNumberSave::Busy;
}
