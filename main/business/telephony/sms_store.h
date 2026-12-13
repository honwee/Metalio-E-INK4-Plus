#pragma once
// 短信本地存储：SD 卡 metalio/e-ink/sms/ 下按会话（对方号码）分文件保存 JSON，另有 index.json 汇总。
// 写操作只在短信工作任务里执行；快照读取可在任意任务（含 UI 线程）进行。
// 日志只记录计数与结果，不记录号码、正文与路径。

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "sms_model.h"

struct SmsThreadSummary {
    std::string key;      // 会话键，见 SmsThreadKey
    std::string address;  // 对方号码或字母数字名称（最近一条使用的写法）
    int64_t last_time = 0;     // 最近一条的显示时间（UTC 秒，未知为 0）
    uint32_t order = 0;        // 最近更新的顺序号，越大越新（不依赖系统时间）
    std::string preview;       // 最近一条的摘要
    uint16_t unread = 0;
    uint16_t count = 0;
    bool last_outgoing = false;
    SmsSendState last_state = SmsSendState::None;
};

using SmsThreadList = std::shared_ptr<const std::vector<SmsThreadSummary>>;
using SmsMessageList = std::shared_ptr<const std::vector<SmsMessage>>;

enum class SmsStoreResult : uint8_t {
    Added,     // 已落盘的新短信或新分段
    Duplicate, // 已存过（重复读取），可视同已落盘
    Failed,    // 写入失败，调用方不得删除模组上的副本
};

// ---- 仅短信工作任务调用 ----

/** @brief 读取会话索引；索引缺失或损坏时扫描会话文件重建。SD 不可用返回 false */
bool SmsStoreLoadIndex();

/** @brief 存入一条收到的短信（或长短信的一段），落盘成功后才返回 Added / Duplicate */
SmsStoreResult SmsStoreAppendIncoming(const sms::Deliver& deliver, uint32_t pdu_hash, int64_t now);

/** @brief 存入一条无法解码的短信（保留原始 PDU 便于日后排查） */
SmsStoreResult SmsStoreAppendUndecodable(const std::string& pdu, uint32_t pdu_hash, int64_t now);

/** @brief 记一条发出的短信（状态为发送中），返回会话键与消息编号 */
bool SmsStoreAppendOutgoing(const std::string& address, const std::string& text, uint8_t parts, int64_t now,
                            std::string& key, uint32_t& id);

/** @brief 更新发出短信的状态 */
bool SmsStoreUpdateOutgoing(const std::string& key, uint32_t id, SmsSendState state, uint8_t parts_sent, int error);

/** @brief 把会话标为已读 */
bool SmsStoreMarkRead(const std::string& key);

/** @brief 删除整个会话 */
bool SmsStoreDeleteThread(const std::string& key);

/** @brief 载入会话内容到「当前打开的会话」快照 */
bool SmsStoreOpenThread(const std::string& key);

/** @brief 关闭当前会话快照，释放内存 */
void SmsStoreCloseThread();

// ---- 任意任务 ----

bool SmsStoreIndexLoaded();
SmsThreadList SmsStoreThreads();
uint32_t SmsStoreVersion();  // 会话列表或当前会话内容变化时递增
SmsMessageList SmsStoreOpenMessages(std::string* key = nullptr);
uint32_t SmsStoreUnreadTotal();
