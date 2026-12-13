#pragma once
// eUICC 探测与 ES10 事务（纯逻辑，便于主机单测）：ISD-R AID 列表、按 AID 读取域信息、启用配置、改昵称。
// 调用方负责持有 NetworkModemSession（整个事务独占模组）以及日志脱敏。

#include <cstdint>
#include <string>
#include <vector>
#include "business/esim/esim_apdu.h"
#include "business/esim/esim_codec.h"

namespace esim {

struct IsdrAid {
    const char* name;   // 厂商名，用于调试回显
    const char* label;  // 界面短标签（eSTK.me 为 SE0/SE1）
    uint8_t aid[16];
    bool estk;          // eSTK.me 系列：命中后继续探测其余 eSTK AID（双安全域）
};

/** @brief ISD-R AID 探测顺序：eSTK.me SE0/SE1 在最前，其后 GSMA 标准与各厂商，eSTK 旧版 AUX 最后 */
const IsdrAid* IsdrAidTable(size_t& count);

struct Domain {
    int aid_index = -1;                 // IsdrAidTable 下标
    std::string eid;                    // 32 位十六进制（不进日志）
    EuiccInfo info;
    std::vector<ProfileInfo> profiles;
    int profiles_error = 0;             // 0 成功；>0 卡返回错误；-1 传输或格式错误
    int notifications = -1;             // 待发通知条数，-1 未读到
};

enum class ScanFail : uint8_t {
    None,
    NoSim,          // AT+CPIN? 报告未插卡
    NotEuicc,       // 模组能开 USIM 通道但所有 ISD-R AID 都选不中，或选中后读不到 EID
    ModemRejected,  // 连 USIM 通道也打不开：模组不支持或拒绝逻辑通道
};

struct ScanResult {
    std::vector<Domain> domains;
    ScanFail fail = ScanFail::None;
    int last_cme = -1;            // 最后一次失败的 +CME ERROR 码
    uint16_t last_sw = 0;         // 最后一次失败的状态字
    int tried = 0;                // 尝试过的 AID 数
    std::string estk_sku;         // eSTK.me 产品名（产品 AID 查询，失败为空）
    std::string estk_firmware;    // eSTK.me 固件版本
};

using SleepFn = void (*)(uint32_t ms);

/** @brief 发送一条 ES10 请求（STORE DATA 分块），响应须为 9000 */
bool Es10Call(ApduChannel& channel, const Bytes& request, Bytes& response);

/** @brief 在已打开的 ISD-R 通道上读取 EID（必需）以及版本、空间、配置列表、待发通知数（尽力而为） */
bool ReadDomain(ApduChannel& channel, Domain& domain);

/** @brief 只重读配置列表；返回值同 Domain::profiles_error */
int ReadProfiles(ApduChannel& channel, std::vector<ProfileInfo>& profiles);

/**
 * @brief 依次尝试 ISD-R AID，读出所有可用安全域（按 EID 去重）
 * @note 普通 eUICC 命中首个 AID 即停止；eSTK.me 命中后继续探测其余 eSTK AID。
 */
ScanResult Scan(AtPort& port);

/**
 * @brief 在已打开的 ISD-R 通道上启用配置（refreshFlag=false），catBusy 时间隔 800 ms 重试最多 3 次
 * @param attempts 输出实际发送次数
 * @return 卡返回的 enableResult；传输或格式错误返回 -1
 */
int EnableProfileWithRetry(ApduChannel& channel, const Bytes& iccid_bcd, SleepFn sleep, int& attempts);

/** @brief 在已打开的 ISD-R 通道上改昵称，返回 setNicknameResult；传输或格式错误返回 -1 */
int SetNickname(ApduChannel& channel, const Bytes& iccid_bcd, const std::string& nickname);

/** @brief 打开指定下标的 ISD-R（AT+CCHO） */
bool OpenIsdr(ApduChannel& channel, int aid_index);

}  // namespace esim
