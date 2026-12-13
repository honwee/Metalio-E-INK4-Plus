#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_wifi.h>
#include <wifi_station.h>
#include <lwip/ip4_addr.h>
#include <dhcpserver/dhcpserver.h>
#include "wifi_radio.h"
#include "config.h"

static const char* TAG = "WifiRadio";

static esp_err_t WifiRadioFailure(const char* stage, esp_err_t error) {
    ESP_LOGE(TAG, "operation=radio stage=%s code=%d", stage, static_cast<int>(error));
    return error;
}

WifiRadio& WifiRadio::GetInstance() {
    static WifiRadio instance;
    return instance;
}

// 启动前扫描一次周边网络，按 1/6/11 三个不重叠信道上的网络数与信号强度挑最空的一个。
// 只在驱动由本协调器初始化时扫描（借用 STA 驱动时扫描结果会被 STA 的事件处理当成配网扫描）。
uint8_t WifiRadio::PickChannelLocked() {
    static constexpr uint8_t kChannels[] = {1, 6, 11};
    static constexpr uint8_t kFallback = 6;
    if (!driver_owned_) {
        return kFallback;
    }
    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK || esp_wifi_start() != ESP_OK) {
        return kFallback;
    }
    wifi_scan_config_t scan{};
    scan.show_hidden = true;
    scan.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    scan.scan_time.active.min = 60;
    scan.scan_time.active.max = 120;
    uint8_t best = kFallback;
    if (esp_wifi_scan_start(&scan, true) == ESP_OK) {
        uint16_t count = 0;
        esp_wifi_scan_get_ap_num(&count);
        int score[3] = {};
        uint16_t fetched = count > 32 ? 32 : count;
        auto* records = fetched ? static_cast<wifi_ap_record_t*>(calloc(fetched, sizeof(wifi_ap_record_t))) : nullptr;
        if (records && esp_wifi_scan_get_ap_records(&fetched, records) == ESP_OK) {
            for (uint16_t i = 0; i < fetched; ++i) {
                // 信号越强干扰越大：-50 dBm 记 5 分，-90 dBm 记 1 分；相邻 4 个信道内都算重叠
                const int weight = records[i].rssi >= -50 ? 5 : records[i].rssi >= -65 ? 3 : records[i].rssi >= -80 ? 2 : 1;
                for (int c = 0; c < 3; ++c) {
                    const int distance = std::abs(static_cast<int>(records[i].primary) - kChannels[c]);
                    if (distance < 5) {
                        score[c] += weight;
                    }
                }
            }
            int best_score = score[1];
            for (int c = 0; c < 3; ++c) {
                if (score[c] < best_score) {
                    best_score = score[c];
                    best = kChannels[c];
                }
            }
        } else {
            esp_wifi_clear_ap_list();
        }
        free(records);
    }
    esp_wifi_stop();
    return best;
}

WifiApStartResult WifiRadio::StartHotspot(const WifiHotspotConfig& hotspot, uint8_t* channel_out) {
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t ssid_len = hotspot.ssid ? std::strlen(hotspot.ssid) : 0;
    const size_t password_len = hotspot.password ? std::strlen(hotspot.password) : 0;
    if (ssid_len == 0 || ssid_len > 32 || password_len < 8 || password_len > 63 || hotspot.subnet == 0 ||
        sleeping_ || station_setup_) {
        return WifiApStartResult::InitFailed;
    }
    if (stop_pending_ && StopAccessPointLocked(true) != ESP_OK) {
        return WifiApStartResult::StartFailed;
    }
    if (ap_owned_) {
        if (ap_started_) {
            return WifiApStartResult::Ok;
        }
        if (StopAccessPointLocked(true) != ESP_OK) {
            return WifiApStartResult::StartFailed;
        }
    }
    esp_err_t error = esp_netif_init();
    if (error != ESP_OK && error != ESP_ERR_INVALID_STATE) {
        WifiRadioFailure("netif_init", error);
        return WifiApStartResult::InitFailed;
    }
    error = esp_event_loop_create_default();
    if (error != ESP_OK && error != ESP_ERR_INVALID_STATE) {
        WifiRadioFailure("event_loop", error);
        return WifiApStartResult::InitFailed;
    }
    if (!ap_netif_) {
        ap_netif_ = esp_netif_create_default_wifi_ap();
        if (!ap_netif_) {
            WifiRadioFailure("ap_netif", ESP_ERR_NO_MEM);
            return WifiApStartResult::InitFailed;
        }
    }
    esp_netif_ip_info_t ip{};
    IP4_ADDR(&ip.ip, 192, 168, hotspot.subnet, 1);
    IP4_ADDR(&ip.gw, 192, 168, hotspot.subnet, 1);
    IP4_ADDR(&ip.netmask, 255, 255, 255, 0);
    error = esp_netif_dhcps_stop(ap_netif_);
    if (error != ESP_OK && error != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        WifiRadioFailure("dhcp_stop", error);
        return WifiApStartResult::InitFailed;
    }
    error = esp_netif_set_ip_info(ap_netif_, &ip);
    if (error == ESP_OK) {
        // 热点本身不跑 DNS 服务，必须把上行网络的 DNS 直接下发给电脑
        dhcps_offer_t offer = hotspot.dns_main.addr || hotspot.dns_backup.addr ? OFFER_DNS : 0;
        error = esp_netif_dhcps_option(ap_netif_, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof(offer));
    }
    if (error == ESP_OK) {
        error = esp_netif_dhcps_start(ap_netif_);
    }
    if (error == ESP_OK) {
        error = UpdateDnsLocked(hotspot.dns_main, hotspot.dns_backup);
    }
    if (error != ESP_OK) {
        WifiRadioFailure("dhcp_start", error);
        return WifiApStartResult::InitFailed;
    }
    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) != ESP_OK) {
        wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
        config.nvs_enable = false;
        error = esp_wifi_init(&config);
        if (error != ESP_OK) {
            WifiRadioFailure("driver_init", error);
            return WifiApStartResult::InitFailed;
        }
        driver_owned_ = true;
    } else {
        if ((mode & WIFI_MODE_AP) != 0) {
            return WifiApStartResult::InitFailed;
        }
        previous_mode_ = static_cast<int>(mode);
        WifiStation::GetInstance().PauseForLp();
        station_paused_ = WifiStation::GetInstance().IsLpPaused();
    }
    ap_owned_ = true;
    const uint8_t channel = PickChannelLocked();
    wifi_config_t config{};
    std::memcpy(config.ap.ssid, hotspot.ssid, ssid_len);
    config.ap.ssid_len = static_cast<uint8_t>(ssid_len);
    std::memcpy(config.ap.password, hotspot.password, password_len);
    config.ap.channel = channel;
    config.ap.max_connection = hotspot.max_clients;
    // WPA2/WPA3 混合：老电脑走 WPA2-PSK，新系统（macOS 12+）可用 WPA3-SAE
    config.ap.authmode = WIFI_AUTH_WPA2_WPA3_PSK;
    config.ap.pairwise_cipher = WIFI_CIPHER_TYPE_CCMP;
    config.ap.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    config.ap.pmf_cfg.capable = true;
    config.ap.pmf_cfg.required = false;
    error = esp_wifi_set_mode(WIFI_MODE_AP);
    if (error == ESP_OK) {
        error = esp_wifi_set_config(WIFI_IF_AP, &config);
    }
    std::memset(&config, 0, sizeof(config));  // 不在栈上留密码
    if (error == ESP_OK) {
        error = esp_wifi_start();
    }
    if (error == ESP_OK) {
        error = esp_wifi_set_ps(WIFI_PS_NONE);
    }
    #if BOARD_WIFI_MAX_TX_POWER > 0
    if (error == ESP_OK) {
        error = esp_wifi_set_max_tx_power(BOARD_WIFI_MAX_TX_POWER);
    }
    #endif
    if (error != ESP_OK) {
        WifiRadioFailure("ap_start", error);
        StopAccessPointLocked(true);
        return WifiApStartResult::StartFailed;
    }
    ap_started_ = true;
    if (channel_out) {
        *channel_out = channel;
    }
    ESP_LOGI(TAG, "operation=ap_start result=success channel=%u max_clients=%u", channel, hotspot.max_clients);
    return WifiApStartResult::Ok;
}

esp_err_t WifiRadio::UpdateDnsLocked(esp_ip4_addr_t dns_main, esp_ip4_addr_t dns_backup) {
    const esp_ip4_addr_t servers[] = {dns_main, dns_backup};
    const esp_netif_dns_type_t types[] = {ESP_NETIF_DNS_MAIN, ESP_NETIF_DNS_BACKUP};
    for (int i = 0; i < 2; ++i) {
        esp_netif_dns_info_t dns{};
        dns.ip.type = ESP_IPADDR_TYPE_V4;
        dns.ip.u_addr.ip4 = servers[i];
        const auto error = esp_netif_set_dns_info(ap_netif_, types[i], &dns);
        if (error != ESP_OK) {
            return error;
        }
    }
    return ESP_OK;
}

esp_err_t WifiRadio::UpdateHotspotDns(esp_ip4_addr_t dns_main, esp_ip4_addr_t dns_backup) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ap_started_ || !ap_netif_) {
        return ESP_ERR_INVALID_STATE;
    }
    return UpdateDnsLocked(dns_main, dns_backup);
}

bool WifiRadio::IsAccessPointStarted() {
    std::lock_guard<std::mutex> lock(mutex_);
    return ap_started_;
}

esp_netif_t* WifiRadio::AccessPointNetif() {
    std::lock_guard<std::mutex> lock(mutex_);
    return ap_netif_;
}

esp_err_t WifiRadio::StopAccessPointLocked(bool resume_station) {
    stop_pending_ = true;
    if (ap_owned_) {
        const auto error = esp_wifi_stop();
        if (error != ESP_OK && error != ESP_ERR_WIFI_NOT_STARTED && error != ESP_ERR_WIFI_NOT_INIT) {
            return WifiRadioFailure("ap_stop", error);
        }
        ap_started_ = false;
        if (driver_owned_) {
            const auto error = esp_wifi_deinit();
            if (error != ESP_OK && error != ESP_ERR_WIFI_NOT_INIT) {
                return WifiRadioFailure("driver_deinit", error);
            }
            driver_owned_ = false;
        } else {
            const auto error = esp_wifi_set_mode(static_cast<wifi_mode_t>(previous_mode_));
            if (error != ESP_OK) {
                return WifiRadioFailure("station_mode", error);
            }
        }
        ap_owned_ = false;
    }
    if (station_paused_ && resume_station && !sleeping_ && WifiStation::GetInstance().IsUserEnabled()) {
        const auto error = WifiStation::GetInstance().ResumeFromLp();
        if (error != ESP_OK) {
            return WifiRadioFailure("station_resume", error);
        }
        station_paused_ = false;
    }
    stop_pending_ = false;
    return ESP_OK;
}

esp_err_t WifiRadio::StopAccessPoint(bool resume_station) {
    std::lock_guard<std::mutex> lock(mutex_);
    return StopAccessPointLocked(resume_station);
}

esp_err_t WifiRadio::PauseForSleep(bool standby) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (station_setup_) {
        return ESP_ERR_INVALID_STATE;
    }
    sleeping_ = standby;
    if (stop_pending_) {
        const auto error = StopAccessPointLocked(false);
        if (error != ESP_OK) {
            return error;
        }
    }
    if (ap_owned_) {
        return ESP_ERR_INVALID_STATE;
    }
    WifiStation::GetInstance().PauseForLp();
    return ESP_OK;
}

esp_err_t WifiRadio::ResumeFromSleep() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (station_setup_) {
        return ESP_ERR_INVALID_STATE;
    }
    sleeping_ = false;
    auto& station = WifiStation::GetInstance();
    if (ap_owned_ || !station.IsUserEnabled()) {
        return ESP_OK;
    }
    wifi_mode_t mode = WIFI_MODE_NULL;
    const bool ready = esp_wifi_get_mode(&mode) == ESP_OK;
    if (ready && (mode & WIFI_MODE_AP)) {
        return ESP_OK;
    }
    if (station.IsLpPaused()) {
        const auto error = station.ResumeFromLp();
        if (error != ESP_OK) {
            return station.Start();
        }
        station_paused_ = false;
    } else if (!ready || mode == WIFI_MODE_NULL) {
        return station.Start();
    }
    return ESP_OK;
}

bool WifiRadio::BeginStationSetup() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (station_setup_ || sleeping_ || ap_owned_ || stop_pending_) {
        return false;
    }
    station_setup_ = true;
    return true;
}

void WifiRadio::EndStationSetup() {
    std::lock_guard<std::mutex> lock(mutex_);
    station_setup_ = false;
}

bool WifiRadio::IsStationSetupActive() {
    std::lock_guard<std::mutex> lock(mutex_);
    return station_setup_;
}
