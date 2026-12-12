#pragma once
#include <cstdint>
#include "sdkconfig.h"

/**
 * Muse 蓝牙配对控制（Link setup v5，components/muse_pair）。
 *
 * MusePairBegin() 起一个配对任务（内部 RAM 栈）：先从 SD 读 SDK token，然后独占 NimBLE、广播、
 * 驱动 muse_pair_poll()，直到成功、取消、超时或设备进入待机，最后释放蓝牙。muse_pair 的全部
 * 宿主回调与事件都在这个任务里执行（凭据落盘也在这里，符合 NVS 的线程规则）。
 * 配对期间持有 StandbyInhibit（不因无操作进待机）与 ForegroundNetwork（保持联网：手机带了
 * 网络信息时要求设备在线）。用户手动进待机时配对任务会自行停止并释放蓝牙。
 *
 * 下面的接口任意任务可调，不阻塞。
 */

enum class MusePairPhase : uint8_t {
    Idle,             // 没有在配对
    Preparing,        // 任务已起：读 SDK token、启动蓝牙
    MissingSdkToken,  // SD 上没有 SDK token 文件，配对没有开始（终态）
    Advertising,      // 广播中，等手机来连
    Connected,        // 手机已连上
    Handshaking,      // 握手中
    AwaitConfirm,     // 等待在设备上确认
    Confirmed,        // 已确认，等手机发凭据
    Succeeded,        // 配对成功，凭据已落盘（终态）
    Failed,           // 配对结束且没有成功，原因见 error（终态）
};

enum class MusePairError : uint8_t {
    None,
    Dismissed,   // 在设备上取消了确认
    Timeout,     // 确认后手机没有在时限内发来凭据，或整个配对超过了时限
    Storage,     // 凭据落盘失败（原凭据保留）
    Offline,     // 手机带了网络，但设备当前不在线
    Bluetooth,   // 蓝牙启动失败
    SdCard,      // 读不了 SD 卡，无法确认 SDK token
    NoMemory,    // 任务创建失败
    Standby,     // 设备进入待机，配对被中止
};

struct MusePairSnapshot {
    MusePairPhase phase = MusePairPhase::Idle;
    MusePairError error = MusePairError::None;  // Failed 时的原因；进行中时为最近一次尝试的失败原因
    bool running = false;          // 配对任务还在（蓝牙可能还没释放）
    bool no_sdk_token_seen = false;  // 协议核心报告过固件没有 SDK token
    uint32_t sequence = 0;         // 每次状态变化递增
    uint32_t stack_free_bytes = 0; // 上一次配对任务结束时栈的历史最小剩余；0 = 还没跑完过
    char device_name[32] = {};     // 实际广播名，如 MuseGadget-1A2B3C；蓝牙启动前为空
    char node_id[40] = {};         // 新配对会用的设备 ID
};

/** @brief 开始配对。已经在配对时返回 true（不重复启动）；任务创建失败返回 false。 */
bool MusePairBegin();

/** @brief 取消配对并释放蓝牙（异步，几百毫秒内完成）；等待确认时手机会收到超时。 */
void MusePairCancel();

/** @brief 屏幕上点了「确认配对」。只在等待确认期间有效。只应由屏幕上的确认按钮调用。 */
bool MusePairConfirm();

/** @brief 屏幕上点了确认界面的「取消」：拒绝这次请求，但继续广播等手机重试。 */
bool MusePairDismiss();

MusePairSnapshot MusePairGetSnapshot();

/** @brief 配对任务是否还在运行（含收尾）。 */
bool MusePairIsActive();

const char* MusePairPhaseName(MusePairPhase phase);
const char* MusePairErrorName(MusePairError error);

/**
 * @brief 登记「进入等待确认」的通知（调试通道用它打印 @pair.pending）。
 * @note 回调在配对任务里执行，必须立刻返回。
 */
void MusePairSetPendingHook(void (*hook)());

#if CONFIG_MUSE_PAIR_BENCH
/** @brief 仅台架构建：模拟一次屏幕确认，供串口调试通道做无人值守测试。 */
bool MusePairSimulatedPress();
#endif
