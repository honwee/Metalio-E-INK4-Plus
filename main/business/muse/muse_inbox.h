#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

/**
 * Muse 推送收件箱：最近 30 条消息，持久化到 SD 的 metalio/e-ink/muse/inbox.json。
 * SD 不在或不可写时退化为仅内存（下次有新消息时再尝试读卡并合并）。
 * 所有接口任意任务可调，不阻塞在存储上；读写文件在 TaskDomain::Storage 里做。
 */

inline constexpr size_t kMuseInboxCapacity = 30;       // 保留的消息条数
inline constexpr size_t kMuseTextMaxBytes = 8192;      // 正文上限（UTF-8 字节），超过则拒绝
inline constexpr size_t kMuseTitleMaxBytes = 120;      // 标题上限，超过则截断
inline constexpr size_t kMuseSourceMaxBytes = 60;      // 来源上限，超过则截断
inline constexpr int64_t kMuseMinValidEpoch = 1704067200;  // 2024-01-01，早于此视为未对时

struct MuseMessage {
    uint32_t id = 0;          // 本机唯一，递增
    int64_t received_at = 0;  // 到达时的本地时钟（Unix 秒）；未对时为 0
    bool read = false;
    bool urgent = false;
    uint32_t brief_id = 0;    // 非 0：这条记录对应一期结构化简报（见 muse_briefs.h），text 是它的纯文本形式
    std::string title;
    std::string source;
    std::string text;
};

using MuseMessagePtr = std::shared_ptr<const MuseMessage>;
using MuseInboxList = std::shared_ptr<const std::vector<MuseMessagePtr>>;  // 最新的在前，内容不可变

enum class MuseInboxAddResult : uint8_t {
    Ok,
    EmptyText,
    TextTooLong,
    NoMemory,
};

/** @brief 开机后调用一次：请求后台从 SD 读入历史消息。 */
void MuseInboxInit();

/**
 * @brief 存入一条推送并通知界面；ink.push 与调试通道的本地注入都走这里。
 * @param id 非空时写入新消息的 id
 * @param brief_id 非 0 表示这条记录对应一期简报：历史里显示为一条，点开进入简报视图
 */
MuseInboxAddResult MuseInboxAdd(const char* title, const char* source, const char* text, bool urgent,
                                uint32_t* id = nullptr, uint32_t brief_id = 0);

/** @brief 只读快照。 */
MuseInboxList MuseInboxGet();

/** @brief 快照变化计数（新消息、已读、加载完成都会变），界面据此决定是否重建。 */
uint32_t MuseInboxVersion();

/** @brief 最近一条新消息的 id（0 = 本次开机还没有新消息到达），界面据此自动切到新消息。 */
uint32_t MuseInboxLatestArrivalId();

uint32_t MuseInboxUnreadCount();

/** @brief 标记已读并在后台落盘。 */
void MuseInboxMarkRead(uint32_t id);

/**
 * @brief 登记紧急推送的通知入口（界面装配时调用一次）。
 * @note 回调在调用 MuseInboxAdd 的任务里执行（通常是 Muse 会话任务），必须立刻返回，
 *       要操作界面须自行投递到 UI 任务。
 */
void MuseInboxSetUrgentListener(void (*listener)(uint32_t id));
