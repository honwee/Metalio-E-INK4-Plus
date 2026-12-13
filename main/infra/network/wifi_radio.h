#pragma once
#include <cstdint>
#include <mutex>
#include <esp_err.h>
#include <esp_netif.h>

enum class WifiApStartResult {
    Ok,           // 热点已启动
    InitFailed,   // 初始化或占用条件不满足
    StartFailed,  // 配置或启动失败，已尝试恢复
};

/** @brief 个人热点参数；字符串只在调用期间读取，密码不写日志。 */
struct WifiHotspotConfig {
    const char* ssid = nullptr;      // 1–32 字节
    const char* password = nullptr;  // 8–63 个可打印 ASCII 字符（WPA2/WPA3 混合）
    uint8_t max_clients = 4;         // 最多同时连接的设备数
    uint8_t subnet = 43;             // 热点地址 192.168.<subnet>.1/24
    esp_ip4_addr_t dns_main{};       // DHCP 下发的首选 DNS，0 表示不下发
    esp_ip4_addr_t dns_backup{};     // DHCP 下发的备用 DNS，0 表示不下发
};

/** @brief 协调个人热点与低功耗的射频占用，不持有热点业务状态。 */
class WifiRadio {
public:
    /** @brief 获取公共射频协调器。 */
    static WifiRadio& GetInstance();

    /**
     * @brief 暂停 STA 后启动 WPA2/WPA3 个人热点；失败时恢复进入前的状态
     * @param channel_out 非空时返回实际使用的信道（启动前扫描周边网络自动挑选 1/6/11）
     * @note 不要求 Wi-Fi 用户开关打开（4G 模式下 Wi-Fi 驱动由本协调器临时初始化）。
     */
    WifiApStartResult StartHotspot(const WifiHotspotConfig& config, uint8_t* channel_out = nullptr);

    /** @brief 热点运行中重设 DHCP 下发的 DNS（上行网络重连后 DNS 可能变化），已连接设备在续租时生效。 */
    esp_err_t UpdateHotspotDns(esp_ip4_addr_t dns_main, esp_ip4_addr_t dns_backup);

    /** @brief 停止所拥有的热点；按用户开关及休眠状态决定是否恢复 STA。 */
    esp_err_t StopAccessPoint(bool resume_station);

    /** @brief 热点是否已完成启动。 */
    bool IsAccessPointStarted();

    /** @brief 热点网卡（创建后固定复用，不随热点停止销毁）；尚未创建时为空。 */
    esp_netif_t* AccessPointNetif();

    /** @brief 暂停 STA；standby 为 true 时同时阻止新热点，活动热点须由业务先收尾。 */
    esp_err_t PauseForSleep(bool standby = true);

    /** @brief 解除休眠限制并恢复用户允许的 STA，不中断活动热点。 */
    esp_err_t ResumeFromSleep();

    /** @brief 预留手动STA配网占用；热点或休眠占用期间拒绝接纳。 */
    bool BeginStationSetup();

    /** @brief 配网驱动完成收尾后归还占用。 */
    void EndStationSetup();

    /** @brief 查询STA是否由配网能力管理，其他入口不得启动或暂停该驱动。 */
    bool IsStationSetupActive();

private:
    WifiRadio() = default;
    esp_err_t StopAccessPointLocked(bool resume_station);
    uint8_t PickChannelLocked();
    esp_err_t UpdateDnsLocked(esp_ip4_addr_t dns_main, esp_ip4_addr_t dns_backup);
    std::mutex mutex_;                 // 串行化热点与休眠切换
    esp_netif_t* ap_netif_ = nullptr;  // 固定复用的热点接口
    int previous_mode_ = 0;            // 借用驱动时恢复原模式
    bool driver_owned_ = false;        // 驱动由协调器初始化
    bool station_paused_ = false;      // 进入热点时保留的 STA 恢复责任
    bool ap_owned_ = false;            // 已开始热点配置，包括未完成启动的情况
    bool stop_pending_ = false;        // 业务已要求释放，失败时由恢复入口继续收尾
    bool ap_started_ = false;          // 热点已完成启动
    bool sleeping_ = false;            // 休眠期间拒绝启动热点
    bool station_setup_ = false;       // 手动配网期间阻止其他入口操作所借用的驱动
};
