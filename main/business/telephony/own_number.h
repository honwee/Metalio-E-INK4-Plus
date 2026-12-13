#pragma once
// 本机号码：优先 AT+CNUM 读 SIM 上的 MSISDN；很多卡没存（结果为空），此时用手动填写的号码。
// 手动号码存 NVS，按当前 ICCID（只存其哈希）绑定：换卡后不显示旧号码。
// 号码属敏感信息：本模块不写日志，调用方也不得记录号码。

#include <cstdint>
#include <string>

enum class OwnNumberSource : uint8_t {
    Unknown,  // 读不到
    Sim,      // AT+CNUM
    Manual,   // 手动填写（与当前 ICCID 匹配）
};

struct OwnNumberSnapshot {
    uint32_t sequence = 0;      // 每次读取或保存完成时递增，界面据此刷新
    bool loading = false;       // 正在读取
    bool sim_known = false;     // 已读到 ICCID（手动填写需要它来绑定）
    OwnNumberSource source = OwnNumberSource::Unknown;
    std::string number;         // 规范化号码（国际号码以 + 开头），未知为空
    std::string country_code;   // 由 ICCID 推断的国家码（不带 +），未知为空
};

enum class OwnNumberSave : uint8_t {
    Queued,   // 已交给后台保存
    Invalid,  // 号码格式不对
    NoSim,    // 还没读到 ICCID
    Busy,     // 后台任务不可用
};

/** @brief 异步重新读取：ICCID、AT+CNUM 与手动号码（在联网任务里执行） */
void OwnNumberRefresh();

/** @brief 当前快照（不阻塞） */
OwnNumberSnapshot OwnNumberGet();

/** @brief 保存手动填写的号码（空串表示清除），绑定当前 ICCID；异步写 NVS */
OwnNumberSave OwnNumberSetManual(const std::string& input);
