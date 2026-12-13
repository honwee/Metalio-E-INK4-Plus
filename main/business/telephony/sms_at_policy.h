#pragma once
// 调试通道 AT 透传的白名单与回显脱敏，纯 C++，便于主机单测。
// 规则：只放行查询类与短信配置/读取类命令；回显里的长串数字、号码与短信正文一律不原样输出。

#include <string>

namespace sms {

enum class AtVerdict : unsigned char {
    Allow,
    AllowRateLimited, // AT+CGLA：允许但受每次开机的次数上限约束
    Deny,
};

struct AtCheck {
    AtVerdict verdict = AtVerdict::Deny;
    const char* reason = "";  // 拒绝原因（英文短语，便于脚本判断）
};

/** @brief 检查调试通道要执行的一行 AT 命令 */
AtCheck CheckDebugAt(const std::string& line);

/**
 * @brief 脱敏模组回显：14 位及以上连续数字打码，引号内号码只留首尾，
 *        +CMGL/+CMGR/+CMT/+CDS 之后的 PDU 或正文只给摘要（类型、长度、打码后的发件方），
 *        +CGLA 响应数据打码只留状态字与长度；+CRSM（仅放行读 EF_DIR）回显 AID 原文
 */
std::string RedactAtText(const std::string& command, const std::string& text);

/** @brief 脱敏 URC（同上，不针对具体命令） */
std::string RedactUrc(const std::string& urc);

}  // namespace sms
