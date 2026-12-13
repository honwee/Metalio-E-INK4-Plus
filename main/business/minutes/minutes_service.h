#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

/**
 * 听记（千问听记 / QwenNote 会议录音）的设备端数据服务：经自建网关取会议列表、详情、逐字稿分页与新纪要事件。
 *
 * 网关地址与设备令牌放在 SD：metalio/e-ink/settings/gateway.txt（第一行基础 URL，第二行令牌）。
 * 令牌只用于拼请求地址，不进日志。
 *
 * 线程模型：
 *   - 请求在按需创建的后台任务 minutes_net（内部 RAM 栈）里串行执行：读 SD 配置、等网、HTTPS、解析 JSON；
 *   - 结果放进内存缓存（PSRAM，会议内容不落盘），每完成一项调用一次监听回调（在后台任务里，回调只能投递）；
 *   - 其余接口任意任务可调，只拿互斥锁读写内存，不阻塞。
 */

enum class MinutesAuth : uint8_t {
    Unknown,        // 还没取到
    Ok,
    NeedReauth,     // 服务器上的千问授权失效，需要在服务器上重跑授权脚本
    NotConfigured,  // 服务器还没做千问授权
};

enum class MinutesError : uint8_t {
    None,
    NoConfig,        // SD 上没有 gateway.txt
    BadConfig,       // gateway.txt 格式不对
    NoSd,            // 读不了 SD
    Offline,         // 没有网络
    Network,         // 连接失败或超时
    Forbidden,       // 令牌不对（403）
    NotFound,        // 404
    NeedReauth,      // 503 need_reauth
    ServerNotConfigured,  // 503 not_configured
    Busy,            // 503 busy，稍后重试
    Server,          // 其他 HTTP 错误
    BadData,         // 响应解析失败
    NoMemory,
};

struct MinutesRow {
    std::string id;
    std::string title;
    std::string when;        // 网关格式化好的「12-10 周四 18:22」
    std::string dur;         // 「1 小时 22 分」
    std::string state_text;  // 「已完成」「处理中」
    std::string device;      // 来源设备（A1/A2），接口暂多为空
    int64_t start = 0;       // 开始时间（Unix 秒）
    int32_t duration_s = 0;
    int32_t todo_n = 0;
    bool processing = false;
};

struct MinutesList {
    MinutesAuth auth = MinutesAuth::Unknown;
    int64_t synced_at = 0;     // 网关最近一次与千问同步的时间（Unix 秒）
    int32_t total = -1;        // 服务器上的总条数；接口不提供时为 -1
    std::string note;          // 网关给的概况，如「50 条听记 · 3 条处理中」
    std::string device;        // 本次请求用的设备筛选（空 = 全部）
    std::vector<std::string> devices;
    std::vector<MinutesRow> rows;
};

struct MinutesTodo {
    std::string text;
    std::string owner;
    int64_t due = 0;  // Unix 秒；0 = 无
    bool done = false;
};

struct MinutesDetail {
    MinutesRow row;
    MinutesAuth auth = MinutesAuth::Unknown;
    std::vector<std::string> paragraphs;  // 摘要（纯文本段落，已去掉网关遗留的 {origin:…} 标记）
    std::vector<std::string> points;
    std::vector<std::string> keywords;
    std::vector<std::string> speakers;
    std::vector<MinutesTodo> todos;
};

struct MinutesTranscriptItem {
    std::string speaker;
    std::string ts;    // 「00:13」
    std::string text;
    int32_t t = 0;     // 秒
};

struct MinutesTranscript {
    std::string id;
    int32_t page = 1;   // 从 1 开始
    int32_t pages = 0;
    std::vector<MinutesTranscriptItem> items;
};

using MinutesListPtr = std::shared_ptr<const MinutesList>;
using MinutesDetailPtr = std::shared_ptr<const MinutesDetail>;
using MinutesTranscriptPtr = std::shared_ptr<const MinutesTranscript>;

/** @brief 某一项请求的状态。 */
struct MinutesFetchState {
    bool loading = false;            // 已排队或正在请求
    MinutesError error = MinutesError::None;  // 最近一次请求的结果
    int64_t ok_epoch = 0;            // 最近一次成功（含 204 未变）的时间（Unix 秒；未对时为 0）
};

/** @brief 配置状态：gateway.txt 是否就绪。后台读过一次之前为 Unknown。 */
enum class MinutesConfig : uint8_t { Unknown, Missing, Invalid, NoSd, Ok };

/** @brief gateway.txt 的完整路径（/sdcard/metalio/e-ink/settings/gateway.txt）。 */
const char* MinutesGatewayPath();

/** @brief 设置监听回调：每完成一项请求（或缓存有变）在后台任务里调用一次；传 nullptr 取消。回调里只能投递。 */
void MinutesSetListener(void (*listener)());

/** @brief 请求刷新列表；device 为设备筛选（空 = 全部）。带上缓存的校验值，内容未变时只更新同步状态。 */
void MinutesRequestList(const std::string& device = "");

/** @brief 请求某条听记的详情（已缓存的先可直接显示，未变时网关回 204）。 */
void MinutesRequestDetail(const std::string& id);

/** @brief 请求逐字稿第 page 页（从 1 开始）；已缓存的不再请求。 */
void MinutesRequestTranscript(const std::string& id, int page);

/** @brief 请求新纪要事件；第一次只记录当前序号作为基线。 */
void MinutesRequestEvents();

MinutesConfig MinutesGetConfig();
MinutesListPtr MinutesGetList();
MinutesDetailPtr MinutesGetDetail(const std::string& id);
/** @brief 取已缓存的逐字稿页；取到时顺带在后台预取下一页（翻到页尾不用等）。 */
MinutesTranscriptPtr MinutesGetTranscript(const std::string& id, int page);

MinutesFetchState MinutesListState();
/** @brief 某条详情的请求状态（只记最近一次请求的那条；别的 id 返回空状态）。 */
MinutesFetchState MinutesDetailState(const std::string& id);
MinutesFetchState MinutesTranscriptState(const std::string& id, int page);

/** @brief 是否标记为「新」（本次开机后新完成或新出现的纪要，打开后清除）。 */
bool MinutesIsFresh(const std::string& id);
void MinutesMarkSeen(const std::string& id);

struct MinutesNotice {
    std::string id;      // 最新一条的 id；空 = 没有待提示的
    std::string title;   // 最新一条的标题
    int count = 0;       // 本次累计的新纪要条数
};

/** @brief 取走待提示的新纪要（只在应用前台时由界面取）。 */
MinutesNotice MinutesTakeNotice();

/** @brief 错误的中文短说明（界面与调试通道用）。 */
const char* MinutesErrorText(MinutesError error);
const char* MinutesErrorName(MinutesError error);
const char* MinutesAuthName(MinutesAuth auth);
const char* MinutesConfigName(MinutesConfig config);

// ---- 调试通道：请求界面打开某条听记 ------------------------------------------------

/** @brief 记下要打开的 id 并调用打开钩子（钩子由界面层安装，只能投递）。 */
void MinutesPostOpenRequest(const std::string& id);
/** @brief 取走待打开的 id；没有返回空串。 */
std::string MinutesTakeOpenRequest();
void MinutesSetOpenHook(void (*hook)());

/** @brief 网关给的 crc32（与 zlib.crc32 一致），供 h= 校验；公开以便主机单测。 */
uint32_t MinutesCrc32(const char* data, size_t length);

/** @brief 清理网关文本里遗留的 {origin:…} 引用标记与首尾空白；公开以便主机单测。 */
std::string MinutesCleanText(const std::string& text);
