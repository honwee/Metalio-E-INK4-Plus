#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

/**
 * Muse 对话：会话列表（主聊天 + 旁聊）、订阅当前会话（POST /chat/subscribe，NDJSON 长连接）、
 * 发文字与语音便签（POST /chat/stream）、当前会话最近几条消息的内存缓存、可选朗读回复
 * （GET /api/voice/tts-stream → minimp3 → PlayPcm）。
 *
 * 会话列表没有官方接口：从 GET /chat/history（默认跨全部会话，事件带 chat_context.chat_id）按会话聚合，
 * 再并上本机新建的旁聊（标题存在 NVS）。见 muse_chat.cc 的「会话列表」一节。
 *
 * 线程模型：
 *   - 对话任务 muse_chat（PSRAM 栈，第一次用到时创建）：解析订阅事件、开关订阅、发请求（阻塞）、取历史；
 *   - 会话任务 muse_link：流回调只把字节拷进缓冲并唤醒对话任务；
 *   - 音频工作线程（TaskDomain::Audio）：申请/归还音频、开始/结束录音；audio_input 任务只往 PSRAM 缓冲里拷 PCM；
 *   - 朗读任务 muse_tts（PSRAM 栈，按需创建）：取 MP3、解码、播放；
 *   - 下面的接口任意任务可调（UI 任务也可以），都不阻塞。
 *
 * 隐私：消息只在内存里（当前会话最近 kMuseChatMaxEntries 条），不落盘；落盘的只有本机新建旁聊的标题，
 * 以及本机隐藏/清空的记录（会话 id、截短的标题、清空点、隐藏消息 id 的哈希），见下面「本机隐藏与清空」。
 * 日志里只有长度和计数，不打消息内容、标题与 token。
 */

inline constexpr size_t kMuseChatMaxEntries = 24;            // 当前会话在内存里保留的消息条数（约 12 轮）
inline constexpr size_t kMuseChatTextMaxBytes = 16 * 1024;   // 单条消息正文上限（超出截断）
inline constexpr size_t kMuseChatInputMaxBytes = 4000;       // 一条文字消息的上限
inline constexpr size_t kMuseChatTitleMaxBytes = 60;         // 旁聊标题上限
inline constexpr uint32_t kMuseChatRecordMaxMs = 15000;      // 语音便签上限（Muse 只转写前 15 秒）
inline constexpr uint32_t kMuseChatRecordMinMs = 600;        // 短于这个当作误触，不发送

enum class MuseChatRole : uint8_t { User, Assistant };

struct MuseChatEntry {
    uint32_t serial = 0;        // 本机递增编号
    MuseChatRole role = MuseChatRole::User;
    std::string id;             // Muse 的 message_id；本机发出且还没确认时为空
    std::string parent;         // 助手回复所答的那条用户消息（reply_to_message_id），可能为空
    std::string text;           // 纯文本（已去控制字符）
    bool done = true;           // 助手回复是否已完整（流式时为 false）
    bool from_device = false;   // 由本机发出
    bool voice = false;         // 语音便签
    bool pending = false;       // 本机发送中
    bool failed = false;        // 本机发送失败
};

struct MuseChatSession {
    std::string id;             // 会话 id（发送时的 session_id）；主聊天为空串
    std::string title;          // 本机标题 > 服务端给的名字 > 第一条用户消息 > 默认
    std::string preview;        // 最后一条消息的开头
    std::string when;           // 最后一条消息的时间（服务端原文，可能为空）
    std::string channel;        // chat_context.originating_channel（可能为空）
    uint32_t messages = 0;      // 在取到的历史窗口里的消息条数
    bool main = false;
    bool local = false;         // 本机新建（服务端可能还没有这个会话）
};

enum class MuseChatSubState : uint8_t {
    Off,       // 没有订阅（页面不在前台且空闲，或会话未连接）
    Opening,   // 已发出订阅请求，等响应头
    Open,      // 订阅中
    Retrying,  // 订阅断了或被拒，等待重试
    Missing,   // 旁聊在服务端还不存在（404）：第一条消息会创建它
};

enum class MuseChatPhase : uint8_t {
    Idle,      // 没有本机发起的一轮
    Sending,   // POST /chat/stream 进行中
    Waiting,   // 已确认，等回复（「豆米正在思考…」）
    Replying,  // 回复流式到达中
    Failed,    // 发送失败或等回复超时
};

enum class MuseChatRecState : uint8_t {
    Idle,
    Starting,   // 正在申请音频
    Recording,
    Stopping,   // 正在结束录音、准备上传
};

enum class MuseChatError : uint8_t {
    None,
    NotConnected,   // Muse 未连接
    Busy,           // 上一条还在发送
    MicUnavailable, // 音频硬件没准备好或被占用
    TooShort,       // 录音太短（或文字为空）
    SendFailed,     // 请求失败（网络、超时）
    Rejected,       // Muse 拒绝（HTTP 非 2xx）
    NoReply,        // 等回复超时
    NoMemory,
    TooLong,        // 文字太长
};

struct MuseChatStatus {
    uint32_t version = 0;               // 对话内容或状态每变一次加一
    std::string session;                // 当前会话 id（主聊天为空串）
    std::string title;                  // 当前会话标题（主聊天为空串，界面用默认文案）
    MuseChatSubState sub = MuseChatSubState::Off;
    MuseChatPhase phase = MuseChatPhase::Idle;
    MuseChatRecState rec = MuseChatRecState::Idle;
    MuseChatError error = MuseChatError::None;  // 最近一次失败（新的一轮开始时清除）
    bool agent_busy = false;            // 当前会话的 agent.status 说正在忙（任何来源的请求都算）
    std::string activity_text;          // agent.status 的 activity_text，可能为空
    uint32_t record_ms = 0;             // 录音已进行的毫秒数
    bool tts_enabled = false;
    bool tts_active = false;            // 正在取或播放朗读
    bool history_loading = false;       // 正在取当前会话的历史
    bool sessions_loading = false;      // 正在刷新会话列表
    uint32_t main_unseen = 0;           // 看旁聊时主聊天新到的消息数（主聊天的提示订阅）
    // 调试计数
    uint32_t subscribes = 0;            // 订阅打开成功的次数
    uint32_t events = 0;                // 当前会话订阅收到的聊天事件总数
    uint32_t turn_events = 0;           // 最近一轮（本机发起）以来的事件数
    uint32_t turn_deltas = 0;           // 其中 delta.text_append 的个数
    uint32_t dropped_lines = 0;         // 解析失败或超长而丢弃的行
    uint32_t rx_bytes = 0;              // 订阅收到的字节数
    uint32_t sends = 0;                 // 发出的消息数（文字 + 语音）
    uint32_t send_failures = 0;
    uint32_t entries = 0;
    uint32_t sessions = 0;              // 会话列表条数
    uint32_t last_voice_bytes = 0;      // 最近一条语音便签的 WAV 字节数
    int last_http_status = 0;           // 最近一次发送的 HTTP 状态
    int watch_state = 0;                // 主聊天提示订阅：0 关，1 打开中，2 打开
    bool voice_mode = false;            // 语音模式
    uint8_t level = 0;                  // 录音音量 0~100（只在录音时有值）
};

/** @brief 对话页面是否在前台（前台时保持订阅；离开后空闲一段时间关订阅）。 */
void MuseChatSetForeground(bool foreground);

MuseChatStatus MuseChatGetStatus();

/** @brief 对话内容 / 状态 / 会话列表的版本号；只读原子量。 */
uint32_t MuseChatVersion();

/** @brief 当前会话缓存的全部消息（旧 → 新）的拷贝。 */
std::vector<MuseChatEntry> MuseChatGetEntries();

/** @brief 在后台刷新会话列表（取历史并按会话聚合）。正在刷新时什么都不做。 */
void MuseChatRefreshSessions();

/** @brief 最近一次刷新得到的会话列表（主聊天在最前）。 */
std::vector<MuseChatSession> MuseChatGetSessions();

/**
 * @brief 切到某个会话（"" = 主聊天）：清掉当前缓存，关旧订阅开新订阅并取该会话的历史。
 * @param title 可选：界面已知的标题（列表里点进来时传），为空则沿用本机记录
 * @return 正在发送时不能切换，返回 false
 */
bool MuseChatOpenSession(const std::string& id, const std::string& title = "");

/** @brief 新建旁聊：随机 UUID 作 session_id，标题（可空）存 NVS，并切过去。返回新 id；失败返回空串。 */
std::string MuseChatNewSideChat(const std::string& title);

/** @brief 发一条文字消息到当前会话（排进对话任务，立即返回）。 */
MuseChatError MuseChatSendText(const std::string& text);

/** @brief 开始录语音便签（按住说话）。已在录或上一条还在发送时返回 Busy。 */
MuseChatError MuseChatRecordStart();

/** @brief 结束录音；send 为 true 时上传（太短则丢弃），false 时丢弃。未在录音时什么都不做。 */
void MuseChatRecordStop(bool send);

/** @brief 「朗读回复」开关（NVS 命名空间 muse，键 chat_tts；默认关）。 */
bool MuseChatTtsEnabled();
void MuseChatSetTtsEnabled(bool enabled);

/**
 * @brief 语音模式：打开期间发出的消息都请求 voice 模态，回复完成后自动朗读（不看「朗读回复」开关）；
 *        也不开主聊天的提示订阅（第二条流留给朗读）。关闭时停止朗读并丢弃正在录的音。
 */
void MuseChatSetVoiceMode(bool enabled);
bool MuseChatVoiceMode();

/** @brief 打断正在进行的朗读。 */
void MuseChatStopSpeaking();

/**
 * 本机隐藏与清空：Muse 没有删除会话或消息的接口（SDK 里查不到 DELETE、/chat/clear 之类），所以下面的
 * 操作都只影响本机显示，Muse 服务器上的记录不变（要彻底删除得在 Muse App 里操作）。记录存 NVS：
 *   - 从列表移除（只限旁聊）：会话列表里不再出现，即使之后有新消息；本机新建旁聊的标题一并删除；
 *   - 清空本机记录（任何会话，含主聊天）：记一个清空点，之后只显示清空点以后的新消息，会话照常可用；
 *   - 隐藏单条消息：按 message_id，只在本机不显示。
 * 恢复一个会话 = 撤销它的移除、清空点与其中隐藏的消息。下面的接口任意任务可调，不阻塞。
 */
enum class MuseChatHideResult : uint8_t {
    Ok,
    Invalid,   // id 不合法（主聊天不能移除；消息还没有 id 等）
    Busy,      // 这个会话正在发送
    NoClock,   // 时间还没对上，又没有可作清空点的消息
};

struct MuseChatHiddenInfo {
    std::string id;                // 会话 id（主聊天为空串）
    std::string title;             // 已知的标题（可能为空）
    bool main = false;
    bool removed = false;          // 已从列表移除
    bool cleared = false;          // 有清空点
    uint32_t hidden_messages = 0;  // 隐藏的单条消息数
    bool other = false;            // 认不出属于哪个会话的隐藏消息（汇成一条）
};

MuseChatHideResult MuseChatRemoveSession(const std::string& id);
MuseChatHideResult MuseChatClearSession(const std::string& id);
/** @brief 隐藏当前会话里的一条消息（按 message_id）。 */
MuseChatHideResult MuseChatHideMessage(const std::string& message_id);
/** @brief 恢复一个会话（other 那条用 MuseChatRestoreAll）。没有可恢复的返回 false。 */
bool MuseChatRestoreSession(const std::string& id);
/** @brief 全部恢复，返回恢复的条目数（会话 + 消息）。 */
size_t MuseChatRestoreAll();
/** @brief 可恢复的会话（设置里的列表），旧 → 新。第一次调用时才从 NVS 读，可能要稍后才有。 */
std::vector<MuseChatHiddenInfo> MuseChatGetHidden();
struct MuseChatHideCounts {
    uint32_t removed = 0;
    uint32_t cleared = 0;
    uint32_t messages = 0;
    bool loaded = false;           // 已从 NVS 读出
    uint32_t save_failures = 0;    // 落盘失败（多半是 NVS 剩余空间不够）的次数
};
MuseChatHideCounts MuseChatGetHideCounts();
const char* MuseChatHideResultName(MuseChatHideResult result);

/**
 * @brief 给界面的请求（调试通道等不在 UI 任务里的调用方用）：Muse 页面的轮询取走并执行。
 *        Muse 页面不在前台时一直留着，直到页面打开。
 */
enum class MuseChatUiRequest : uint8_t { None, ShowConversation, ShowSessions, VoiceEnter, VoiceExit };
void MuseChatPostUiRequest(MuseChatUiRequest request);
MuseChatUiRequest MuseChatTakeUiRequest();

const char* MuseChatErrorName(MuseChatError error);
const char* MuseChatSubStateName(MuseChatSubState state);
const char* MuseChatPhaseName(MuseChatPhase phase);
const char* MuseChatRecStateName(MuseChatRecState state);
