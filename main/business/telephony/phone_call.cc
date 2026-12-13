#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "boards/common/audio/audio_codec.h"
#include "boards/common/board/board.h"
#include "boards/common/board/dual_network_board.h"
#include "boards/common/board/nt26_board.h"
#include "business/network/network_settings.h"
#include "business/vowifi/vowifi_call.h"
#include "call_log.h"
#include "config.h"
#include "infra/storage/settings.h"
#include "infra/tasks/task_create.h"
#include "phone_call.h"
#include "phone_ringer.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/power_lifecycle.h"

static constexpr const char* kTag = "PhoneCall";
static constexpr int kSimSlotInternal = 1;          // 内置 SIM 的配置值，此卡槽不允许发起语音呼叫
static constexpr unsigned kStackBytes = 6144;       // 通话任务栈大小，单位为字节
static constexpr uint32_t kAtShortMs = 3000;        // SIM、IMS 和呼叫状态查询的应答超时，单位为毫秒
static constexpr uint32_t kDialTimeoutMs = 10000;   // 等待拨号或接听命令应答的超时，超时后继续查询呼叫状态
static constexpr uint32_t kHangupTimeoutMs = 5000;  // 等待挂断命令应答的超时，单位为毫秒
static constexpr uint32_t kPollIntervalMs = 1500;   // 呼叫状态轮询前的等待时间，挂断通知可提前唤醒，单位为毫秒
static constexpr int64_t kSetupTimeoutUs = 15 * 1000 * 1000;  // 进入呼叫监测后持续查不到呼叫的超时，单位为微秒
static constexpr int kMaxPollFailures = 3;                    // 连续通信失败达到此次数时判定网络丢失
static constexpr int64_t kRingTimeoutUs = 60 * 1000 * 1000;   // 来电无人接听的振铃上限，单位为微秒
static constexpr int64_t kIncomingSetupTimeoutUs = 6 * 1000 * 1000;  // 振铃通知后 CLCC 始终查不到来电的上限
static constexpr int64_t kRingCooldownUs = 3 * 1000 * 1000;   // 呼叫结束后忽略残留振铃通知的时长
static constexpr int64_t kModemSessionWaitUs = 3 * 1000 * 1000;  // 来电时等待模组占用释放的上限
// VoWiFi（声音经远程 SIM 中继走本机麦克风/扬声器，通话在服务器上）
static constexpr uint32_t kVowifiPollMs = 200;                     // 事件等待片，事件到达会提前唤醒
static constexpr int64_t kVowifiSetupTimeoutUs = 90LL * 1000 * 1000;   // 去电迟迟不接通的上限（网络通常更早结束）
static constexpr int64_t kVowifiAnswerTimeoutUs = 10LL * 1000 * 1000;  // 接听后等服务器接通的上限
static constexpr int64_t kVowifiLinkGraceUs = 12LL * 1000 * 1000;      // 通话中中继断开的宽限（服务器侧 10 s）
static constexpr int64_t kVowifiEndWaitUs = 3LL * 1000 * 1000;         // 本端挂断后等服务器确认的上限

// 3GPP 27.007 +CLCC <stat>
enum class PhoneClccState {
    None,      // 无语音呼叫
    Active,    // 已接通或保持
    Dialing,   // 正在拨号
    Alerting,  // 对端振铃
    Incoming,  // 来电振铃或呼叫等待
    Unknown,   // 其他语音呼叫状态
};

struct PhoneClccResult {
    PhoneClccState state = PhoneClccState::None;  // 多路呼叫时取优先级最高的状态
    char number[kPhoneNumberMaxChars + 1] = {};   // 来电号码，未上报时为空
};

struct PhoneAudioRoute {
    Board& board;  // 仅在通话工作任务内持有，早于通话电源占用释放

    ~PhoneAudioRoute() {
        const esp_err_t err = board.SetCellularVoiceRoute(false);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(kTag, "operation=restore_audio_route code=%d", int(err));
        }
    }
};

struct PhoneRingingSession {
    bool active = true; // 成功确认停止后，析构不再重复等待

    ~PhoneRingingSession() {
        if (active) {
            PhoneRingerStop();
        }
    }

    bool Stop() {
        active = !PhoneRingerStop();
        return !active;
    }
};

static std::mutex s_mutex;
static PhoneCallSnapshot s_snapshot;
static bool s_running = false;
static bool s_hangup_requested = false;
static int64_t s_last_end_us = 0;
static TaskHandle_t s_task = nullptr;
static void (*s_incoming_listener)() = nullptr;
static uint16_t s_vw_call = 0;  // 当前 VoWiFi 通话 ID（受 s_mutex 保护）

static void SetPhase(PhoneCallPhase phase) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_snapshot.phase == phase) {
        return;
    }
    s_snapshot.phase = phase;
    if (phase == PhoneCallPhase::Active && s_snapshot.active_since_us == 0) {
        s_snapshot.active_since_us = esp_timer_get_time();
    }
    ++s_snapshot.sequence;
}

static bool HangupRequested() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_hangup_requested;
}

static Nt26Board* CellularBoard() {
    auto& board = Board::GetInstance();
    auto* dual = dynamic_cast<DualNetworkBoard*>(&board);
    return dynamic_cast<Nt26Board*>(dual ? &dual->GetCurrentBoard() : &board);
}

static bool HasAtError(const std::string& resp) {
    return resp.find("ERROR") != std::string::npos && resp.find("OK") == std::string::npos;
}

static bool HasCallFailure(const std::string& resp) {
    return HasAtError(resp) || resp.find("NO CARRIER") != std::string::npos ||
           resp.find("NO ANSWER") != std::string::npos || resp.find("NO DIALTONE") != std::string::npos ||
           resp.find("BUSY") != std::string::npos;
}

// 日志仅记录结果和大小，AT 命令及应答可能包含号码或其他敏感信息。
static esp_err_t RunAt(Nt26Board* nt26, const std::string& cmd, std::string& resp, uint32_t timeout_ms) {
    resp.clear();
    const int64_t start_us = esp_timer_get_time();
    const esp_err_t err = nt26->SendAtCommandCollectUntil(cmd, resp, timeout_ms, "OK");
    ESP_LOGD(kTag, "operation=at code=%d elapsed_ms=%lld response_bytes=%u", int(err),
             static_cast<long long>((esp_timer_get_time() - start_us) / 1000), unsigned(resp.size()));
    return err;
}

static bool PhaseNeedsCallVolume(PhoneCallPhase phase) {
    return phase == PhoneCallPhase::Dialing || phase == PhoneCallPhase::Alerting ||
           phase == PhoneCallPhase::Active || phase == PhoneCallPhase::Answering;
}

// deviceType=3：本机仅免提扬声器通路；音量与系统 output_volume 同源（0–100）。
static esp_err_t ApplySpeakerVolume(Nt26Board* nt26, int volume, std::string& resp) {
    volume = std::clamp(volume, 0, 100);
    char cmd[24];
    std::snprintf(cmd, sizeof(cmd), "AT+CLVL=3,%d", volume);
    const esp_err_t err = RunAt(nt26, cmd, resp, kAtShortMs);
    if (err != ESP_OK || HasAtError(resp)) {
        ESP_LOGW(kTag, "operation=clvl volume=%d code=%d result=failed", volume, int(err));
        return err != ESP_OK ? err : ESP_FAIL;
    }
    ESP_LOGI(kTag, "operation=clvl volume=%d result=ok", volume);
    return ESP_OK;
}

static int CurrentOutputVolume() {
    if (auto* codec = Board::GetInstance().GetAudioCodec()) {
        return std::clamp(codec->output_volume(), 0, 100);
    }
    return 70;
}

static bool PrepareCallAudio(Nt26Board* nt26, const char* operation, std::string& resp, int& applied_volume) {
    const esp_err_t error = Board::GetInstance().SetCellularVoiceRoute(true);
    if (error != ESP_OK) {
        ESP_LOGE(kTag, "operation=%s stage=audio_route code=%d", operation, int(error));
        std::lock_guard<std::mutex> lock(s_mutex);
        s_snapshot.audio_route_error = error;
        return false;
    }
    const int volume = CurrentOutputVolume();
    applied_volume = ApplySpeakerVolume(nt26, volume, resp) == ESP_OK ? volume : -1;
    return true;
}

static void OnOutputVolumeChanged(int) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (PhaseNeedsCallVolume(s_snapshot.phase) && s_task != nullptr) {
        xTaskNotifyGive(s_task);
    }
}

// 从 +CLIP / +CLCC 行中取第一个引号内的号码，跨行或不合法时保持为空。
static void ExtractQuotedNumber(const char* line, char (&number)[kPhoneNumberMaxChars + 1]) {
    number[0] = '\0';
    const char* open = line;
    while (*open != '\0' && *open != '"' && *open != '\r' && *open != '\n') {
        ++open;
    }
    if (*open != '"') {
        return;
    }
    const char* close = std::strchr(open + 1, '"');
    if (close == nullptr) {
        return;
    }
    const size_t len = static_cast<size_t>(close - open - 1);
    if (len == 0 || len > kPhoneNumberMaxChars) {
        return;
    }
    char candidate[kPhoneNumberMaxChars + 1];
    std::memcpy(candidate, open + 1, len);
    candidate[len] = '\0';
    if (PhoneNumberValid(candidate)) {
        std::memcpy(number, candidate, len + 1);
    }
}

// 查询 IMS 注册状态；查询失败或无法解析时按未注册处理，不修改模组配置。
static bool QueryImsRegistration(Nt26Board* nt26, std::string& resp) {
    // +CIREG: <n>,<reg_info>；reg_info=1 表示 IMS 已注册
    int n = 0;
    int reg = 0;
    const esp_err_t err = RunAt(nt26, "AT+CIREG?", resp, kAtShortMs);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "operation=dial stage=ims code=%d result=unknown", int(err));
        return false;
    }
    const size_t pos = resp.find("+CIREG:");
    const bool registered =
        pos != std::string::npos && std::sscanf(resp.c_str() + pos, "+CIREG: %d,%d", &n, &reg) == 2 && reg == 1;
    ESP_LOGI(kTag, "operation=dial stage=ims registered=%d", registered ? 1 : 0);
    return registered;
}

static int ClccPriority(PhoneClccState state) {
    switch (state) {
        case PhoneClccState::Active:
            return 4;
        case PhoneClccState::Alerting:
            return 3;
        case PhoneClccState::Dialing:
            return 2;
        case PhoneClccState::Incoming:
            return 1;
        default:
            return 0;
    }
}

static PhoneClccResult ParseClcc(const std::string& resp) {
    PhoneClccResult result;
    bool found = false;
    for (size_t pos = resp.find("+CLCC:"); pos != std::string::npos; pos = resp.find("+CLCC:", pos + 1)) {
        int id = 0;
        int dir = 0;
        int stat = 0;
        int mode = 0;
        if (std::sscanf(resp.c_str() + pos, "+CLCC: %d,%d,%d,%d", &id, &dir, &stat, &mode) != 4 || mode != 0) {
            continue;
        }
        PhoneClccState state = PhoneClccState::Unknown;
        switch (stat) {
            case 0:
            case 1:
                state = PhoneClccState::Active;
                break;
            case 2:
                state = PhoneClccState::Dialing;
                break;
            case 3:
                state = PhoneClccState::Alerting;
                break;
            case 4:
            case 5:
                state = PhoneClccState::Incoming;
                if (result.number[0] == '\0') {
                    ExtractQuotedNumber(resp.c_str() + pos, result.number);
                }
                break;
            default:
                break;
        }
        if (!found || ClccPriority(state) > ClccPriority(result.state)) {
            result.state = state;
        }
        found = true;
    }
    return result;
}

static PhoneCallEnd CheckReady(Nt26Board* nt26, bool& ims_registered, std::string& resp) {
    if (NetworkSettingsCurrentType() != NetworkType::CELLULAR || nt26 == nullptr) {
        return PhoneCallEnd::NeedCellular;
    }
    if (!nt26->IsUserEnabled()) {
        return PhoneCallEnd::CellularOff;
    }
    if (Settings("network", false).GetInt("sim_slot", 0) == kSimSlotInternal) {
        return PhoneCallEnd::InternalSim;
    }
    const esp_err_t err = RunAt(nt26, "AT+CPIN?", resp, kAtShortMs);
    if (err != ESP_OK || resp.find("READY") == std::string::npos) {
        ESP_LOGW(kTag, "operation=dial stage=sim code=%d result=not_ready", int(err));
        return PhoneCallEnd::SimNotReady;
    }
    ims_registered = QueryImsRegistration(nt26, resp);
    return PhoneCallEnd::None;
}

static PhoneCallEnd Dial(Nt26Board* nt26, const char* number, std::string& resp) {
    // 末尾分号表示语音呼叫，缺省时模组按数据呼叫处理
    const std::string cmd = std::string("ATD") + number + ";";
    const esp_err_t err = RunAt(nt26, cmd, resp, kDialTimeoutMs);
    if (HasCallFailure(resp)) {
        ESP_LOGW(kTag, "operation=dial stage=atd result=rejected");
        return resp.find("BUSY") != std::string::npos ? PhoneCallEnd::Busy : PhoneCallEnd::DialFailed;
    }
    if (err == ESP_ERR_TIMEOUT) {
        // 部分模组接通后才回 OK；呼叫是否建立交给 CLCC 判断
        ESP_LOGI(kTag, "operation=dial stage=atd result=no_final_response; continue with CLCC");
        return PhoneCallEnd::None;
    }
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "operation=dial stage=atd code=%d result=failed", int(err));
        return PhoneCallEnd::DialFailed;
    }
    return PhoneCallEnd::None;
}

// 调用方持有 s_mutex，号码已校验或为空。
static void SetIncomingNumberLocked(const char* number) {
    if (s_snapshot.number[0] != '\0' || number[0] == '\0') {
        return;
    }
    std::memcpy(s_snapshot.number, number, std::strlen(number) + 1);
    ++s_snapshot.sequence;
}

// 振铃、拨号与接通共用状态轮询；振铃期间接听返回 None，由调用方切换音频。
static PhoneCallEnd MonitorCall(Nt26Board* nt26, std::string& resp, int applied_volume, bool ringing = false) {
    const int64_t dial_us = esp_timer_get_time();
    bool seen = false;
    bool clcc_supported = true;
    int failures = 0;
    int empty_polls = 0;
    PhoneClccState last_state = PhoneClccState::Unknown;
    esp_err_t last_error = ESP_OK;
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kPollIntervalMs));
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            if (s_hangup_requested) {
                return ringing ? PhoneCallEnd::Rejected : PhoneCallEnd::LocalHangup;
            }
            if (ringing && s_snapshot.phase == PhoneCallPhase::Answering) {
                return PhoneCallEnd::None;
            }
        }
        const int64_t elapsed_us = esp_timer_get_time() - dial_us;
        if (ringing && elapsed_us > kRingTimeoutUs) {
            ESP_LOGI(kTag, "operation=ring result=timeout");
            return PhoneCallEnd::Missed;
        }
        if (!ringing) {
            const int volume = CurrentOutputVolume();
            if (volume != applied_volume && ApplySpeakerVolume(nt26, volume, resp) == ESP_OK) {
                applied_volume = volume;
            }
        }
        if (!clcc_supported) {
            continue;
        }
        resp.clear();
        const esp_err_t err = nt26->SendAtCommandCollectUntil("AT+CLCC", resp, kAtShortMs, "OK");
        const PhoneClccResult clcc = ParseClcc(resp);
        const PhoneClccState state = clcc.state;
        if (state != last_state || err != last_error) {
            // 仅在状态或错误变化时记录，避免轮询重复输出。
            ESP_LOGD(kTag, "operation=monitor stage=clcc code=%d state=%d response_bytes=%u", int(err), int(state),
                     unsigned(resp.size()));
            last_state = state;
            last_error = err;
        }
        if (err != ESP_OK || HasAtError(resp)) {
            if (err == ESP_OK) {
                ESP_LOGW(kTag, "operation=monitor stage=clcc result=unsupported; remote hangup not detected");
                clcc_supported = false;
            } else if (++failures >= kMaxPollFailures) {
                ESP_LOGW(kTag, "operation=monitor stage=clcc code=%d failures=%d result=network_lost", int(err),
                         failures);
                return PhoneCallEnd::NetworkLost;
            }
            continue;
        }
        failures = 0;
        if (ringing) {
            std::lock_guard<std::mutex> lock(s_mutex);
            SetIncomingNumberLocked(clcc.number);
        }
        if (state != PhoneClccState::None) {
            empty_polls = 0;
        }
        if (ringing && state != PhoneClccState::None) {
            seen = true;
            continue;
        }
        switch (state) {
            case PhoneClccState::Active:
                seen = true;
                SetPhase(PhoneCallPhase::Active);
                break;
            case PhoneClccState::Alerting:
                seen = true;
                SetPhase(PhoneCallPhase::Alerting);
                break;
            case PhoneClccState::Dialing:
            case PhoneClccState::Incoming:
            case PhoneClccState::Unknown:
                seen = true;
                break;
            case PhoneClccState::None:
                if (seen && resp.find("NO CARRIER") != std::string::npos) {
                    ESP_LOGI(kTag, "operation=monitor result=remote_hangup source=no_carrier");
                    return ringing ? PhoneCallEnd::Missed : PhoneCallEnd::RemoteHangup;
                }
                // 迟到的 ATD 应答可能提前结束本次 CLCC 收集，连续两次无呼叫才确认结束
                if (seen && ++empty_polls >= 2) {
                    ESP_LOGI(kTag, "operation=monitor result=remote_hangup source=clcc");
                    return ringing ? PhoneCallEnd::Missed : PhoneCallEnd::RemoteHangup;
                }
                if (elapsed_us > (ringing ? kIncomingSetupTimeoutUs : kSetupTimeoutUs) && (!ringing || !seen)) {
                    if (!ringing) {
                        ESP_LOGW(kTag, "operation=monitor result=no_call_in_clcc");
                    }
                    return ringing ? PhoneCallEnd::Missed : PhoneCallEnd::DialFailed;
                }
                break;
        }
    }
}

static void AppendLog(CallLogDirection direction, const char* number, std::time_t start_epoch) {
    CallLogEntry entry;
    entry.direction = direction;
    static_assert(sizeof(entry.number) > kPhoneNumberMaxChars);
    std::memcpy(entry.number, number, std::strlen(number) + 1);
    entry.start_epoch = start_epoch > kCallLogMinValidEpoch ? static_cast<int64_t>(start_epoch) : 0;
    const int64_t active_us = PhoneCallGetSnapshot().active_since_us;
    entry.duration_s = active_us > 0 ? static_cast<uint32_t>((esp_timer_get_time() - active_us) / 1000000) : 0;
    CallLogAppend(entry);
}

static void HangupCall(Nt26Board* nt26, std::string& resp) {
    const esp_err_t err = RunAt(nt26, "ATH", resp, kHangupTimeoutMs);
    const bool rejected = HasAtError(resp);
    if (err != ESP_OK || rejected) {
        ESP_LOGW(kTag, "operation=hangup stage=ath code=%d rejected=%d", int(err), rejected);
    }
}

static PhoneCallEnd RunCall(const char* number, std::time_t start_epoch, bool& use_vowifi) {
    std::optional<PowerNeedHold> awake(std::in_place, PowerNeed::StandbyInhibit);
    NetworkModemSession modem;
    if (!modem) {
        return PhoneCallEnd::ModemBusy;
    }
    Nt26Board* nt26 = CellularBoard();
    bool ims_registered = false;
    std::string resp;
    const PhoneCallEnd ready = CheckReady(nt26, ims_registered, resp);
    if (ready != PhoneCallEnd::None) {
        return ready;
    }
    if (HangupRequested()) {
        return PhoneCallEnd::LocalHangup;
    }
    // VoLTE 未注册而 VoWiFi 就绪：改走 VoWiFi（返回后释放模组占用——通话中服务器可能还要用卡做鉴权）
    if (!ims_registered && VowifiCallReady()) {
        ESP_LOGI(kTag, "operation=dial route=vowifi");
        use_vowifi = true;
        return PhoneCallEnd::None;
    }

    // 先选路并开功放，避免回铃音开头被截断
    PowerNeedHold call(PowerNeed::PhoneCall);
    awake.reset();
    auto& board = Board::GetInstance();
    PhoneAudioRoute route{board};
    int applied_volume = -1;
    if (!PrepareCallAudio(nt26, "dial", resp, applied_volume)) {
        return PhoneCallEnd::AudioRouteFailed;
    }
    SetPhase(PhoneCallPhase::Dialing);
    // IMS 未注册时仍尝试拨号：部分运营商可回落到 2G/3G 语音
    PhoneCallEnd end = PhoneCallEnd::StartFailed;
    try {
        end = Dial(nt26, number, resp);
        if (end == PhoneCallEnd::None) {
            end = MonitorCall(nt26, resp, applied_volume);
        }
    } catch (const std::bad_alloc&) {
        ESP_LOGE(kTag, "operation=dial result=no_memory");
        end = PhoneCallEnd::StartFailed;
    }
    if (end == PhoneCallEnd::DialFailed && !ims_registered) {
        end = PhoneCallEnd::NoVolte;
    }
    SetPhase(PhoneCallPhase::Ending);
    if (end == PhoneCallEnd::LocalHangup || end == PhoneCallEnd::DialFailed || end == PhoneCallEnd::NoVolte ||
        end == PhoneCallEnd::StartFailed || end == PhoneCallEnd::NetworkLost) {
        HangupCall(nt26, resp);
    }
    // 释放 PhoneCall 后可能立即进入待机并卸载 SD，须在此之前登记通话记录写入
    AppendLog(CallLogDirection::Outgoing, number, start_epoch);
    return end;
}

static PhoneCallEnd AnswerAndMonitor(Nt26Board* nt26, std::string& resp) {
    auto& board = Board::GetInstance();
    PhoneAudioRoute route{board};
    int applied_volume = -1;
    if (!PrepareCallAudio(nt26, "answer", resp, applied_volume)) {
        return PhoneCallEnd::AudioRouteFailed;
    }
    const esp_err_t err = RunAt(nt26, "ATA", resp, kDialTimeoutMs);
    if (HasCallFailure(resp)) {
        ESP_LOGW(kTag, "operation=answer stage=ata result=rejected");
        return resp.find("NO CARRIER") != std::string::npos ? PhoneCallEnd::Missed : PhoneCallEnd::AnswerFailed;
    }
    if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
        ESP_LOGW(kTag, "operation=answer stage=ata code=%d result=failed", int(err));
        return PhoneCallEnd::AnswerFailed;
    }
    SetPhase(PhoneCallPhase::Active);
    return MonitorCall(nt26, resp, applied_volume);
}

static PhoneCallEnd RunIncoming(std::time_t start_epoch) {
    std::optional<PowerNeedHold> awake(std::in_place, PowerNeed::StandbyInhibit);
    std::optional<PowerNeedHold> call;
    PhoneCallEnd end = PhoneCallEnd::StartFailed;
    {
        // 信号采样等短操作可能正占用模组，稍候再取
        std::optional<NetworkModemSession> modem;
        const int64_t deadline = esp_timer_get_time() + kModemSessionWaitUs;
        while (true) {
            modem.emplace();
            if (*modem || esp_timer_get_time() >= deadline) {
                break;
            }
            modem.reset();
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        Nt26Board* nt26 = CellularBoard();
        if (!*modem) {
            end = PhoneCallEnd::ModemBusy;
        } else if (nt26 == nullptr) {
            end = PhoneCallEnd::NeedCellular;
        } else {
            void (*listener)() = nullptr;
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                listener = s_incoming_listener;
            }
            if (listener != nullptr) {
                listener();
            }
            // 待机保持信号时来电会在待机中到达：上面的界面回调已请求退出待机；铃声文件在 SD 上，
            // 等退出待机（SD 恢复）再开始响铃与震动，最多等 4 秒，超时照常开始（铃声读不到时只震动）
            for (int i = 0; i < 40 && PowerLifecycleIsStandby(); ++i) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            std::string resp;
            try {
                PhoneRingingSession ringing;
                PhoneRingerStart();
                end = MonitorCall(nt26, resp, -1, true);
                // 须先归还本地播放，再切换蜂窝音频选路
                if (!ringing.Stop()) {
                    std::lock_guard<std::mutex> lock(s_mutex);
                    s_snapshot.audio_route_error = ESP_ERR_TIMEOUT;
                    end = PhoneCallEnd::AudioRouteFailed;
                } else if (end == PhoneCallEnd::None) {
                    call.emplace(PowerNeed::PhoneCall);
                    awake.reset();
                    end = AnswerAndMonitor(nt26, resp);
                }
            } catch (const std::bad_alloc&) {
                ESP_LOGE(kTag, "operation=incoming result=no_memory");
                end = PhoneCallEnd::StartFailed;
            }
            SetPhase(PhoneCallPhase::Ending);
            if (end != PhoneCallEnd::RemoteHangup) {
                HangupCall(nt26, resp);
            }
        }
    }
    const PhoneCallSnapshot snap = PhoneCallGetSnapshot();
    // 未接通且无号码的多为残留振铃通知，不写入记录
    if (snap.active_since_us > 0 || snap.number[0] != '\0') {
        AppendLog(snap.active_since_us > 0 ? CallLogDirection::Incoming : CallLogDirection::Missed, snap.number,
                  start_epoch);
    }
    return end;
}


static bool StartWorkerLocked(bool incoming, const char* number, bool vowifi);

// ---------- VoWiFi ----------

static PhoneCallEnd MapVowifiEnd(const std::string& reason, bool incoming, bool connected) {
    if (reason == "local_hangup") {
        return incoming && !connected ? PhoneCallEnd::Rejected : PhoneCallEnd::LocalHangup;
    }
    if (reason == "remote_hangup") {
        return incoming && !connected ? PhoneCallEnd::Missed : PhoneCallEnd::RemoteHangup;
    }
    if (reason == "busy") {
        return PhoneCallEnd::Busy;
    }
    if (reason == "rejected") {
        return PhoneCallEnd::Rejected;
    }
    if (reason == "no_answer" || reason == "canceled") {
        return incoming ? PhoneCallEnd::Missed : PhoneCallEnd::RemoteHangup;
    }
    if (reason == "not_ready") {
        return PhoneCallEnd::NoVolte;  // 服务器 VoWiFi 掉了注册：按「VoLTE 未注册，VoWiFi 未就绪」提示
    }
    if (reason == "in_use") {
        return PhoneCallEnd::ModemBusy;
    }
    if (reason == "device_lost" || reason == "server_unavailable") {
        return PhoneCallEnd::NetworkLost;
    }
    return connected ? PhoneCallEnd::RemoteHangup : PhoneCallEnd::DialFailed;
}

static void SendVowifi(const char* type, uint16_t call) {
    vowifi::CallMsg msg;
    msg.type = type;
    msg.call = call;
    if (!VowifiCallSend(msg)) {
        ESP_LOGW(kTag, "operation=vowifi_send type=%s result=failed", type);
    }
}

// 在 vowifi 会话任务（或音频任务）中执行，不得阻塞：唤醒通话任务，或为来电启动通话任务
static void OnVowifiEvent() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_running && s_snapshot.vowifi) {
        if (s_task != nullptr) {
            xTaskNotifyGive(s_task);
        }
        return;
    }
    // 没有 VoWiFi 通话在跑：只关心来电；正在模组通话时一律回忙
    VowifiCallEvent ev;
    while (VowifiCallTakeEvent(ev)) {
        if (ev.kind != VowifiCallEvent::Kind::Invite) {
            continue;  // 已结束通话的迟到事件
        }
        if (s_running) {
            SendVowifi(vowifi::kCallReject, ev.call);
            continue;
        }
        char number[kPhoneNumberMaxChars + 1] = {};
        if (PhoneNumberValid(ev.from.c_str())) {
            std::memcpy(number, ev.from.c_str(), ev.from.size() + 1);
        }
        ESP_LOGI(kTag, "operation=incoming route=vowifi has_number=%d", number[0] != '\0' ? 1 : 0);
        s_vw_call = ev.call;
        StartWorkerLocked(true, number, true);
        if (!s_running) {
            SendVowifi(vowifi::kCallReject, ev.call);
        }
    }
}

// 一通 VoWiFi 电话的公共事件循环（去电与来电共用）
struct VowifiLoop {
    uint16_t id = 0;
    bool incoming = false;
    bool connected = false;
    bool hung = false;           // 已发 call_hangup / call_reject，等服务器确认
    int64_t hung_at = 0;
    int64_t link_down_since = 0;

    void Hangup(const char* type, const char* why) {
        if (!hung) {
            ESP_LOGI(kTag, "operation=vowifi_hangup type=%s why=%s connected=%d", type, why, connected ? 1 : 0);
            SendVowifi(type, id);
            hung = true;
            hung_at = esp_timer_get_time();
        }
    }

    // 处理积压事件；返回非 None 表示通话结束
    PhoneCallEnd Drain() {
        VowifiCallEvent ev;
        while (VowifiCallTakeEvent(ev)) {
            switch (ev.kind) {
                case VowifiCallEvent::Kind::Invite:
                    if (ev.call != id) {
                        SendVowifi(vowifi::kCallReject, ev.call);  // 通话中再来电：回忙
                    }
                    break;
                case VowifiCallEvent::Kind::State:
                    if (ev.call != id) {
                        break;
                    }
                    if (ev.state == "ringing" && !incoming) {
                        SetPhase(PhoneCallPhase::Alerting);
                    } else if (ev.state == "connected" && !connected) {
                        uint8_t codec = vowifi::kCodecPcma;
                        if (!vowifi::CodecFromName(ev.codec, codec) || !VowifiCallStartAudio(id, codec)) {
                            Hangup(vowifi::kCallHangup, "audio_start_failed");
                            return PhoneCallEnd::AudioRouteFailed;
                        }
                        connected = true;
                        SetPhase(PhoneCallPhase::Active);
                    } else if (ev.state == "ended") {
                        // 本端已发挂断：旧版服务器会把它报成 remote_hangup，按本机挂断记
                        if (hung && ev.reason == "remote_hangup") {
                            return incoming && !connected ? PhoneCallEnd::Rejected : PhoneCallEnd::LocalHangup;
                        }
                        return MapVowifiEnd(ev.reason, incoming, connected);
                    }
                    break;
                case VowifiCallEvent::Kind::AudioFailed:
                    if (ev.call == id) {
                        Hangup(vowifi::kCallHangup, "audio_failed");
                        std::lock_guard<std::mutex> lock(s_mutex);
                        s_snapshot.audio_route_error = ESP_FAIL;
                        return PhoneCallEnd::AudioRouteFailed;
                    }
                    break;
                case VowifiCallEvent::Kind::LinkDown:
                    break;  // 由 Check 按宽限期判断
            }
        }
        return PhoneCallEnd::None;
    }

    // 中继断开超过宽限期、挂断后迟迟没有确认
    PhoneCallEnd Check(int64_t now) {
        if (!VowifiCallLinkUp()) {
            if (link_down_since == 0) {
                link_down_since = now;
            } else if (now - link_down_since > kVowifiLinkGraceUs) {
                ESP_LOGW(kTag, "operation=vowifi result=link_lost");
                return PhoneCallEnd::NetworkLost;
            }
        } else {
            link_down_since = 0;
        }
        if (hung && now - hung_at > kVowifiEndWaitUs) {
            return incoming && !connected ? PhoneCallEnd::Rejected : PhoneCallEnd::LocalHangup;
        }
        return PhoneCallEnd::None;
    }
};

static PhoneCallEnd RunVowifiCall(const char* number, std::time_t start_epoch) {
    PowerNeedHold call(PowerNeed::PhoneCall);  // 满功率、保持 4G、禁止待机
    VowifiLoop loop;
    loop.id = VowifiCallNewId();
    VowifiCallReset();
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_snapshot.vowifi = true;
        s_vw_call = loop.id;
        ++s_snapshot.sequence;
    }
    SetPhase(PhoneCallPhase::Dialing);
    vowifi::CallMsg dial;
    dial.type = vowifi::kCallDial;
    dial.call = loop.id;
    dial.to = number;
    PhoneCallEnd end = VowifiCallSend(dial) ? PhoneCallEnd::None : PhoneCallEnd::StartFailed;
    const int64_t start_us = esp_timer_get_time();
    while (end == PhoneCallEnd::None) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kVowifiPollMs));
        if (HangupRequested()) {
            loop.Hangup(vowifi::kCallHangup, "user");
        }
        end = loop.Drain();
        if (end != PhoneCallEnd::None) {
            break;
        }
        const int64_t now = esp_timer_get_time();
        end = loop.Check(now);
        if (end == PhoneCallEnd::None && !loop.connected && !loop.hung && now - start_us > kVowifiSetupTimeoutUs) {
            loop.Hangup(vowifi::kCallHangup, "setup_timeout");
            end = PhoneCallEnd::DialFailed;
        }
    }
    if (end == PhoneCallEnd::NetworkLost || end == PhoneCallEnd::AudioRouteFailed) {
        loop.Hangup(vowifi::kCallHangup, end == PhoneCallEnd::NetworkLost ? "link_lost" : "audio_route");
    }
    SetPhase(PhoneCallPhase::Ending);
    VowifiCallStopAudio();
    AppendLog(CallLogDirection::Outgoing, number, start_epoch);
    return end;
}

static PhoneCallEnd RunVowifiIncoming(std::time_t start_epoch) {
    std::optional<PowerNeedHold> awake(std::in_place, PowerNeed::StandbyInhibit);
    std::optional<PowerNeedHold> call;
    VowifiLoop loop;
    loop.incoming = true;
    void (*listener)() = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        loop.id = s_vw_call;
        listener = s_incoming_listener;
    }
    if (listener != nullptr) {
        listener();
    }
    // 待机保持信号时来电在待机中到达（中继连接保持着）：界面回调已请求退出待机，等 SD 恢复再响铃，最多 4 s
    for (int i = 0; i < 40 && PowerLifecycleIsStandby(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    PhoneCallEnd end = PhoneCallEnd::None;
    bool answer_sent = false;
    int64_t answered_at = 0;
    const int64_t ring_start = esp_timer_get_time();
    try {
        PhoneRingingSession ringing;
        PhoneRingerStart();
        while (end == PhoneCallEnd::None) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kVowifiPollMs));
            bool answering = false;
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                answering = s_snapshot.phase == PhoneCallPhase::Answering;
            }
            if (HangupRequested()) {
                loop.Hangup(answer_sent ? vowifi::kCallHangup : vowifi::kCallReject, "user");
                if (ringing.active) {
                    ringing.Stop();
                }
            } else if (answering && !answer_sent) {
                // 须先归还铃声占用的本地播放，接通后音频任务才能拿到麦克风/扬声器
                if (!ringing.Stop()) {
                    std::lock_guard<std::mutex> lock(s_mutex);
                    s_snapshot.audio_route_error = ESP_ERR_TIMEOUT;
                    loop.Hangup(vowifi::kCallReject, "ringer_stop_timeout");
                    end = PhoneCallEnd::AudioRouteFailed;
                    break;
                }
                call.emplace(PowerNeed::PhoneCall);
                awake.reset();
                SendVowifi(vowifi::kCallAnswer, loop.id);
                answer_sent = true;
                answered_at = esp_timer_get_time();
            }
            end = loop.Drain();
            if (end != PhoneCallEnd::None) {
                break;
            }
            const int64_t now = esp_timer_get_time();
            end = loop.Check(now);
            if (end != PhoneCallEnd::None) {
                break;
            }
            if (!answer_sent && !loop.hung && now - ring_start > kRingTimeoutUs) {
                ESP_LOGI(kTag, "operation=ring route=vowifi result=timeout");
                loop.Hangup(vowifi::kCallReject, "ring_timeout");
                end = PhoneCallEnd::Missed;
            } else if (answer_sent && !loop.connected && !loop.hung && now - answered_at > kVowifiAnswerTimeoutUs) {
                loop.Hangup(vowifi::kCallHangup, "answer_timeout");
                end = PhoneCallEnd::AnswerFailed;
            }
        }
    } catch (const std::bad_alloc&) {
        ESP_LOGE(kTag, "operation=incoming route=vowifi result=no_memory");
        loop.Hangup(vowifi::kCallReject, "no_memory");
        end = PhoneCallEnd::StartFailed;
    }
    if (end == PhoneCallEnd::NetworkLost) {
        loop.Hangup(vowifi::kCallHangup, "link_lost");
    }
    SetPhase(PhoneCallPhase::Ending);
    VowifiCallStopAudio();
    const PhoneCallSnapshot snap = PhoneCallGetSnapshot();
    AppendLog(snap.active_since_us > 0 ? CallLogDirection::Incoming : CallLogDirection::Missed, snap.number,
              start_epoch);
    return end;
}

static void CallWorker(void*) {
    char number[kPhoneNumberMaxChars + 1];
    bool incoming = false;
    bool vowifi = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        std::memcpy(number, s_snapshot.number, sizeof(number));
        incoming = s_snapshot.incoming;
        vowifi = s_snapshot.vowifi;
    }
    const int64_t start_us = esp_timer_get_time();
    const std::time_t start_epoch = std::time(nullptr);
    PhoneCallEnd end = PhoneCallEnd::StartFailed;
    try {
        if (incoming) {
            end = vowifi ? RunVowifiIncoming(start_epoch) : RunIncoming(start_epoch);
        } else {
            bool use_vowifi = false;
            end = RunCall(number, start_epoch, use_vowifi);
            if (use_vowifi) {
                end = RunVowifiCall(number, start_epoch);
            }
        }
    } catch (const std::bad_alloc&) {
        ESP_LOGE(kTag, "operation=call result=no_memory");
    }
    ESP_LOGI(kTag, "operation=call result=end incoming=%d reason_code=%d elapsed_ms=%lld", incoming ? 1 : 0,
             static_cast<int>(end), static_cast<long long>((esp_timer_get_time() - start_us) / 1000));
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_vw_call = 0;
        s_snapshot.muted = false;
        s_snapshot.phase = PhoneCallPhase::Idle;
        s_snapshot.last_end = end;
        ++s_snapshot.sequence;
        s_running = false;
        s_task = nullptr;
        s_last_end_us = esp_timer_get_time();
    }
    vTaskDelete(nullptr);
}

// 调用方持有 s_mutex；number 已校验或为空；vowifi 只对来电有意义（去电在 RunCall 里决定路由）
static bool StartWorkerLocked(bool incoming, const char* number, bool vowifi) {
    ++s_snapshot.call_id;
    s_hangup_requested = false;
    s_snapshot.phase = incoming ? PhoneCallPhase::Incoming : PhoneCallPhase::Preparing;
    s_snapshot.last_end = PhoneCallEnd::None;
    s_snapshot.active_since_us = 0;
    s_snapshot.audio_route_error = ESP_OK;
    s_snapshot.incoming = incoming;
    s_snapshot.vowifi = vowifi;
    s_snapshot.muted = false;
    std::memcpy(s_snapshot.number, number, std::strlen(number) + 1);
    ++s_snapshot.sequence;
    s_running = true;
    if (FirmwareCreateTask(CallWorker, "phone_call", kStackBytes, nullptr, 5, &s_task, tskNO_AFFINITY, 0) != pdPASS) {
        s_running = false;
        s_task = nullptr;
        s_snapshot.phase = PhoneCallPhase::Idle;
        s_snapshot.last_end = PhoneCallEnd::StartFailed;
        ++s_snapshot.sequence;
        ESP_LOGE(kTag, "operation=%s stage=create_task result=unavailable", incoming ? "incoming" : "dial");
    }
    return s_running;
}

// 在模组主任务中执行，只解析和投递，不得发送 AT 命令
static void OnVoiceUrc(const std::string& urc) {
    char number[kPhoneNumberMaxChars + 1] = {};
    const size_t clip = urc.find("+CLIP:");
    if (clip != std::string::npos) {
        ExtractQuotedNumber(urc.c_str() + clip, number);
    }
    const bool ring = clip != std::string::npos || urc.find("RING") != std::string::npos;
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_running) {
        if (s_snapshot.incoming) {
            SetIncomingNumberLocked(number);
        }
        if (s_task != nullptr && urc.find("NO CARRIER") != std::string::npos) {
            xTaskNotifyGive(s_task);
        }
        return;
    }
    if (!ring || (s_last_end_us != 0 && esp_timer_get_time() - s_last_end_us < kRingCooldownUs)) {
        return;
    }
    ESP_LOGI(kTag, "operation=incoming result=ringing has_number=%d", number[0] != '\0' ? 1 : 0);
    StartWorkerLocked(true, number, false);
}

bool PhoneNumberValid(const char* number) {
    const size_t len = number != nullptr ? std::strlen(number) : 0;
    if (len == 0 || len > kPhoneNumberMaxChars) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const char c = number[i];
        // '+' 仅允许在开头，作国际号码前缀
        if (!std::isdigit(static_cast<unsigned char>(c)) && c != '*' && c != '#' && !(c == '+' && i == 0)) {
            return false;
        }
    }
    return true;
}

void PhoneCallInit() {
    Nt26Board* nt26 = CellularBoard();
    if (nt26 != nullptr) {
        nt26->SetVoiceUrcCallback(OnVoiceUrc);
        VowifiCallSetListener(OnVowifiEvent);
        if (auto* codec = Board::GetInstance().GetAudioCodec()) {
            codec->SetOutputVolumeListener(OnOutputVolumeChanged);
        }
    }
}

void PhoneCallSetIncomingListener(void (*listener)()) {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_incoming_listener = listener;
}

bool PhoneCallDial(const char* number) {
    if (!PhoneNumberValid(number)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_running) {
        return false;
    }
    return StartWorkerLocked(false, number, false);
}

void PhoneCallAnswer() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_running || s_snapshot.phase != PhoneCallPhase::Incoming || s_hangup_requested) {
        return;
    }
    s_snapshot.phase = PhoneCallPhase::Answering;
    ++s_snapshot.sequence;
    if (s_task != nullptr) {
        xTaskNotifyGive(s_task);
    }
}

void PhoneCallReject() {
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_snapshot.phase != PhoneCallPhase::Incoming) {
            return;
        }
    }
    PhoneCallHangup("reject");
}

// source 标明挂断来自哪里（按钮、电源键、离开电话页……），便于事后判断「没按挂断却挂了」
void PhoneCallHangup(const char* source) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_running || s_hangup_requested) {
        return;
    }
    ESP_LOGI(kTag, "operation=hangup_request source=%s phase=%d vowifi=%d", source != nullptr ? source : "?",
             static_cast<int>(s_snapshot.phase), s_snapshot.vowifi ? 1 : 0);
    s_hangup_requested = true;
    if (s_task != nullptr) {
        xTaskNotifyGive(s_task);
    }
}

PhoneCallSnapshot PhoneCallGetSnapshot() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_snapshot;
}

bool PhoneCallSendDtmf(char digit) {
    if (!((digit >= '0' && digit <= '9') || digit == '*' || digit == '#')) {
        return false;
    }
    PhoneCallPhase phase;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        phase = s_snapshot.phase;
    }
    if (!PhaseNeedsCallVolume(phase)) {
        return false;
    }
    uint16_t vw_call = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        vw_call = s_snapshot.vowifi ? s_vw_call : 0;
    }
    if (vw_call != 0) {
        // VoWiFi：服务器以 RFC 4733 发出
        vowifi::CallMsg msg;
        msg.type = vowifi::kCallDtmf;
        msg.call = vw_call;
        msg.digit = std::string(1, digit);
        return phase == PhoneCallPhase::Active && VowifiCallSend(msg);
    }
    Nt26Board* nt26 = CellularBoard();
    if (nt26 == nullptr) {
        return false;
    }
    char cmd[24];
    std::snprintf(cmd, sizeof(cmd), "AT+VTS=\"%c\"", digit);
    std::string resp;
    if (RunAt(nt26, cmd, resp, kAtShortMs) != ESP_OK || HasAtError(resp)) {
        ESP_LOGW(kTag, "operation=vts result=failed");
        return false;
    }
    return true;
}

bool PhoneCallSetMuted(bool muted) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_running || !s_snapshot.vowifi || s_snapshot.phase != PhoneCallPhase::Active) {
        return false;
    }
    VowifiCallSetMuted(muted);
    if (s_snapshot.muted != muted) {
        s_snapshot.muted = muted;
        ++s_snapshot.sequence;
    }
    return true;
}
