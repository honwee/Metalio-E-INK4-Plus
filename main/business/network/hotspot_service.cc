#include "hotspot_service.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <new>
#include <esp_cpu.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_netif_net_stack.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/dns.h>
#include <lwip/netif.h>
#include "sdkconfig.h"
#include "config.h"
#include "hotspot_netif.h"
#include "network_settings.h"
#include "boards/common/board/board.h"
#include "boards/common/board/dual_network_board.h"
#include "boards/common/display/frontlight.h"
#include "infra/network/wifi_radio.h"
#include "infra/storage/settings.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/tasks/task_executor.h"

static constexpr const char* TAG = "Hotspot";
static constexpr const char* kNvsNamespace = "hotspot";
static constexpr int kPasswordLength = 10;
// 去掉容易看错的 0/O/o、1/l/I，方便照着墨水屏输入
static constexpr char kPasswordAlphabet[] = "abcdefghijkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";
// LTE 承载 MTU 常见 1400–1500，模组自身 NAT 的 MTU 不可知；按 1440 的 IP 包钳 MSS，代价不到 3%
static constexpr uint16_t kMaxUplinkMtu = 1440;
static constexpr int kMonitorPeriodMs = 1000;
static constexpr int kDnsCheckTicks = 15;

struct HotspotConfigState {
    std::string ssid;            // 已保存或默认的网络名
    std::string password;        // 空表示尚未生成
    int auto_off_minutes = kHotspotAutoOffDefault;
};

static std::mutex s_mutex;                 // 保护 s_config、s_last_error、s_auto_closed
static HotspotConfigState s_config;
static HotspotResult s_last_error = HotspotResult::Ok;
static bool s_auto_closed = false;
static std::atomic<HotspotState> s_state{HotspotState::Off};
static std::atomic<uint32_t> s_revision{1};
static std::atomic<int> s_clients{0};
static std::atomic<uint8_t> s_channel{0};
static std::atomic<int64_t> s_idle_since_us{0};
static std::atomic<int> s_auto_off_minutes{kHotspotAutoOffDefault};
static std::atomic<uint32_t> s_dns_main{0};
static std::atomic<uint32_t> s_dns_backup{0};
static std::atomic<bool> s_light_off{false};
static std::atomic<int64_t> s_light_off_at_us{0};
static esp_timer_handle_t s_monitor = nullptr;
static int s_monitor_ticks = 0;  // 只在定时器任务里使用
// 以下只在后台网络通道（串行）里读写
static bool s_started = false;     // 热点与地址转换已建立
static bool s_power_held = false;  // 已持有不待机、保持联网的需求

static void Touch() {
    s_revision.fetch_add(1, std::memory_order_relaxed);
}

static std::string DefaultSsid() {
    uint8_t mac[6] = {};
    if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) != ESP_OK) {
        esp_read_mac(mac, ESP_MAC_BASE);
    }
    char ssid[20];
    std::snprintf(ssid, sizeof(ssid), "Metalio-%02X%02X", mac[4], mac[5]);
    return ssid;
}

static int NormalizeAutoOff(int minutes) {
    for (int option : kHotspotAutoOffOptions) {
        if (option == minutes) {
            return minutes;
        }
    }
    return kHotspotAutoOffDefault;
}

void HotspotServiceInit() {
    if (!HotspotSupported()) {
        return;
    }
    Settings settings(kNvsNamespace);
    std::lock_guard<std::mutex> lock(s_mutex);
    s_config.ssid = settings.GetString("ssid");
    if (s_config.ssid.empty()) {
        s_config.ssid = DefaultSsid();
    }
    s_config.password = settings.GetString("pass");
    s_config.auto_off_minutes = NormalizeAutoOff(settings.GetInt("auto_off", kHotspotAutoOffDefault));
    s_auto_off_minutes.store(s_config.auto_off_minutes);
    ESP_LOGI(TAG, "config loaded password=%s auto_off=%d", s_config.password.empty() ? "unset" : "set",
             s_config.auto_off_minutes);
}

bool HotspotSupported() {
#if CONFIG_PRODUCT_GLOBAL
    return false;
#else
    return NetworkSettingsSupportsCellular();
#endif
}

HotspotResult HotspotCheckUplink() {
    if (!HotspotSupported()) {
        return HotspotResult::Unsupported;
    }
    if (NetworkSettingsCurrentType() != NetworkType::CELLULAR) {
        return HotspotResult::NotCellularMode;
    }
    if (!NetworkCellularIsEnabled()) {
        return HotspotResult::CellularOff;
    }
    if (!Board::GetInstance().IsNetworkReady()) {
        return HotspotResult::NoUplink;
    }
    return HotspotResult::Ok;
}

// ---------- 上行网络信息（在 lwIP 线程读取，避免和模组重建网卡竞争） ----------

struct UplinkInfo {
    struct netif* ap = nullptr;  // 热点网卡，不能被当成上行
    uint32_t ip = 0;
    uint16_t mtu = 0;
    uint32_t dns[2] = {};
};

static esp_err_t ReadUplinkInLwip(void* ctx) {
    auto* info = static_cast<UplinkInfo*>(ctx);
    struct netif* uplink = netif_default;
    if (uplink == nullptr || uplink == info->ap || !netif_is_up(uplink) || !netif_is_link_up(uplink) ||
        ip4_addr_isany_val(*netif_ip4_addr(uplink))) {
        return ESP_FAIL;
    }
    info->ip = ip4_addr_get_u32(netif_ip4_addr(uplink));
    info->mtu = uplink->mtu;
    for (int i = 0; i < 2; ++i) {
        const ip_addr_t* server = dns_getserver(static_cast<u8_t>(i));
        if (server != nullptr && IP_IS_V4(server)) {
            info->dns[i] = ip4_addr_get_u32(ip_2_ip4(server));
        }
    }
    return ESP_OK;
}

static bool ReadUplink(UplinkInfo& info) {
    auto* ap = WifiRadio::GetInstance().AccessPointNetif();
    info.ap = ap ? static_cast<struct netif*>(esp_netif_get_netif_impl(ap)) : nullptr;
    return esp_netif_tcpip_exec(ReadUplinkInLwip, &info) == ESP_OK;
}

static uint16_t MssFor(uint16_t mtu) {
    const uint16_t effective = mtu == 0 ? kMaxUplinkMtu : std::min(mtu, kMaxUplinkMtu);
    return static_cast<uint16_t>(effective - 40);
}

// 上行没给 DNS 时用公共 DNS 兜底
static void ResolveDns(const UplinkInfo& info, esp_ip4_addr_t& main, esp_ip4_addr_t& backup) {
    main.addr = info.dns[0] ? info.dns[0] : info.dns[1];
    backup.addr = info.dns[0] && info.dns[1] && info.dns[1] != info.dns[0] ? info.dns[1] : 0;
    if (main.addr == 0) {
        main.addr = ESP_IP4TOADDR(223, 5, 5, 5);
    }
    if (backup.addr == 0) {
        backup.addr = main.addr == ESP_IP4TOADDR(223, 5, 5, 5) ? ESP_IP4TOADDR(119, 29, 29, 29) : ESP_IP4TOADDR(223, 5, 5, 5);
    }
}

// ---------- 电源与前光 ----------

static void HoldPower(bool hold) {
    if (hold == s_power_held) {
        return;
    }
    s_power_held = hold;
    auto& policy = PowerPolicy::GetInstance();
    if (hold) {
        policy.Acquire(PowerNeed::StandbyInhibit);
        policy.Acquire(PowerNeed::ForegroundNetwork);
    } else {
        policy.Release(PowerNeed::ForegroundNetwork);
        policy.Release(PowerNeed::StandbyInhibit);
    }
}

// 熄灭只暂缓前光的物理输出，亮度与开关设置不变，恢复时按当前设置点亮
static void SetLightOff(bool off) {
#if BOARD_HAS_FRONTLIGHT
    auto& light = Frontlight::GetInstance();
    if (!light.initialized() || s_light_off.load() == off) {
        return;
    }
    if (off) {
        s_light_off_at_us.store(esp_timer_get_time());
    }
    s_light_off.store(off);
    light.SetOutputDeferred(off);
#else
    (void)off;
#endif
}

// ---------- 密码 ----------

static std::string GeneratePassword() {
    // esp_random 在射频开启时是真随机；首次生成通常由用户操作触发，再混入微秒计时与 CPU 周期计数
    std::string password;
    const uint32_t alphabet = sizeof(kPasswordAlphabet) - 1;
    const uint32_t limit = UINT32_MAX - UINT32_MAX % alphabet;  // 拒绝采样，消除取模偏差
    uint32_t mix = static_cast<uint32_t>(esp_timer_get_time()) * 2654435761u;
    while (static_cast<int>(password.size()) < kPasswordLength) {
        mix ^= esp_cpu_get_cycle_count();
        mix = (mix << 13) | (mix >> 19);
        const uint32_t value = esp_random() ^ mix;
        if (value >= limit) {
            continue;
        }
        password.push_back(kPasswordAlphabet[value % alphabet]);
    }
    return password;
}

// 网络通道（内部 RAM 栈）调用：没有密码时生成并保存
static bool EnsurePassword() {
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_config.password.empty()) {
            return true;
        }
    }
    std::string password = GeneratePassword();
    Settings settings(kNvsNamespace, true);
    if (!settings.SetString("pass", password) || !settings.Commit()) {
        ESP_LOGE(TAG, "operation=generate_password stage=save result=failed");
        return false;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    s_config.password = std::move(password);
    Touch();
    ESP_LOGI(TAG, "operation=generate_password result=ok");
    return true;
}

// ---------- 启停（全部在网络通道串行执行） ----------

static void Fail(HotspotResult error) {
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_last_error = error;
    }
    HotspotState expected = HotspotState::Starting;
    s_state.compare_exchange_strong(expected, HotspotState::Off);
    Touch();
}

static void TearDown() {
    if (s_monitor) {
        esp_timer_stop(s_monitor);
    }
    if (s_started) {
        if (auto* ap = WifiRadio::GetInstance().AccessPointNetif()) {
            esp_netif_napt_disable(ap);  // 网卡已停时返回失败，表随热点关闭由 lwIP 释放
        }
        HotspotNetifSetMssClamp(0);
        const auto error = WifiRadio::GetInstance().StopAccessPoint(true);
        if (error != ESP_OK) {
            ESP_LOGW(TAG, "operation=stop stage=radio code=%d", static_cast<int>(error));
        }
        s_started = false;
        ESP_LOGI(TAG, "operation=stop result=ok");
    }
    SetLightOff(false);
    HoldPower(false);
    s_clients.store(0);
    s_channel.store(0);
}

static void MonitorTick(void*);

static void StartNow() {
    const HotspotResult uplink_state = HotspotCheckUplink();
    if (uplink_state != HotspotResult::Ok) {
        Fail(uplink_state);
        return;
    }
    UplinkInfo uplink;
    if (!ReadUplink(uplink)) {
        Fail(HotspotResult::NoUplink);
        return;
    }
    if (!EnsurePassword()) {
        Fail(HotspotResult::SaveFailed);
        return;
    }
    std::string ssid;
    std::string password;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        ssid = s_config.ssid;
        password = s_config.password;
    }
    WifiHotspotConfig config;
    config.ssid = ssid.c_str();
    config.password = password.c_str();
    config.max_clients = kHotspotMaxClients;
    // 4G 网卡恰好在 192.168.43.0/24 时换一个网段，避免路由冲突
    esp_ip4_addr_t uplink_ip{uplink.ip};
    config.subnet = esp_ip4_addr1_16(&uplink_ip) == 192 && esp_ip4_addr2_16(&uplink_ip) == 168 &&
                            esp_ip4_addr3_16(&uplink_ip) == 43
                        ? 44
                        : 43;
    ResolveDns(uplink, config.dns_main, config.dns_backup);
    // 先持有电源需求：启动过程中不被空闲策略暂停 4G 或进入待机
    HoldPower(true);
    uint8_t channel = 0;
    const auto result = WifiRadio::GetInstance().StartHotspot(config, &channel);
    std::fill(password.begin(), password.end(), '\0');
    if (result != WifiApStartResult::Ok) {
        HoldPower(false);
        Fail(HotspotResult::StartFailed);
        return;
    }
    s_started = true;
    auto* ap = WifiRadio::GetInstance().AccessPointNetif();
    // 热点网卡在 AP_START 事件里异步启用，地址转换要等网卡起来
    for (int i = 0; i < 60 && !(ap && esp_netif_is_netif_up(ap)); ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (ap == nullptr || esp_netif_napt_enable(ap) != ESP_OK) {
        ESP_LOGE(TAG, "operation=start stage=napt result=failed");
        TearDown();
        Fail(HotspotResult::NatFailed);
        return;
    }
    HotspotNetifResetCounters();
    HotspotNetifSetMssClamp(MssFor(uplink.mtu));
    HotspotNetifInstall(ap);
    s_dns_main.store(uplink.dns[0]);
    s_dns_backup.store(uplink.dns[1]);
    s_channel.store(channel);
    s_clients.store(0);
    s_idle_since_us.store(esp_timer_get_time());
    if (s_monitor == nullptr) {
        const esp_timer_create_args_t args = {
            .callback = MonitorTick,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "hotspot",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&args, &s_monitor) != ESP_OK) {
            s_monitor = nullptr;
        }
    }
    if (s_monitor) {
        esp_timer_start_periodic(s_monitor, kMonitorPeriodMs * 1000);
    }
    s_monitor_ticks = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_last_error = HotspotResult::Ok;
        s_auto_closed = false;
    }
    ESP_LOGI(TAG, "operation=start result=ok channel=%u uplink_mtu=%u mss=%u", channel, uplink.mtu,
             MssFor(uplink.mtu));
    HotspotState expected = HotspotState::Starting;
    s_state.compare_exchange_strong(expected, HotspotState::On);  // 期间被要求关闭时保持 Stopping，由关闭任务收尾
    Touch();
}

static void StartJob() {
    if (s_state.load() != HotspotState::Starting) {
        return;  // 已被取消
    }
    if (s_started) {
        HotspotState expected = HotspotState::Starting;
        s_state.compare_exchange_strong(expected, HotspotState::On);
        Touch();
        return;
    }
    StartNow();
}

static void StopJob() {
    if (s_state.load() != HotspotState::Stopping) {
        return;
    }
    TearDown();
    HotspotState expected = HotspotState::Stopping;
    s_state.compare_exchange_strong(expected, HotspotState::Off);
    Touch();
}

static bool Schedule(std::function<void()> job) {
    return TaskExecutor::Schedule(std::move(job), TaskDomain::Network);
}

HotspotResult HotspotSetEnabled(bool enabled) try {
    if (enabled) {
        const HotspotResult uplink = HotspotCheckUplink();
        if (uplink != HotspotResult::Ok) {
            std::lock_guard<std::mutex> lock(s_mutex);
            s_last_error = uplink;
            Touch();
            return uplink;
        }
        HotspotState expected = HotspotState::Off;
        if (!s_state.compare_exchange_strong(expected, HotspotState::Starting)) {
            return expected == HotspotState::Stopping ? HotspotResult::Busy : HotspotResult::Ok;
        }
    } else {
        HotspotState current = s_state.load();
        if (current == HotspotState::Off || current == HotspotState::Stopping) {
            return HotspotResult::Ok;
        }
        if (!s_state.compare_exchange_strong(current, HotspotState::Stopping)) {
            return HotspotResult::Busy;
        }
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_last_error = HotspotResult::Ok;
        if (enabled) {
            s_auto_closed = false;
        }
    }
    Touch();
    if (!Schedule(enabled ? std::function<void()>(StartJob) : std::function<void()>(StopJob))) {
        // 投递失败：开启回到关闭；关闭恢复为已开启，让用户重试
        s_state.store(enabled ? HotspotState::Off : HotspotState::On);
        Touch();
        return HotspotResult::Busy;
    }
    return HotspotResult::Ok;
} catch (const std::bad_alloc&) {
    s_state.store(enabled ? HotspotState::Off : HotspotState::On);
    return HotspotResult::Busy;
}

bool HotspotIsActive() {
    const auto state = s_state.load();
    return state == HotspotState::On || state == HotspotState::Starting;
}

uint32_t HotspotRevision() {
    return s_revision.load(std::memory_order_relaxed);
}

HotspotSnapshot HotspotGetSnapshot() {
    HotspotSnapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        snapshot.ssid = s_config.ssid;
        snapshot.password = s_config.password;
        snapshot.last_error = s_last_error;
        snapshot.auto_closed = s_auto_closed;
    }
    snapshot.state = s_state.load();
    snapshot.auto_off_minutes = s_auto_off_minutes.load();
    snapshot.clients = s_clients.load();
    snapshot.channel = s_channel.load();
    snapshot.revision = s_revision.load();
    if (snapshot.state == HotspotState::On) {
        HotspotNetifCounters(snapshot.uplink_bytes, snapshot.downlink_bytes);
        const int64_t idle_since = s_idle_since_us.load();
        if (snapshot.clients == 0 && snapshot.auto_off_minutes > 0 && idle_since > 0) {
            const int64_t left = int64_t(snapshot.auto_off_minutes) * 60 - (esp_timer_get_time() - idle_since) / 1000000;
            snapshot.idle_off_seconds = static_cast<int>(std::max<int64_t>(0, left));
        }
    } else {
        // 关闭后仍显示本次（最近一次）用量，直到下次开启清零
        HotspotNetifCounters(snapshot.uplink_bytes, snapshot.downlink_bytes);
    }
    return snapshot;
}

HotspotResult HotspotValidate(const std::string& ssid, const std::string& password) {
    if (ssid.empty() || ssid.size() > 32) {
        return HotspotResult::InvalidSsid;
    }
    for (unsigned char c : ssid) {
        if (c < 0x20 || c == 0x7F) {
            return HotspotResult::InvalidSsid;
        }
    }
    if (password.empty()) {
        return HotspotResult::Ok;  // 空密码表示不修改
    }
    if (password.size() < 8 || password.size() > 63) {
        return HotspotResult::InvalidPassword;
    }
    for (unsigned char c : password) {
        if (c < 0x20 || c > 0x7E) {
            return HotspotResult::InvalidPassword;
        }
    }
    return HotspotResult::Ok;
}

HotspotResult HotspotSetCredentials(const std::string& ssid, const std::string& password) try {
    const HotspotResult valid = HotspotValidate(ssid, password);
    if (valid != HotspotResult::Ok) {
        return valid;
    }
    const bool scheduled = Schedule([ssid = std::string(ssid), password = std::string(password)]() mutable {
        Settings settings(kNvsNamespace, true);
        // 与默认网络名相同时不写入，换主板后默认名跟随新 MAC
        const bool ok = (ssid == DefaultSsid() ? settings.EraseKey("ssid") : settings.SetString("ssid", ssid)) &&
                        (password.empty() || settings.SetString("pass", password)) && settings.Commit();
        if (!ok) {
            std::fill(password.begin(), password.end(), '\0');
            std::lock_guard<std::mutex> lock(s_mutex);
            s_last_error = HotspotResult::SaveFailed;
            Touch();
            ESP_LOGE(TAG, "operation=save_credentials result=failed");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            s_config.ssid = ssid;
            if (!password.empty()) {
                s_config.password = password;
            }
        }
        std::fill(password.begin(), password.end(), '\0');
        Touch();
        ESP_LOGI(TAG, "operation=save_credentials result=ok");
        // 开启中：用新配置重启热点（已连接的设备需要用新密码重连）
        HotspotState expected = HotspotState::On;
        if (s_started && s_state.compare_exchange_strong(expected, HotspotState::Starting)) {
            Touch();
            TearDown();
            StartNow();
        }
    });
    return scheduled ? HotspotResult::Ok : HotspotResult::Busy;
} catch (const std::bad_alloc&) {
    return HotspotResult::Busy;
}

HotspotResult HotspotSetAutoOffMinutes(int minutes) try {
    minutes = NormalizeAutoOff(minutes);
    if (s_auto_off_minutes.exchange(minutes) == minutes) {
        return HotspotResult::Ok;
    }
    s_idle_since_us.store(s_clients.load() == 0 ? esp_timer_get_time() : 0);  // 修改后重新计时
    Touch();
    const bool scheduled = Schedule([minutes] {
        Settings settings(kNvsNamespace, true);
        if (!settings.SetInt("auto_off", minutes) || !settings.Commit()) {
            ESP_LOGE(TAG, "operation=save_auto_off result=failed");
            return;
        }
        std::lock_guard<std::mutex> lock(s_mutex);
        s_config.auto_off_minutes = minutes;
    });
    return scheduled ? HotspotResult::Ok : HotspotResult::Busy;
} catch (const std::bad_alloc&) {
    return HotspotResult::Busy;
}

bool HotspotScreenOff() {
    if (s_state.load() != HotspotState::On) {
        return false;
    }
    SetLightOff(true);
    return true;
}

// ---------- 定时检查（esp_timer 任务，不阻塞） ----------

static void MonitorTick(void*) {
    if (s_state.load() != HotspotState::On) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    auto& radio = WifiRadio::GetInstance();
    auto* ap = radio.AccessPointNetif();
    // esp-netif 重新启用网卡后收发函数会复位，需要重新接管
    if (ap && !HotspotNetifInstalled(ap)) {
        HotspotNetifInstall(ap);
    }
    wifi_sta_list_t list{};
    const int clients = esp_wifi_ap_get_sta_list(&list) == ESP_OK ? list.num : s_clients.load();
    if (clients != s_clients.exchange(clients)) {
        ESP_LOGI(TAG, "clients=%d", clients);
        Touch();
    }
    // 无设备连接计时，满设定时长自动关闭
    if (clients > 0) {
        s_idle_since_us.store(0);
    } else if (s_idle_since_us.load() == 0) {
        s_idle_since_us.store(now);
    } else {
        const int minutes = s_auto_off_minutes.load();
        if (minutes > 0 && now - s_idle_since_us.load() >= int64_t(minutes) * 60 * 1000000) {
            ESP_LOGI(TAG, "operation=auto_off idle_minutes=%d", minutes);
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                s_auto_closed = true;
            }
            HotspotSetEnabled(false);
            return;
        }
    }
    // 4G 重连后 DNS 与 MTU 可能变化：定期对齐 DHCP 下发值与 MSS 上限
    if (++s_monitor_ticks % kDnsCheckTicks == 0) {
        UplinkInfo uplink;
        if (ReadUplink(uplink) && (uplink.dns[0] || uplink.dns[1]) &&
            (uplink.dns[0] != s_dns_main.load() || uplink.dns[1] != s_dns_backup.load())) {
            esp_ip4_addr_t main{}, backup{};
            ResolveDns(uplink, main, backup);
            if (radio.UpdateHotspotDns(main, backup) == ESP_OK) {
                s_dns_main.store(uplink.dns[0]);
                s_dns_backup.store(uplink.dns[1]);
                HotspotNetifSetMssClamp(MssFor(uplink.mtu));
                ESP_LOGI(TAG, "operation=refresh_dns result=ok");
            }
        }
    }
    // 不进待机但照常「息屏」：无操作满待机时长熄灭前光，任何操作后恢复
    const int64_t last_activity = PowerPolicy::GetInstance().GetLastUserActivityUs();
    if (s_light_off.load()) {
        if (last_activity > s_light_off_at_us.load()) {
            SetLightOff(false);
        }
    } else if (last_activity > 0 && now - last_activity >= int64_t(BOARD_IDLE_TO_STANDBY_SECONDS) * 1000000) {
        SetLightOff(true);
    }
}
