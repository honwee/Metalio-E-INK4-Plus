#pragma once
#include <cstdint>
#include <string>
#include "business/vowifi/vowifi_core.h"
#include "business/vowifi/vowifi_session.h"

/**
 * VoWiFi「远程 SIM」设备端执行器服务：VoWiFi 协议栈（IKEv2/IMS/SIP）跑在服务器上，本机只在服务器需要时
 * 用 SIM 完成 AKA 鉴权（AUTHENTICATE）与少量只读查询。
 *
 * 线程模型：常驻任务 vowifi（内部 RAM 栈）独占一条 WSS 连接，单线程按序执行请求；每条 AT 前临时取得
 * NetworkModemSession（与短信、eSIM 等互斥，不跨请求持有），只关闭本会话自己打开的逻辑通道。
 *
 * 配置：SD 上 metalio/e-ink/settings/vowifi.txt（第一行设备 ID，第二行令牌，可选第三行 wss:// 地址）；
 *       令牌只用于本地 HMAC，不发送、不进日志。设置里的开关存 NVS（默认开），没有 vowifi.txt 时不连接。
 *
 * 连接条件：开关打开、配置有效、当前为 4G 模式且 4G 已开启并联网（SIM 在 4G 模组里，Wi-Fi 模式下拿不到卡）。
 * 待机：「待机时保持信号」生效时保持连接（中继心跳经模组唤醒设备应答）；否则进入待机即断开，唤醒后重连。
 */

enum class VowifiConfigState : uint8_t { Unknown, Missing, Invalid, NoSd, Ok };

enum class VowifiLinkState : uint8_t {
    Disabled,      // 开关关闭
    NoConfig,      // 没有或读不了 vowifi.txt
    NeedCellular,  // 不是 4G 模式或 4G 已关闭
    WaitNetwork,   // 4G 还没联网
    Standby,       // 待机且未保持信号：已断开
    Connecting,    // 建立 TLS / WebSocket
    Handshaking,   // 双向 HMAC 握手中
    Connected,     // 已连接中继
    Backoff,       // 失败后退避等待
};

struct VowifiRecent {
    vowifi::Class cls = vowifi::Class::None;
    bool ok = false;
    bool has_sw = false;
    uint16_t sw = 0;
    uint32_t ms = 0;
    const char* err = "";
};

struct VowifiSnapshot {
    uint32_t sequence = 0;  // 任一字段变化时递增，界面据此刷新
    bool enabled = true;
    VowifiConfigState config = VowifiConfigState::Unknown;
    VowifiLinkState link = VowifiLinkState::Disabled;
    vowifi::SessionEnd last_end = vowifi::SessionEnd::None;  // 最近一次会话（或建连）的结束原因
    bool handshake_ok = false;      // 最近一次握手是否通过（中继签名已校验）
    int64_t connected_epoch = 0;    // 本次连接建立时间（Unix 秒，未对时为 0）
    int64_t connected_us = 0;       // 本次连接建立时刻（esp_timer）
    uint32_t connects = 0;          // 本次开机成功连接次数
    uint32_t auth_failures = 0;     // 握手被拒或中继签名不符的次数
    int64_t next_attempt_us = 0;    // 退避结束时刻
    uint32_t backoff_s = 0;
    uint32_t open_channels = 0;     // 本会话当前打开的逻辑通道数（>0 通常表示一次鉴权正在进行）
    bool auth_pending = false;      // AUTHENTICATE 已发、等服务器续取
    uint32_t auth_count = 0;        // 本次开机累计 AUTHENTICATE 次数
    uint32_t requests = 0;          // 本次开机累计请求数
    vowifi::AuthTracker::Last last_auth;
    int64_t last_auth_epoch = 0;    // 最近一次鉴权结果的时间（Unix 秒）
    std::string server_state;       // 中继下发的服务器 VoWiFi 摘要（registered 等），没有为空
    VowifiRecent recent[5];         // 最近 5 次请求（新的在前）
    int recent_count = 0;
    uint32_t stack_free = 0;        // 任务栈剩余最小值（字节），调试用
};

/** @brief 读取开关并启动常驻任务（只在有蜂窝硬件的板上） */
void VowifiServiceInit();

VowifiSnapshot VowifiGetSnapshot();

/** @brief 「待机时保持信号」此刻是否让执行器在待机中保持连接（供界面说明） */
bool VowifiKeepsInStandby();

bool VowifiIsEnabled();
/** @brief 设置开关并异步保存；关闭立即断开且不再重连 */
void VowifiSetEnabled(bool enabled);

/** @brief 断开当前连接（若有）、清零退避并重读 vowifi.txt 后立即重连 */
void VowifiReconnect();

/** @brief /sdcard/metalio/e-ink/settings/vowifi.txt */
const char* VowifiConfigPath();

const char* VowifiLinkName(VowifiLinkState state);
const char* VowifiConfigName(VowifiConfigState state);
