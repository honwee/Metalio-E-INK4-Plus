#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#include "business/muse/muse_brief.h"

/**
 * 结构化简报的存储：最近 12 期常驻内存（待机页要在 SD 停放、网络断开之后还能画最新一期），
 * 并持久化到 SD 的 metalio/e-ink/muse/briefs/：每期一个 <id>.json，index.json 记录顺序与已读。
 * SD 不在或不可写时退化为仅内存（下次有新简报时再尝试读卡并合并）。
 * 所有接口任意任务可调，不阻塞在存储上；读写文件在 TaskDomain::Storage 里做，做法与收件箱一致。
 */

inline constexpr size_t kMuseBriefsCapacity = 12;  // 保留的期数

struct MuseBriefEntry {
    MuseBriefPtr brief;  // 内容不可变
    bool read = false;
};

using MuseBriefList = std::shared_ptr<const std::vector<MuseBriefEntry>>;  // 最新的在前

/** @brief 开机后调用一次：请求后台从 SD 读入历史简报。 */
void MuseBriefsInit();

/**
 * @brief 存入一期简报（分配 id、记录到达时间）并在后台落盘。
 * @return 新简报的 id
 * @note 可能抛 std::bad_alloc
 */
uint32_t MuseBriefsAdd(MuseBrief&& brief);

/** @brief 只读快照。 */
MuseBriefList MuseBriefsGet();

/** @brief 最新一期；没有则为空。 */
MuseBriefPtr MuseBriefsLatest();

/** @brief 按 id 找；已被清理则为空。 */
MuseBriefPtr MuseBriefsFind(uint32_t id);

/** @brief 快照变化计数（新简报、已读、加载完成都会变）。 */
uint32_t MuseBriefsVersion();

/**
 * @brief 最新一期变了（新简报入库、开机读入历史）时调用的钩子；界面层用它在后台预热大字号字体。
 *        钩子在调用 MuseBriefsAdd 的任务或存储任务里执行（可能持有本模块的锁），只能投递后台工作、
 *        不能回调本模块的接口。
 */
void MuseBriefsSetLatestHook(void (*hook)());

/** @brief 标记已读并在后台更新索引。 */
void MuseBriefsMarkRead(uint32_t id);
