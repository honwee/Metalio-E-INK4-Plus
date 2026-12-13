/*
 * 低功耗策略：活动位 + 用户无操作计时 → 单点评估 → power_hw 原子执行。
 * 业务直接 PowerPolicy::GetInstance()；勿经 Board 转发。
 *
 * 档位摘要：Full=电话/BT；NetActive=满频保网（PA 另算）；
 * AppIdle=暂停网络 + 允许CPU按活跃/空闲状态调频；断网前可暂留 NetActive（30/60/120s 或永不）。
 * PA：Full（电话/BT）、Speaking、音频测试或 LocalPlayback；Connecting/Listening 保网但不拉 PA。
 * 翻译页 UiKeepNet 不参与 PA_en。
 * StandbyInhibit / UsbVirtualDisk：禁无操作进待机，不硬占网、不拉 PA。
 */
#pragma once

#include <cstdint>
#include <esp_err.h>
#include "config.h"
#include "sysmgmt/device_state.h"
#include "boards/common/input/input.h"

class Board;

static_assert(BOARD_IDLE_TO_STANDBY_SECONDS > 0, "无操作待机时长须大于零");

inline constexpr int kPowerPolicyNetGraceOptionsSec[] = BOARD_NET_GRACE_OPTIONS_SECONDS;
inline constexpr int kPowerPolicyNetGraceSecDefault = BOARD_NET_GRACE_SECONDS;
inline constexpr int kPowerPolicyStandbyOffOptionsSec[] = BOARD_STANDBY_OFF_OPTIONS_SECONDS;
inline constexpr int kPowerPolicyStandbyOffSecDefault = BOARD_STANDBY_OFF_SECONDS;

static_assert([] {
    bool has_default = false;
    for (int sec : kPowerPolicyNetGraceOptionsSec) {
        if (sec < 0) {
            return false;
        }
        has_default |= sec == kPowerPolicyNetGraceSecDefault;
    }
    return has_default;
}(), "空闲保网档位须非负且包含默认值");

static_assert([] {
    bool has_default = false;
    for (int sec : kPowerPolicyStandbyOffOptionsSec) {
        if (sec <= 0) {
            return false;
        }
        has_default |= sec == kPowerPolicyStandbyOffSecDefault;
    }
    return has_default;
}(), "自动关机档位须为正数且包含默认值");

/** 业务向电源策略声明的活动需求（可叠加） */
enum class PowerNeed : uint8_t {
    PhoneCall = 0,      // 蜂窝通话：满功率 + PA
    BtAudio,            // BT 通话/音频：满功率 + PA
    AudioSession,       // 前台语音通道（原百问；暂无持有者，留给 Muse 对话）：待命 NetActive
    LocalMic,           // 本地录音/实时翻译采麦：硬占网，不驱动 PA
    OtaDownload,        // OTA/短时 HTTP/云同步：硬占网；持有期间不计无操作进待机
    UiKeepNet,          // 页面及热点保网满频；本页不参与 PA_en
    UsbVirtualDisk,     // 虚拟 U 盘启用：不计无操作进待机（不硬占网）
    StandbyInhibit,     // 产测老化等：禁止无操作进待机；不硬占网、不驱动 PA（PA 仍靠 DeviceState）
    PeripheralReset,    // 共享电源复位：保持活动、保网，强制关闭 PA
    ForegroundNetwork,  // 前台联网页面及其查询：软保网，不刷新无操作计时，不干预 PA
    AudioTesting,       // 录音及老化测试：保持性能与PA，不覆盖整机和会话状态
    LocalPlayback,      // 本地音频播放：保持功放，不要求联网
    kCount
};

enum class PowerCpuMode : uint8_t {
    Performance = 0, // 性能模式
    Normal,          // 正常模式
    Saving,          // 省电模式
};

enum class PowerCpuState : uint8_t {
    Special = 0, // 特定场景，优先使用板级最高频率
    Active,      // 输入交互或尚未结束的界面工作
    Idle,        // 无工作引用且活动保持时间已结束
};

/** 「待机时保持信号」退回官方行为（待机关模组）的原因；本次开机内有效，重新打开开关即清除 */
enum class StandbyKeepCellFallback : uint8_t {
    None = 0,    // 未退回
    WakeConfig,  // 浅睡唤醒源（模组握手线 SRDY）配置失败
    WakeStorm,   // 模组唤醒过于频繁（多半是持续的数据流量），为保电量退回
    LinkBusy,    // 模组串口链路长时间不空闲，无法安全浅睡
};

/** 最近一次（或进行中的）待机会话的功耗统计，供调试命令 power_current 在真机对比开关两种模式 */
struct StandbyPowerStats {
    bool valid = false;            // 至少进过一次浅睡循环
    bool active = false;           // 仍在待机中
    bool keep_cellular = false;    // 本次待机是否保持蜂窝（退回后为 false）
    int64_t duration_ms = 0;       // 浅睡循环时长
    uint32_t slices = 0;           // 进入浅睡的片数
    uint32_t timer_wakes = 0;      // 定时唤醒
    uint32_t key_wakes = 0;        // 共享 INT / BOOT 唤醒（按键、方向中断）
    uint32_t modem_wakes = 0;      // 模组握手线唤醒
    uint32_t aborted = 0;          // 入睡被取消（含模组忙）
    int capacity_start_mah = -1;   // 进浅睡循环时的剩余容量，未知 -1
    int capacity_end_mah = -1;     // 结束（或最近一次采样）时的剩余容量
    int avg_current_sum_ma = 0;    // 定时唤醒瞬间读到的 AverageCurrent 之和
    uint32_t avg_current_samples = 0;
};

class PowerPolicy {
public:
    /**
     * @brief 获取电源策略单例
     */
    static PowerPolicy& GetInstance();

    /**
     * @brief 板构造末尾注册 Board，并启动评估定时器
     * @param board 当前板实例
     */
    void Init(Board* board);

    /**
     * @brief 声明一项活动需求（可重入计数）
     * @param need 需求类型
     */
    void Acquire(PowerNeed need);

    /**
     * @brief 释放一项活动需求
     * @param need 需求类型
     */
    void Release(PowerNeed need);

    /** @brief 前台联网页面或其请求是否尚未归还引用，供待机任务等待收尾 */
    bool HasForegroundNetworkWork() const;

    /** @brief 查询尚未完成的联网、射频及共享电源动作，供待机排空。 */
    bool HasPendingHardwareWork() const;

    /**
     * @brief 同步设备业务态（聆听/升级等驱动硬占网）
     * @param state 当前 DeviceState
     */
    void NotifyDeviceState(DeviceState state);

    /**
     * @brief 触摸/按键：重置无操作计时；待机 settle 期内点屏则取消浅睡
     */
    void NotifyUserActivity();

    /** @brief 最近一次用户操作（触摸/按键）的 esp_timer 时间戳，微秒；尚无记录时为 0 */
    int64_t GetLastUserActivityUs() const;

    /** 触摸芯片是否已深睡（待机 LP）；touch_feed 须跳过 I2C 读以免刷屏报错 */
    bool IsTouchAsleep() const;

    /**
     * @brief 请求立即重算电源档位
     */
    void RequestReevaluate();

    /**
     * @brief 待机 Overlay 已关闭：清待机请求并重算
     */
    void OnStandbyOverlayDismissed();

    /**
     * @brief POWER 长按或待机超时：走硬关机（内部调 power_hw）
     */
    void RequestPowerOff();

    /** @brief 关机准备失败后恢复触摸和策略状态，允许用户重试。 */
    void OnPowerOffFailed();

    /** @brief 读取用户选择的 CPU 模式。 */
    PowerCpuMode GetCpuMode() const;

    /** @brief 设置 CPU 模式并异步保存，非法值恢复板级默认模式。 */
    void SetCpuMode(PowerCpuMode mode);

    /** @brief 登记一次实际界面活动，不修改网络无操作计时。 */
    void NotifyCpuActivity();

    /** @brief 更新触摸按住状态，仅在边沿改变占用；由采样任务调用，不用于 ISR。 */
    void NotifyTouchPressed(bool pressed);

    /** @brief 更新一个实体按键的占用；松开和采样取消均须归还，不用于 ISR。 */
    void NotifyKeyActivity(InputKey key, InputAction action);

    /**
     * @brief 申请持续CPU工作引用并同步调频，不用于ISR。
     * @param state 活跃或特定场景
     * @param acquired 返回是否取得引用；即使调频失败，取得的引用仍须归还
     * @return ESP_OK表示目标频率已应用，其他值表示申请或调频失败
     */
    esp_err_t AcquireCpuWork(PowerCpuState state, bool& acquired);

    /** @brief 归还持续工作引用；取消异步工作后须等待实际结束再归还。 */
    void ReleaseCpuWork(PowerCpuState state);

    /**
     * @brief 无保网需求后仍保持联网的时长（秒）
     * @return 板级配置中的秒数，0表示永不因空闲断网
     */
    int GetNetGraceSec() const;

    /**
     * @brief 设置断网前暂留时长并写入 NVS
     * @param sec 仅接受板级配置的档位，其它值归一为板级默认值；0不影响待机停网
     */
    void SetNetGraceSec(int sec);

    /** @brief 获取待机累计自动关机时长，单位秒 */
    int GetStandbyToShutdownSec() const;

    /** @brief 设置自动关机时长并异步保存，接受板级配置的档位，其他值恢复板级默认值 */
    void SetStandbyToShutdownSec(int sec);

    /** @brief 用户设置「待机时保持信号」（默认关） */
    bool GetStandbyKeepCellular() const;

    /** @brief 修改「待机时保持信号」并异步保存；同时清除上次的退回原因 */
    void SetStandbyKeepCellular(bool on);

    /**
     * @brief 此刻待机（及空闲断网档）是否保持蜂窝：设置打开、本板支持、当前为 4G 且用户开着蜂窝、本次开机未退回
     * @note 不取策略锁，可在持锁路径调用。
     */
    bool StandbyKeepsCellular() const;

    /** @brief 本次开机「待机时保持信号」是否已退回官方行为及原因 */
    StandbyKeepCellFallback GetStandbyKeepCellularFallback() const;

    /** @brief 待机任务报告退回官方行为（关模组），并重算档位让策略按官方行为停网（由策略节拍执行） */
    void ReportStandbyKeepCellularFallback(StandbyKeepCellFallback reason);

    /** @brief 最近一次待机会话的功耗统计快照 */
    StandbyPowerStats GetStandbyPowerStats() const;

    /**
     * @brief 电源键短按进待机：跳过断网暂留
     */
    void PreparePowerKeyStandby();

private:
    PowerPolicy() = default;
    PowerPolicy(const PowerPolicy&) = delete;
    PowerPolicy& operator=(const PowerPolicy&) = delete;
};

/**
 * @brief RAII 持有 PowerNeed；须在 vTaskDelete 前离开作用域以 Release
 */
class PowerNeedHold {
public:
    explicit PowerNeedHold(PowerNeed need) : need_(need) {
        PowerPolicy::GetInstance().Acquire(need_);
    }
    ~PowerNeedHold() {
        PowerPolicy::GetInstance().Release(need_);
    }
    PowerNeedHold(const PowerNeedHold&) = delete;
    PowerNeedHold& operator=(const PowerNeedHold&) = delete;

private:
    PowerNeed need_;
};

/** @brief 在当前作用域持有 CPU 工作需求，须在删除任务前离开作用域。 */
class PowerCpuWorkHold {
public:
    /** @brief 申请活跃或特定场景引用，调频失败时仍保持工作需求以供重试。 */
    explicit PowerCpuWorkHold(PowerCpuState state = PowerCpuState::Active)
        : state_(state), ready_(PowerPolicy::GetInstance().AcquireCpuWork(state, acquired_) == ESP_OK) {}

    /** @brief 归还成功申请的工作引用。 */
    ~PowerCpuWorkHold() {
        if (acquired_) {
            PowerPolicy::GetInstance().ReleaseCpuWork(state_);
        }
    }

    /** @brief 查询目标频率是否已成功应用，物理刷屏前必须检查。 */
    bool IsReady() const { return ready_; }

    PowerCpuWorkHold(const PowerCpuWorkHold&) = delete;
    PowerCpuWorkHold& operator=(const PowerCpuWorkHold&) = delete;

private:
    PowerCpuState state_;
    bool acquired_ = false;
    bool ready_;
};
