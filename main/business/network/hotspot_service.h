#pragma once

#include <cstdint>
#include <string>

// 个人热点：设备开 Wi-Fi 热点（WPA2/WPA3），把 4G 上行通过 NAPT 分享给电脑。
// 只在「4G 模式」可用（Wi-Fi 与 4G 由板级二选一、切换要重启；4G 模式下 Wi-Fi 射频空闲，热点独占）。
// 配置（网络名、密码、自动关闭）存 NVS 命名空间 "hotspot"；密码只在界面显示，不写日志、不经调试通道输出。
// 开启期间持有 StandbyInhibit + ForegroundNetwork：不进入待机（浅睡会断开热点），4G 不因空闲被暂停，不干预功放；
// 前光按无操作待机时长自动熄灭（墨水屏内容保持），有操作即恢复。

enum class HotspotState : uint8_t {
    Off,       // 已关闭
    Starting,  // 正在开启
    On,        // 已开启
    Stopping,  // 正在关闭
};

enum class HotspotResult : uint8_t {
    Ok,
    Unsupported,      // 无 4G 硬件或海外版
    NotCellularMode,  // 当前是 Wi-Fi 联网模式
    CellularOff,      // 4G 已被用户关闭
    NoUplink,         // 4G 尚未连上网络
    Busy,             // 正在开启或关闭，或后台队列已满
    StartFailed,      // Wi-Fi 热点启动失败
    NatFailed,        // 地址转换开启失败
    InvalidSsid,      // 网络名为空或超过 32 字节
    InvalidPassword,  // 密码不是 8–63 个可打印 ASCII 字符
    SaveFailed,       // 保存配置失败
};

/** @brief 无设备连接时自动关闭的可选时长（分钟），0 表示从不。 */
inline constexpr int kHotspotAutoOffOptions[] = {0, 10, 30};
inline constexpr int kHotspotAutoOffDefault = 10;
inline constexpr int kHotspotMaxClients = 4;

struct HotspotSnapshot {
    HotspotState state = HotspotState::Off;
    HotspotResult last_error = HotspotResult::Ok;  // 最近一次开启失败或自动关闭以外的错误
    bool auto_closed = false;                      // 上次是因无设备连接自动关闭
    std::string ssid;
    std::string password;   // 仅供界面显示，空表示尚未生成（首次开启时生成）
    int auto_off_minutes = kHotspotAutoOffDefault;
    int clients = 0;
    uint64_t uplink_bytes = 0;    // 电脑上传（经热点发出）
    uint64_t downlink_bytes = 0;  // 电脑下载
    uint8_t channel = 0;
    int idle_off_seconds = -1;    // 无设备时距自动关闭的秒数，-1 表示不倒计时
    uint32_t revision = 0;        // 状态或配置变化时递增，界面据此重绘
};

/** @brief 启动时在主任务（内部 RAM 栈）读取热点配置。 */
void HotspotServiceInit();

/** @brief 设备是否具备个人热点能力（国内版且确认有 4G 硬件）。 */
bool HotspotSupported();

/** @brief 不阻塞地检查上行条件（模式、4G 开关、是否已联网），供界面给出提示。 */
HotspotResult HotspotCheckUplink();

/** @brief 异步开启或关闭热点；开启前先检查上行，失败原因直接返回，成功只表示已排队。 */
HotspotResult HotspotSetEnabled(bool enabled);

/** @brief 热点正在开启或已开启。 */
bool HotspotIsActive();

/** @brief 读取界面展示用的状态快照（含密码，调用方不得记录日志）。 */
HotspotSnapshot HotspotGetSnapshot();

/** @brief 只读状态版本号，便宜，供轮询判断是否需要取完整快照。 */
uint32_t HotspotRevision();

/** @brief 校验网络名与密码（不保存）；密码为空表示不修改。 */
HotspotResult HotspotValidate(const std::string& ssid, const std::string& password);

/** @brief 校验并异步保存网络名与密码（密码为空表示保留原密码）；热点开启中会用新配置重启热点（已连接设备需重连）。 */
HotspotResult HotspotSetCredentials(const std::string& ssid, const std::string& password);

/** @brief 设置无设备连接自动关闭时长（取值见 kHotspotAutoOffOptions），异步保存。 */
HotspotResult HotspotSetAutoOffMinutes(int minutes);

/** @brief 热点开启期间立即熄灭前光（电源键短按时代替待机），有操作即恢复；未开启时返回 false。 */
bool HotspotScreenOff();
