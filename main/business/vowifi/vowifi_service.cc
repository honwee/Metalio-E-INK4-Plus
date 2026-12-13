#include "business/vowifi/vowifi_service.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <optional>
#include <sys/stat.h>
#include <esp_app_desc.h>
#include <esp_crt_bundle.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_tls.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <fcntl.h>
#include <lwip/sockets.h>
#include "boards/common/board/dual_network_board.h"
#include "boards/common/board/nt26_board.h"
#include "boards/common/storage/sd_access.h"
#include "business/network/network_settings.h"
#include "business/uicc/uicc_modem_port.h"
#include "business/vowifi/vowifi_call.h"
#include "infra/storage/sd_paths.h"
#include "infra/storage/settings.h"
#include "infra/tasks/task_create.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/power_lifecycle.h"
#include "sysmgmt/tasks/task_executor.h"

static constexpr const char* kTag = "VoWiFi";
static constexpr const char* kNvsNamespace = "vowifi";
static constexpr uint32_t kStackBytes = 10 * 1024;   // 内部 RAM：TLS 握手、SD 读取、媒体探测收尾（统计与日志）在这个栈上
static constexpr int kConnectTimeoutMs = 10000;
static constexpr uint32_t kSessionWaitMaxMs = 2000;  // 每条 AT 前等待模组占用释放的上限
static constexpr uint32_t kBackoffMaxS = 60;
static constexpr int64_t kConfigRetryUs = 30LL * 1000000;  // 没有配置时多久再读一次 SD
#define VOWIFI_CONFIG_PATH SD_PATH_SETTINGS "/vowifi.txt"

static std::mutex s_mutex;  // 保护 s_snap 与 s_config
static VowifiSnapshot s_snap;
static vowifi::Config s_config;  // 令牌在这里，不进日志、不进快照
static TaskHandle_t s_task = nullptr;
static std::atomic<bool> s_enabled{true};
static std::atomic<bool> s_reconnect{false};
static vowifi::AuthTracker s_tracker;  // 只在任务里访问

template <typename F>
static void Update(F&& f) {
    std::lock_guard<std::mutex> lock(s_mutex);
    f(s_snap);
    ++s_snap.sequence;
}

static void SetLink(VowifiLinkState state) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_snap.link != state) {
        s_snap.link = state;
        ++s_snap.sequence;
    }
}

static int64_t NowEpoch() {
    const std::time_t now = std::time(nullptr);
    return now > 1704067200 ? static_cast<int64_t>(now) : 0;  // 未对时视为未知
}

static bool InStandbyWithoutSignal() {
    return PowerLifecycleIsStandby() && !PowerPolicy::GetInstance().StandbyKeepsCellular();
}

// ---------- 配置 ----------

static VowifiConfigState LoadConfig(vowifi::Config& out) {
    std::string content;
    {
        SdAccessTransaction access;
        if (!access) {
            return VowifiConfigState::NoSd;
        }
        std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(VOWIFI_CONFIG_PATH, "rb"), std::fclose);
        if (!file) {
            struct stat st {};
            return stat(SD_APP_ROOT, &st) == 0 ? VowifiConfigState::Missing : VowifiConfigState::NoSd;
        }
        char buffer[512];
        const size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, file.get());
        content.assign(buffer, n);
        std::memset(buffer, 0, sizeof(buffer));
    }
    const bool ok = vowifi::ParseConfigText(content, out);
    std::fill(content.begin(), content.end(), '\0');
    return ok ? VowifiConfigState::Ok : VowifiConfigState::Invalid;
}

// ---------- 模组访问 ----------

// 每条 AT 前临时取得模组占用（与短信、eSIM、切卡互斥），执行完立即归还；等不到就按模组忙失败
class SessionAtPort : public uicc::AtPort {
public:
    bool Exec(const std::string& command, std::string& response, uint32_t timeout_ms) override {
        response.clear();
        Nt26Board* board = uicc::CurrentCellularBoard();
        if (board == nullptr) {
            response = "ERROR: no modem";
            return false;
        }
        const uint32_t wait_ms = std::min<uint32_t>(kSessionWaitMaxMs, timeout_ms / 4);
        const int64_t start = esp_timer_get_time();
        std::optional<NetworkModemSession> session;
        for (;;) {
            session.emplace();
            if (*session) {
                break;
            }
            session.reset();
            if (esp_timer_get_time() - start >= static_cast<int64_t>(wait_ms) * 1000) {
                response = "ERROR: modem busy";
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        const uint32_t waited = static_cast<uint32_t>((esp_timer_get_time() - start) / 1000);
        uicc::ModemAtPort port(*board);
        return port.Exec(command, response, timeout_ms > waited ? timeout_ms - waited : 1);
    }
};

// ---------- TLS 连接 ----------

class TlsLink : public vowifi::Link {
public:
    ~TlsLink() override {
        if (tls_ != nullptr) {
            esp_tls_conn_destroy(tls_);
        }
    }

    bool Connect(const vowifi::Config& cfg) {
        esp_tls_cfg_t tls_cfg = {};
        tls_cfg.timeout_ms = kConnectTimeoutMs;
        tls_cfg.crt_bundle_attach = esp_crt_bundle_attach;  // 校验服务器证书（Cloudflare 需 cross-signed 校验，已开）
        tls_ = esp_tls_init();
        if (tls_ == nullptr) {
            return false;
        }
        if (esp_tls_conn_new_sync(cfg.host.c_str(), static_cast<int>(cfg.host.size()), cfg.port, &tls_cfg, tls_) != 1 ||
            esp_tls_get_conn_sockfd(tls_, &fd_) != ESP_OK || fd_ < 0) {
            esp_tls_conn_destroy(tls_);
            tls_ = nullptr;
            return false;
        }
        struct timeval tv = {5, 0};
        lwip_setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        lwip_setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ApplyTune();
        return true;
    }

    // 网络调优（VowifiNetTuned，默认开；媒体探测可临时关掉对比）：
    //  - TCP_NODELAY：关掉 Nagle。每 20 ms 一帧的小包在有未确认数据时会被 Nagle 扣住、按往返时间成串发出，
    //    lwIP 发送队列也因此塞满、TLS 写阻塞整个收发任务；
    //  - 非阻塞：select 报可读但 TLS 记录只到了一半时，阻塞模式下 mbedtls 会一直等到整条记录（最长 5 s），
    //    期间上行帧发不出去。非阻塞时读到半条记录返回「再等」，写在发送缓冲满时用 select 等可写（总共最多 5 s）。
    void ApplyTune() {
        const bool tuned = VowifiNetTuned();
        if (fd_ < 0 || (applied_ && tuned == tuned_)) {
            return;
        }
        applied_ = true;
        tuned_ = tuned;
        const int nodelay = tuned ? 1 : 0;
        lwip_setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        const int flags = lwip_fcntl(fd_, F_GETFL, 0);
        if (flags >= 0) {
            lwip_fcntl(fd_, F_SETFL, tuned ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
        }
        ESP_LOGI(kTag, "operation=net_tune nodelay=%d nonblock=%d", nodelay, tuned ? 1 : 0);
    }

    int Read(uint8_t* buf, size_t cap, int timeout_ms) override {
        ApplyTune();
        // TLS 层里可能还有已解密未取走的数据，这时 select 不会再报可读
        if (esp_tls_get_bytes_avail(tls_) <= 0) {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(fd_, &readable);
            struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
            const int ready = lwip_select(fd_ + 1, &readable, nullptr, nullptr, &tv);
            if (ready == 0) {
                return 0;
            }
            if (ready < 0) {
                return -1;
            }
        }
        const ssize_t n = esp_tls_conn_read(tls_, buf, cap);
        if (n > 0) {
            return static_cast<int>(n);
        }
        if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            return 0;
        }
        return -1;
    }

    bool Write(const uint8_t* buf, size_t len) override {
        ApplyTune();
        size_t off = 0;
        int stalls = 0;
        const int64_t deadline = esp_timer_get_time() + 5LL * 1000000;
        while (off < len) {
            const ssize_t n = esp_tls_conn_write(tls_, buf + off, len - off);
            if (n > 0) {
                off += static_cast<size_t>(n);
                stalls = 0;
                continue;
            }
            const bool again = n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE;
            if (!again) {
                return false;
            }
            if (!tuned_) {
                if (++stalls >= 2) {
                    return false;  // 阻塞模式：与原来一致
                }
                continue;
            }
            // 非阻塞：发送缓冲满，等可写（同一段数据原样重试，mbedtls 要求如此）
            if (esp_timer_get_time() >= deadline) {
                return false;
            }
            fd_set wset;
            fd_set rset;
            FD_ZERO(&wset);
            FD_ZERO(&rset);
            FD_SET(fd_, n == ESP_TLS_ERR_SSL_WANT_READ ? &rset : &wset);
            struct timeval tv = {0, 50 * 1000};
            if (lwip_select(fd_ + 1, &rset, &wset, nullptr, &tv) < 0) {
                return false;
            }
        }
        return true;
    }

private:
    esp_tls_t* tls_ = nullptr;
    int fd_ = -1;
    bool applied_ = false;
    bool tuned_ = false;
};

// ---------- 会话环境 ----------

class DeviceHost : public vowifi::SessionHost {
public:
    uint64_t NowMs() override { return static_cast<uint64_t>(esp_timer_get_time() / 1000); }
    void Random(void* out, size_t n) override { esp_fill_random(out, n); }  // 硬件 RNG

    bool ShouldStop() override {
        if (!s_enabled.load() || s_reconnect.load() || PowerLifecycleIsPoweringOff() || InStandbyWithoutSignal()) {
            return true;
        }
        Nt26Board* board = uicc::CurrentCellularBoard();
        return board == nullptr || !board->IsUserEnabled() || !board->IsNetworkReady();
    }

    void OnPhase(vowifi::Phase phase) override {
        SetLink(phase == vowifi::Phase::Ready ? VowifiLinkState::Connected
                : phase == vowifi::Phase::Handshaking ? VowifiLinkState::Handshaking
                                                     : VowifiLinkState::Connecting);
    }

    void OnReady(int ping_sec) override {
        ESP_LOGI(kTag, "operation=connect result=ready ping_s=%d", ping_sec);
        Update([](VowifiSnapshot& s) {
            s.handshake_ok = true;
            s.connected_epoch = NowEpoch();
            s.connected_us = esp_timer_get_time();
            ++s.connects;
            s.backoff_s = 0;
        });
        VowifiCallOnLink(true);
    }

    void OnStatus(const std::string& state) override {
        // 只接受短的状态名，防止异常中继塞大段文本
        if (state.size() > 24) {
            return;
        }
        ESP_LOGI(kTag, "operation=server_status state=%s", state.c_str());
        Update([&](VowifiSnapshot& s) { s.server_state = state; });
    }

    // 通话通道（vowifi_call.cc）：控制帧、媒体帧与待发队列
    void OnTyped(const char* text, size_t len) override { VowifiCallOnTyped(text, len); }
    void OnBinary(const uint8_t* data, size_t len) override { VowifiCallOnBinary(data, len); }
    int Pump(vowifi::FrameSink& sink) override { return VowifiCallPump(sink); }

    void OnRequest(const vowifi::RequestLog& log, size_t open_channels) override {
        // 日志只记类别、状态字与耗时，不记 APDU、RAND/AUTN/RES、IMSI
        ESP_LOGI(kTag, "operation=request class=%s ok=%d sw=%04X ms=%u err=%s", vowifi::ClassName(log.cls),
                 log.ok ? 1 : 0, log.has_sw ? log.sw : 0, static_cast<unsigned>(log.ms), log.err);
        const bool finished = s_tracker.Feed(log);
        Update([&](VowifiSnapshot& s) {
            ++s.requests;
            for (int i = 4; i > 0; --i) {
                s.recent[i] = s.recent[i - 1];
            }
            s.recent[0] = {log.cls, log.ok, log.has_sw, log.sw, log.ms, log.err};
            if (s.recent_count < 5) {
                ++s.recent_count;
            }
            s.open_channels = static_cast<uint32_t>(open_channels);
            s.auth_pending = s_tracker.pending();
            s.auth_count = s_tracker.count();
            if (finished) {
                s.last_auth = s_tracker.last();
                s.last_auth_epoch = NowEpoch();
            }
        });
    }
};

// ---------- 任务 ----------

// 返回 false 表示当前不该连（并已设置相应状态）
static bool ReadyToConnect(int64_t& next_config_us) {
    if (!s_enabled.load()) {
        SetLink(VowifiLinkState::Disabled);
        return false;
    }
    if (PowerLifecycleIsPoweringOff() || InStandbyWithoutSignal()) {
        SetLink(VowifiLinkState::Standby);
        return false;
    }
    Nt26Board* board = uicc::CurrentCellularBoard();
    if (board == nullptr || NetworkSettingsCurrentType() != NetworkType::CELLULAR || !board->IsUserEnabled()) {
        SetLink(VowifiLinkState::NeedCellular);
        return false;
    }
    // 待机中 SD 已停放：用已缓存的配置；醒着时每次连接前重读（U 盘模式改了文件不用重启）
    VowifiConfigState config = VowifiConfigState::Unknown;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        config = s_snap.config;
    }
    const int64_t now = esp_timer_get_time();
    if (!PowerLifecycleIsStandby() && now >= next_config_us) {
        vowifi::Config loaded;
        const VowifiConfigState state = LoadConfig(loaded);
        if (state != config) {
            ESP_LOGI(kTag, "operation=load_config result=%s", VowifiConfigName(state));
        }
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            if (state == VowifiConfigState::Ok) {
                s_config = loaded;
            }
            if (s_snap.config != state) {
                s_snap.config = state;
                ++s_snap.sequence;
            }
        }
        config = state;
        next_config_us = now + kConfigRetryUs;
    }
    if (config != VowifiConfigState::Ok) {
        SetLink(VowifiLinkState::NoConfig);
        return false;
    }
    if (!board->IsNetworkReady()) {
        SetLink(VowifiLinkState::WaitNetwork);
        return false;
    }
    return true;
}

static void RunOnce(uint32_t& backoff_s) {
    vowifi::Config cfg;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        cfg = s_config;
    }
    SetLink(VowifiLinkState::Connecting);
    const int64_t start = esp_timer_get_time();
    vowifi::SessionEnd end = vowifi::SessionEnd::ConnectFailed;
    {
        std::unique_ptr<TlsLink> link(new (std::nothrow) TlsLink());
        if (!link || !link->Connect(cfg)) {
            ESP_LOGW(kTag, "operation=connect stage=tls result=failed");  // 不记地址与设备 ID
        } else {
            SessionAtPort port;
            vowifi::AtBackend backend(port);
            vowifi::Executor executor(backend);
            DeviceHost host;
            vowifi::SessionParams params;
            params.host = cfg.port == 443 ? cfg.host : cfg.host + ":" + std::to_string(cfg.port);
            params.path = cfg.path;
            params.device = cfg.device;
            params.token = cfg.token;
            params.fw = esp_app_get_description()->version;
            params.sim = "ready";  // 只在 4G 已联网时连接，卡一定在
            end = vowifi::RunSession(*link, executor, host, params);
            VowifiCallOnLink(false);
            // 断线（含心跳超时）时关闭本会话打开的全部通道；模组已停（待机关 4G）时关不了也无妨，卡随模组复位
            if (executor.open_count() > 0) {
                ESP_LOGI(kTag, "operation=close_channels count=%u", static_cast<unsigned>(executor.open_count()));
                executor.CloseAll(3000);
            }
            std::fill(params.token.begin(), params.token.end(), '\0');
        }
    }
    std::fill(cfg.token.begin(), cfg.token.end(), '\0');
    const bool lasted = esp_timer_get_time() - start > 120LL * 1000000;
    ESP_LOGW(kTag, "operation=session result=%s lasted_s=%d", vowifi::SessionEndName(end),
             static_cast<int>((esp_timer_get_time() - start) / 1000000));
    // 退避：1 s 起翻倍封顶 60 s；连上超过 2 分钟后断开从 1 s 重来；握手被拒或中继签名不符直接 60 s
    if (lasted) {
        backoff_s = 1;
    }
    uint32_t wait_s = backoff_s;
    if (vowifi::IsAuthFailure(end)) {
        wait_s = kBackoffMaxS;
    } else if (end == vowifi::SessionEnd::Stopped) {
        wait_s = 0;  // 本地要求停止：条件恢复后立即重连
    }
    if (wait_s != 0) {
        backoff_s = std::min<uint32_t>(backoff_s * 2, kBackoffMaxS);
    }
    Update([&](VowifiSnapshot& s) {
        s.last_end = end;
        s.connected_us = 0;
        s.open_channels = 0;
        s.auth_pending = false;
        if (vowifi::IsAuthFailure(end)) {
            ++s.auth_failures;
            s.handshake_ok = false;
        }
        s.backoff_s = wait_s;
        if (wait_s != 0) {
            s.link = VowifiLinkState::Backoff;
        }
        s.next_attempt_us = esp_timer_get_time() + static_cast<int64_t>(wait_s) * 1000000;
        s.stack_free = uxTaskGetStackHighWaterMark(nullptr);
    });
}

static void Worker(void*) {
    uint32_t backoff_s = 1;
    int64_t next_config_us = 0;
    for (;;) {
        if (s_reconnect.exchange(false)) {
            backoff_s = 1;
            next_config_us = 0;  // 重读 vowifi.txt
            Update([](VowifiSnapshot& s) { s.next_attempt_us = 0; s.backoff_s = 0; });
        }
        int64_t next_attempt = 0;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            next_attempt = s_snap.next_attempt_us;
        }
        if (!ReadyToConnect(next_config_us)) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }
        const int64_t now = esp_timer_get_time();
        if (now < next_attempt) {
            SetLink(VowifiLinkState::Backoff);
            const int64_t wait_ms = std::min<int64_t>((next_attempt - now) / 1000 + 1, 1000);
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
            continue;
        }
        RunOnce(backoff_s);
    }
}

// ---------- 对外接口 ----------

void VowifiServiceInit() {
    if (s_task != nullptr || (!NetworkSettingsSupportsCellular() && uicc::CurrentCellularBoard() == nullptr)) {
        return;  // 已启动，或没有蜂窝硬件（SIM 只能经 4G 模组访问）
    }
    {
        Settings settings(kNvsNamespace, false);
        s_enabled.store(settings.GetInt("en", 1) != 0);
    }
    Update([](VowifiSnapshot& s) { s.enabled = s_enabled.load(); });
    TaskHandle_t handle = nullptr;
    if (FirmwareCreateTask(Worker, "vowifi", kStackBytes, nullptr, tskIDLE_PRIORITY + 3, &handle, tskNO_AFFINITY, 0) !=
        pdPASS) {
        ESP_LOGE(kTag, "operation=start stage=create_task result=no_memory");
        return;
    }
    s_task = handle;
}

VowifiSnapshot VowifiGetSnapshot() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_snap;
}

bool VowifiKeepsInStandby() {
    return PowerPolicy::GetInstance().StandbyKeepsCellular();
}

bool VowifiIsEnabled() {
    return s_enabled.load();
}

void VowifiSetEnabled(bool enabled) {
    if (s_enabled.exchange(enabled) == enabled) {
        return;
    }
    Update([&](VowifiSnapshot& s) {
        s.enabled = enabled;
        s.next_attempt_us = 0;
    });
    if (enabled) {
        s_reconnect.store(true);
    }
    if (s_task != nullptr) {
        xTaskNotifyGive(s_task);
    }
    if (!TaskExecutor::Schedule([enabled] {
            Settings settings(kNvsNamespace, true);
            if (!settings.SetInt("en", enabled ? 1 : 0) || !settings.Commit()) {
                ESP_LOGW(kTag, "operation=save_enabled result=failed");
            }
        }, TaskDomain::Storage)) {
        ESP_LOGW(kTag, "operation=save_enabled result=schedule_failed");
    }
}

void VowifiReconnect() {
    s_reconnect.store(true);
    if (s_task != nullptr) {
        xTaskNotifyGive(s_task);
    }
}

const char* VowifiConfigPath() {
    return VOWIFI_CONFIG_PATH;
}

const char* VowifiLinkName(VowifiLinkState state) {
    switch (state) {
        case VowifiLinkState::Disabled: return "disabled";
        case VowifiLinkState::NoConfig: return "no_config";
        case VowifiLinkState::NeedCellular: return "need_cellular";
        case VowifiLinkState::WaitNetwork: return "wait_network";
        case VowifiLinkState::Standby: return "standby";
        case VowifiLinkState::Connecting: return "connecting";
        case VowifiLinkState::Handshaking: return "handshaking";
        case VowifiLinkState::Connected: return "connected";
        case VowifiLinkState::Backoff: return "backoff";
    }
    return "?";
}

const char* VowifiConfigName(VowifiConfigState state) {
    switch (state) {
        case VowifiConfigState::Missing: return "missing";
        case VowifiConfigState::Invalid: return "invalid";
        case VowifiConfigState::NoSd: return "no_sd";
        case VowifiConfigState::Ok: return "ok";
        default: return "unknown";
    }
}
