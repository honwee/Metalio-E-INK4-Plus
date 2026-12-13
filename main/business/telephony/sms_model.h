#pragma once
// 短信会话的数据模型与长短信拼接逻辑，纯 C++，不依赖 ESP-IDF，便于主机单测。

#include <cstdint>
#include <string>
#include <vector>
#include "sms_pdu.h"

enum class SmsSendState : uint8_t {
    None,    // 收到的短信
    Sending, // 发送中
    Sent,    // 全部分段已被短信中心接收
    Failed,  // 至少一段失败
};

struct SmsMessage {
    uint32_t id = 0;
    bool outgoing = false;
    int64_t timestamp = 0;    // 显示用时间（UTC 秒）：收到的取服务中心时间，发出的取本机时间；未知为 0
    int64_t received_at = 0;  // 本机收到首段的时间（UTC 秒），用于判断长短信是否超时未齐
    std::string text;         // 非拼接短信的正文
    // 长短信：segments 按序号存放，未收到的段为空且 have 对应位为 false
    uint16_t concat_ref = 0;
    uint8_t concat_total = 0; // 0 表示非拼接
    std::vector<std::string> segments;
    std::vector<bool> have;
    bool read = false;
    SmsSendState state = SmsSendState::None;
    uint8_t parts = 0;      // 发出的分段数
    uint8_t parts_sent = 0; // 已成功的分段数
    int error = -1;         // 发送失败时的 +CMS ERROR 码，无则 -1
    std::vector<uint32_t> pdu_hashes; // 收到的各段 PDU 哈希，用于去重
    std::string raw;                  // 非空表示无法解码，保存原始 PDU 供排查
};

enum class SmsMergeResult : uint8_t {
    Added,     // 新增一条
    Merged,    // 并入已有的长短信
    Duplicate, // 同一 PDU 已存过
};

inline constexpr int64_t kSmsConcatWindowS = 24 * 3600;  // 同一引用号的分段在此时间内视为同一条
inline constexpr int64_t kSmsIncompleteAfterS = 120;     // 首段到达后超过此时长仍未齐则标注「不完整」

/**
 * @brief 把一条收到的短信并入会话消息列表
 * @param hash 该 PDU 的哈希（sms::Fnv1a），重复 PDU 不再追加
 * @param now 本机当前 UTC 秒
 * @param next_id 新消息编号，追加后递增
 */
SmsMergeResult SmsMergeIncoming(std::vector<SmsMessage>& messages, const sms::Deliver& deliver, uint32_t hash,
                                int64_t now, uint32_t& next_id);

/** @brief 拼接后的正文；长短信缺失的段以「…」占位 */
std::string SmsMessageText(const SmsMessage& message);

/** @brief 长短信已收到的段数 */
uint8_t SmsMessageSegmentsHave(const SmsMessage& message);

enum class SmsCompleteness : uint8_t {
    Complete,   // 普通短信或长短信已收齐
    Receiving,  // 长短信未齐，仍在等待
    Incomplete, // 长短信超时未齐
};

SmsCompleteness SmsMessageCompleteness(const SmsMessage& message, int64_t now);

/**
 * @brief 会话键：数字号码取末 11 位数字（与联系人匹配规则一致，兼容 +86/+44 前缀），
 *        字母数字发件方取小写字母数字；结果只含 [0-9a-z_]，可直接用作文件名
 */
std::string SmsThreadKey(const std::string& address);
