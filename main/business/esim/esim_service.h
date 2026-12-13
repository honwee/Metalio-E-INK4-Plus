#pragma once
// eSIM（外置可插拔 eUICC）管理服务：探测、读配置、启用（切换）、改昵称、切换后自动回滚守护。
// 所有卡操作在 TaskDomain::Network 串行执行，整个 ES10 事务持有 NetworkModemSession；
// 只关闭自己打开的逻辑通道。ICCID/EID 只放内存与本地 NVS，日志只记长度、状态字与结果码。

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "business/esim/esim_euicc.h"

enum class EsimFail : uint8_t {
    None,
    NotCellular,    // 当前不是 4G 模式或无蜂窝硬件
    CellularOff,    // 用户关闭了 4G
    InternalSlot,   // 当前激活的是内置卡槽
    ModemNotReady,  // 模组未实例化或不可通信
    Busy,           // 模组被其他会话占用 / 已有 eSIM 操作在进行
    CallActive,     // 通话中
    NoSim,
    NotEuicc,
    ModemRejected,
    Channel,        // 打开 ISD-R 或 APDU 传输失败
    NotFound,       // 目标配置不存在
    AlreadyEnabled,
    CardRefused,    // 卡返回非零结果码（见 card_code）
    NoPrevious,     // 回滚时没有记录的原配置
    Radio,          // CFUN 重启射频失败
    SaveFailed,     // NVS 写入失败
    BadInput,
    NoMemory,
};

enum class EsimOperation : uint8_t { Probe, Enable, Nickname, Rollback };
enum class EsimProgress : uint8_t { Queued, Reading, Enabling, Offline, Online, Restart };

struct EsimSnapshot {
    std::vector<esim::Domain> domains;  // 每个可用安全域（eSTK.me 可能有 SE0/SE1 两个）
    std::string estk_sku;
    std::string estk_firmware;
    int tried = 0;
};

struct EsimRequest {
    EsimOperation operation = EsimOperation::Probe;
    int aid_index = -1;
    std::string iccid;      // 目标 ICCID（不进日志）
    std::string nickname;
    std::atomic<EsimProgress> progress{EsimProgress::Queued};
    std::atomic<int64_t> reboot_at_us{0};
    std::atomic<bool> completed{false};
    bool ok = false;
    EsimFail fail = EsimFail::None;
    int card_code = -1;     // 卡返回的结果码（enableResult / setNicknameResult）
    int cme = -1;           // 最近一次 +CME ERROR
    uint16_t sw = 0;        // 最近一次异常状态字
    int attempts = 0;       // EnableProfile 实际发送次数（catBusy 重试）
    std::shared_ptr<const EsimSnapshot> snapshot;  // Probe / Nickname 完成后的最新快照
};

using EsimRequestPtr = std::shared_ptr<const EsimRequest>;

/** @brief 读取卡片：探测 ISD-R、EID、版本、空间、配置列表与待发通知数；已有操作进行中返回空 */
EsimRequestPtr EsimSubmitProbe();

/** @brief 启用指定安全域上的配置（refresh=false → 关通道 → CFUN 0/1 → 3.2 s 后重启），并登记回滚 */
EsimRequestPtr EsimSubmitEnable(int aid_index, const std::string& iccid);

/** @brief 修改配置昵称（UTF-8，≤64 字节，空串清除），完成后重读该域的配置列表 */
EsimRequestPtr EsimSubmitNickname(int aid_index, const std::string& iccid, const std::string& nickname);

/** @brief 切回切换前记录的配置（不再登记新的回滚） */
EsimRequestPtr EsimSubmitRollback();

/** @brief 正在进行的操作，页面重建时继续显示进度 */
EsimRequestPtr EsimCurrent();

/** @brief 最近一次成功读取的快照（内存，不落盘） */
std::shared_ptr<const EsimSnapshot> EsimLastSnapshot();

/** @brief 界面入口的快速判断：4G 模式、4G 已开、外置卡槽（最终以卡操作时的实际查询为准） */
bool EsimSlotLooksReady();

/** @brief 失败原因的界面文案（当前语言） */
const char* EsimFailText(EsimFail fail);

/** @brief 失败原因的英文短码（调试通道用） */
const char* EsimFailCode(EsimFail fail);

/** @brief 带卡片结果码的完整失败文案 */
std::string EsimRequestErrorText(const EsimRequest& request);

// ---------- 切换后回滚守护 ----------

enum class EsimGuardState : uint8_t {
    Idle,         // 无待确认的切换
    Watching,     // 切换后重启，等待联网
    Offered,      // 超时未联网，等待用户选择切回或保留
    RollingBack,  // 正在切回
};

constexpr int kEsimGuardSeconds = 120;  // 切换后多少秒内须完成注册并拿到数据

EsimGuardState EsimGuardGetState();

/** @brief Watching 状态下剩余秒数，其余状态为 0 */
int EsimGuardSecondsLeft();

/** @brief 保留当前配置：清除回滚记录 */
void EsimGuardKeep();

/** @brief 是否在超时后不询问直接切回（默认关闭） */
bool EsimAutoRollbackEnabled();

/** @brief 修改「自动切回」开关，异步写入 NVS */
void EsimSetAutoRollback(bool enabled);

/**
 * @brief 设置「超时未联网、可切回」通知；在守护任务中调用，不得阻塞，界面操作须自行投递到 UI 线程
 */
void EsimSetRollbackListener(void (*listener)());

/** @brief 启动时调用：读取回滚记录与开关，有待确认的切换时启动守护任务 */
void EsimServiceInit();
