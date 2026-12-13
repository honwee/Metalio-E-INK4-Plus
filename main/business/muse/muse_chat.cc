// Muse 对话的业务层，见 muse_chat.h。
// 协议参考 muse-gadget-sdk（Apache-2.0）：linux/src/musegadget/link_client.py（send_chat、send_voice、
// subscribe_chat、open_side_chat、stream_tts）、muse_turn.py（一轮回复的跟踪）、service.py（send_and_wait：
// 新旁聊先发后订阅）、terminal_chat.py（LiveUsers/LiveReplies：共享聊天里的用户消息与回复）、
// esp32/components/muse/muse_chat_priv.h（语音便签的 body）、esp32/components/muse_apps/muse_apps_chat.c
//（/chat/history 的 chat_events 格式）。独立实现。
#include "business/muse/muse_chat.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <mbedtls/base64.h>
#include <nvs.h>
#include "boards/common/audio/bluetooth/bluetooth_audio.h"
#include "business/muse/muse_brief.h"
#include "business/muse/muse_service.h"
#include "business/muse/muse_store.h"
#include "infra/storage/settings.h"
#include "infra/tasks/task_create.h"
#include "minimp3.h"
#include "muse_link.h"
#include "sysmgmt/audio/audio_runtime.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/tasks/task_executor.h"

static constexpr const char* kTag = "MuseChat";

// ---- 参数 -------------------------------------------------------------------------
static constexpr uint32_t kTaskStackBytes = 16 * 1024;       // PSRAM 栈：cJSON 解析事件、拼 body
static constexpr uint32_t kTtsStackBytes = 12 * 1024;        // PSRAM 栈：取 MP3、解码、播放
static constexpr uint32_t kTickMs = 500;                      // 对话任务没事时多久醒一次
static constexpr size_t kRxMaxBytes = 512 * 1024;             // 订阅里还没解析的字节上限
static constexpr size_t kLineMaxBytes = 256 * 1024;           // 一行事件的上限（同 SDK 的 MAX_CHAT_EVENT_BYTES）
static constexpr size_t kHeldMax = 16;                        // 发送确认之前暂存的用户消息
static constexpr size_t kAckRespBytes = 64 * 1024;            // /chat/stream 应答缓冲（只解析第一行）
static constexpr size_t kHistoryRespBytes = 512 * 1024;       // /chat/history 应答缓冲（PSRAM）
static constexpr int kSessionHistoryLimit = 20;               // 打开一个会话时取它最近多少条
static constexpr int kListHistoryLimit = 60;                  // 刷新会话列表时取最近多少条（跨全部会话）
static constexpr int kListHistoryFallback = 25;               // 上面那个放不进缓冲时退一步
static constexpr size_t kLocalChatsMax = 12;                  // 本机新建旁聊的标题最多记多少个
static constexpr size_t kWatchSeenMax = 32;
static constexpr size_t kTtsMaxBytes = 2 * 1024 * 1024;       // MP3 上限
static constexpr uint32_t kSubHeadTimeoutMs = 20000;
static constexpr uint32_t kTextPostTimeoutMs = 60000;
static constexpr uint32_t kVoicePostTimeoutMs = 90000;
static constexpr uint32_t kTtsTimeoutMs = 120000;
static constexpr int64_t kIdleCloseUs = 5LL * 60 * 1000000;     // 离开页面 / 一轮结束后保持订阅的时间
static constexpr int64_t kWaitSubBeforeSendUs = 3LL * 1000000;  // 发送前等订阅打开（免得漏掉回复的开头）
static constexpr int64_t kQueueNotConnectedUs = 30LL * 1000000; // 会话没连上时消息最多排这么久
static constexpr int64_t kHistoryWaitSubUs = 5LL * 1000000;     // 订阅迟迟不开时也先取历史
static constexpr int64_t kReplyQuietUs = 3LL * 1000000;         // 同 SDK 的 REPLY_QUIET_S
static constexpr int64_t kReplyTimeoutUs = 5LL * 60 * 1000000;  // 确认后这么久没有任何事件：算无回复
static constexpr int64_t kRetryMinUs = 3LL * 1000000;
static constexpr int64_t kRetryMaxUs = 60LL * 1000000;
static constexpr int64_t kRejectedRetryUs = 30LL * 1000000;
static constexpr int kSampleRate = 16000;
static constexpr size_t kWavHeaderBytes = 44;
static constexpr size_t kRecordMaxPcmBytes = static_cast<size_t>(kSampleRate) * 2 * kMuseChatRecordMaxMs / 1000;
static constexpr const char* kPrefsNamespace = "muse";
static constexpr const char* kTtsKey = "chat_tts";
static constexpr const char* kTitlesKey = "chat_titles";
static constexpr const char* kRemovedKey = "chat_hidden";    // 从列表移除的旁聊
static constexpr const char* kClearsKey = "chat_cleared";    // 各会话的清空点
static constexpr const char* kHidMsgKey = "chat_hidmsg";     // 隐藏的单条消息
static constexpr const char* kSpokenDevice = "mcu-wearable";  // 语音便签：请 Muse 用短句回答

static int64_t NowUs() {
    return esp_timer_get_time();
}

struct HeapFree {
    void operator()(void* p) const {
        heap_caps_free(p);
    }
};
using PsramBuffer = std::unique_ptr<uint8_t, HeapFree>;

static uint8_t* PsramAlloc(size_t bytes) {
    return static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
}

// ---- 对话模型（s_mu 保护） --------------------------------------------------------

struct Outgoing {
    bool voice = false;
    std::string session;        // 发往的会话（"" = 主聊天）
    std::string text;           // 文字消息
    PsramBuffer wav;            // 语音便签：44 字节头 + PCM
    size_t wav_bytes = 0;
    uint32_t serial = 0;        // 对应的本地条目
    int64_t queued_us = 0;
};

struct HeldUser {
    std::string id;
    std::string text;
};

static std::mutex s_mu;
static std::deque<MuseChatEntry> s_entries;     // 当前会话
static uint32_t s_serial = 0;
static std::atomic<uint32_t> s_version{1};
static MuseChatStatus s_status;                 // version / record_ms / tts_* 在读取时补
static std::optional<Outgoing> s_outbox;        // 排队待发的一条
static std::vector<HeldUser> s_held;            // 发送中收到、等确认来判断归属的用户消息
static std::string s_want_session;              // 界面要看的会话（"" = 主聊天）
static uint32_t s_want_epoch = 0;               // 每切一次加一（同一个会话重开也算）
static int64_t s_want_since_us = 0;
static bool s_history_needed = true;            // 当前会话还没取过历史
static bool s_catchup_needed = false;           // 新旁聊发出第一条后，订阅打开时补取一次历史
static std::vector<MuseChatSession> s_sessions;
static bool s_sessions_requested = false;
static std::vector<std::pair<std::string, std::string>> s_local_chats;  // 本机新建的旁聊（id, 标题），旧 → 新
static bool s_local_loaded = false;
static std::string s_main_key;                  // 主聊天在事件里的 session_id（订阅里学到的）
// 本机发起的一轮
static std::vector<std::string> s_turn_user_ids;
static std::string s_turn_reply_id;             // 最近一条绑定到本轮的回复
static int64_t s_turn_last_event_us = 0;
static bool s_turn_task_finished = false;
static bool s_turn_voice_modality = false;      // 本轮请求的是 voice 模态（可朗读）

static std::atomic<bool> s_foreground{false};
static std::atomic<bool> s_voice_mode{false};      // 语音模式：请求 voice 模态，回复后一定朗读
static std::atomic<int64_t> s_keep_until_us{0};
static std::atomic<TaskHandle_t> s_task{nullptr};
static std::atomic<bool> s_task_starting{false};

static void Bump() {
    s_version.fetch_add(1);
}

static void Notify() {
    if (TaskHandle_t task = s_task.load()) {
        xTaskNotifyGive(task);
    }
}

// ---- 订阅流（流回调在会话任务里，只拷字节并唤醒对话任务） --------------------------
//
// 两条：s_cur 是当前打开的会话；s_watch 是看旁聊时对主聊天的「提示订阅」（只数新消息）。
// rx 区的字段受 s_rx_mu 保护；其余只由对话任务读写。

struct Sub {
    // rx 区（s_rx_mu）
    muse_link_stream_t stream = 0;
    std::string rx;
    int head = 0;
    bool ended = false;
    muse_link_err_t end_result = MUSE_LINK_OK;
    bool overflow = false;
    uint32_t rx_total = 0;
    // 对话任务
    std::string session;
    uint32_t epoch = 0;
    MuseChatSubState state = MuseChatSubState::Off;
    std::string line;
    bool skip_line = false;
    int64_t retry_at_us = 0;
    int64_t retry_delay_us = kRetryMinUs;
    int64_t seq_live = 0;      // 序号去重：消息行与流式增量各自编号（见 SDK terminal_chat.py）
    int64_t seq_row = 0;
};

static std::mutex s_rx_mu;
static Sub s_cur;
static Sub s_watch;
static std::deque<std::string> s_watch_seen;  // 提示订阅见过的消息 id（对话任务）

static void OnSubHead(muse_link_stream_t id, int status, void* ctx) {
    auto* sub = static_cast<Sub*>(ctx);
    {
        std::lock_guard<std::mutex> lock(s_rx_mu);
        if (id != sub->stream) {
            return;
        }
        sub->head = status;
    }
    Notify();
}

static void OnSubData(muse_link_stream_t id, const void* data, size_t len, void* ctx) {
    auto* sub = static_cast<Sub*>(ctx);
    {
        std::lock_guard<std::mutex> lock(s_rx_mu);
        if (id != sub->stream) {
            return;
        }
        sub->rx_total += static_cast<uint32_t>(len);
        if (sub->rx.size() + len > kRxMaxBytes) {
            sub->overflow = true;
        } else {
            try {
                sub->rx.append(static_cast<const char*>(data), len);
            } catch (const std::bad_alloc&) {
                sub->overflow = true;
            }
        }
    }
    Notify();
}

static void OnSubEnd(muse_link_stream_t id, muse_link_err_t result, void* ctx) {
    auto* sub = static_cast<Sub*>(ctx);
    {
        std::lock_guard<std::mutex> lock(s_rx_mu);
        if (id != sub->stream) {
            return;
        }
        sub->ended = true;
        sub->end_result = result;
    }
    Notify();
}

static std::string s_node_id;  // 对话任务

// ---- 文本工具 ---------------------------------------------------------------------

// 去掉 C0/C1 控制字符（保留换行与制表符，制表符换成空格），丢掉 \r；按 UTF-8 截断到 max_bytes。
static void AppendClean(std::string& out, const char* text, size_t max_bytes) {
    if (!text) {
        return;
    }
    const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
    while (*p && out.size() < max_bytes) {
        const unsigned char c = *p;
        size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (n == 0) {  // 非法首字节
            ++p;
            continue;
        }
        bool valid = true;
        for (size_t i = 1; i < n; ++i) {
            if ((p[i] & 0xC0) != 0x80) {
                valid = false;
                break;
            }
        }
        if (!valid) {
            ++p;
            continue;
        }
        if (n == 1) {
            if (c == '\n') {
                out.push_back('\n');
            } else if (c == '\t') {
                out.push_back(' ');
            } else if (c >= 0x20 && c != 0x7f) {
                out.push_back(static_cast<char>(c));
            }
        } else if (n == 2 && c == 0xC2 && p[1] >= 0x80 && p[1] <= 0x9F) {
            // C1 控制字符
        } else {
            if (out.size() + n > max_bytes) {
                break;
            }
            out.append(reinterpret_cast<const char*>(p), n);
        }
        p += n;
    }
}

static std::string Clean(const char* text) {
    std::string out;
    AppendClean(out, text, kMuseChatTextMaxBytes);
    return out;
}

static const char* Str(const cJSON* object, const char* key) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) && item->valuestring ? item->valuestring : nullptr;
}

static const char* NonEmpty(const char* s) {
    return s && s[0] ? s : nullptr;
}

// [{type:text,text:…}, …] 里的文字，用换行连起来
static bool TextBlocks(const cJSON* list, std::string& out) {
    if (!cJSON_IsArray(list)) {
        return false;
    }
    bool any = false;
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, list) {
        const char* type = Str(item, "type");
        const char* text = Str(item, "text");
        if (text && (!type || std::strcmp(type, "text") == 0)) {
            if (any) {
                out.push_back('\n');
            }
            AppendClean(out, text, kMuseChatTextMaxBytes);
            any = true;
        }
    }
    return any;
}

// SDK muse_turn.transcript_text：结构化 transcript 里这条助手消息自己的文字
static bool TranscriptText(const cJSON* value, const char* message_id, std::string& out) {
    if (cJSON_IsString(value)) {
        AppendClean(out, value->valuestring, kMuseChatTextMaxBytes);
        return true;
    }
    const cJSON* messages = cJSON_GetObjectItemCaseSensitive(value, "messages");
    if (!cJSON_IsArray(messages)) {
        return false;
    }
    const cJSON* last = nullptr;
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, messages) {
        const char* role = Str(item, "role");
        const char* id = Str(item, "id");
        if (role && std::strcmp(role, "assistant") == 0 && (!message_id || (id && std::strcmp(id, message_id) == 0))) {
            last = item;
        }
    }
    return last && TextBlocks(cJSON_GetObjectItemCaseSensitive(last, "content"), out);
}

// 消息的完整文字：display_text → transcript → content（字符串或文字块）→ text
static bool FinalText(const cJSON* payload, const char* message_id, std::string& out) {
    if (const char* display = Str(payload, "display_text")) {
        AppendClean(out, display, kMuseChatTextMaxBytes);
        return true;
    }
    const cJSON* transcript = cJSON_GetObjectItemCaseSensitive(payload, "transcript");
    if (transcript && TranscriptText(transcript, message_id, out) && (!out.empty() || cJSON_IsString(transcript))) {
        return true;
    }
    out.clear();
    const cJSON* content = cJSON_GetObjectItemCaseSensitive(payload, "content");
    if (cJSON_IsString(content)) {
        AppendClean(out, content->valuestring, kMuseChatTextMaxBytes);
        return true;
    }
    if (TextBlocks(content, out)) {
        return true;
    }
    if (const char* text = Str(payload, "text")) {
        AppendClean(out, text, kMuseChatTextMaxBytes);
        return true;
    }
    return false;
}

static const char* MessageId(const cJSON* payload, const cJSON* event) {
    if (const char* id = NonEmpty(Str(payload, "message_id"))) {
        return id;
    }
    if (const char* id = NonEmpty(Str(event, "message_id"))) {
        return id;
    }
    return NonEmpty(Str(payload, "id"));
}

static const char* ParentId(const cJSON* payload) {
    if (const char* id = NonEmpty(Str(payload, "reply_to_message_id"))) {
        return id;
    }
    return NonEmpty(Str(payload, "parent_message_id"));
}

// ---- 小工具 -----------------------------------------------------------------------

static void AppendJsonString(std::string& out, const char* text) {
    cJSON* s = cJSON_CreateString(text);
    char* printed = s ? cJSON_PrintUnformatted(s) : nullptr;
    if (printed) {
        out.append(printed);
        cJSON_free(printed);
    } else {
        out.append("\"\"");
    }
    cJSON_Delete(s);
}

static void UrlEncode(std::string& out, const std::string& text) {
    static const char kHex[] = "0123456789ABCDEF";
    for (unsigned char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
            c == '_' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 15]);
        }
    }
}

// ---- 模型操作（调用方持 s_mu） ----------------------------------------------------

static MuseChatEntry* FindById(const std::string& id) {
    if (id.empty()) {
        return nullptr;
    }
    for (auto it = s_entries.rbegin(); it != s_entries.rend(); ++it) {
        if (it->id == id) {
            return &*it;
        }
    }
    return nullptr;
}

static MuseChatEntry* FindBySerial(uint32_t serial) {
    for (auto it = s_entries.rbegin(); it != s_entries.rend(); ++it) {
        if (it->serial == serial) {
            return &*it;
        }
    }
    return nullptr;
}

static MuseChatEntry& AppendEntry(MuseChatRole role) {
    while (s_entries.size() >= kMuseChatMaxEntries) {
        s_entries.pop_front();
    }
    s_entries.emplace_back();
    MuseChatEntry& entry = s_entries.back();
    entry.serial = ++s_serial;
    entry.role = role;
    return entry;
}

static bool IsTurnUserId(const char* id) {
    if (!id || !id[0]) {
        return false;
    }
    for (const auto& user : s_turn_user_ids) {
        if (user == id) {
            return true;
        }
    }
    return false;
}

static bool TurnActive() {
    return s_status.phase == MuseChatPhase::Waiting || s_status.phase == MuseChatPhase::Replying;
}

static void ResetTurn() {
    s_turn_user_ids.clear();
    s_turn_reply_id.clear();
    s_turn_task_finished = false;
    s_held.clear();
}

static std::string LocalTitle(const std::string& id) {
    for (const auto& chat : s_local_chats) {
        if (chat.first == id) {
            return chat.second;
        }
    }
    return {};
}

static bool IsLocalChat(const std::string& id) {
    for (const auto& chat : s_local_chats) {
        if (chat.first == id) {
            return true;
        }
    }
    return false;
}

// ---- 本机隐藏与清空（s_mu 保护） ---------------------------------------------------
//
// Muse 没有删除会话或消息的接口，这里都只改本机显示。存 NVS（分区只有 16KB，还要给配对凭据的轮换留地方，
// 所以条数与字节都设了上限，满了淘汰最旧的）：
//   chat_hidden   从列表移除的旁聊，每行 "id\t标记\t标题"（标记 L = 本机新建、服务端可能还没有），旧 → 新
//   chat_cleared  清空点，每行 "id\t最后一条消息 id\t秒"（主聊天的 id 为空），旧 → 新
//   chat_hidmsg   隐藏的单条消息：每条 8 个字符，是 6 字节（消息 id 的 32 位哈希 + 会话 id 的 16 位哈希）的
//                 base64；只存哈希，不存消息 id 本身
static constexpr size_t kRemovedMax = 64;
static constexpr size_t kRemovedBytesMax = 2000;
static constexpr size_t kRemovedTitleBytes = 15;  // 恢复列表里显示用，约 5 个汉字
static constexpr size_t kClearsMax = 16;
static constexpr size_t kClearsBytesMax = 1500;
static constexpr size_t kHiddenMsgsMax = 200;
static constexpr size_t kClearedIdsMax = 64;      // 本次开机里清空时还在缓存中的消息 id（不落盘）
static constexpr size_t kHideIdMaxBytes = 100;
static constexpr int64_t kSaneUnixTime = 1700000000;
static constexpr uint32_t kNvsReserveEntries = 24;  // 落盘后至少还要剩这么多（另加凭据重写的空间）

struct RemovedChat {
    std::string id;
    std::string title;
    bool local = false;  // 本机新建、移除时还没有消息：恢复时放回本机旁聊
};

struct ClearPoint {
    std::string id;        // 会话（主聊天为空串）
    std::string last_id;   // 清空时最后一条消息的 id（可能为空）
    int64_t cut_s = 0;     // 清空时的墙上时间（秒）；时钟没对上时为 0
};

struct HideState {
    std::vector<RemovedChat> removed;
    std::vector<ClearPoint> clears;
    std::vector<uint64_t> msgs;  // 低 48 位：消息哈希 << 16 | 会话哈希的低 16 位
    std::vector<std::pair<std::string, std::string>> cleared_ids;  // (会话, 消息 id)

    bool IsRemoved(const std::string& id) const {
        return !id.empty() && std::any_of(removed.begin(), removed.end(), [&](const RemovedChat& r) { return r.id == id; });
    }
    const ClearPoint* Clear(const std::string& session) const {
        for (const auto& c : clears) {
            if (c.id == session) {
                return &c;
            }
        }
        return nullptr;
    }
    bool MessageHidden(const std::string& session, const std::string& id) const;
};

static HideState s_hide;
static bool s_hide_loaded = false;
static std::atomic<bool> s_hide_load_started{false};
static std::atomic<uint32_t> s_hide_save_failures{0};

static uint32_t Fnv32(const std::string& text) {
    uint32_t h = 2166136261u;
    for (unsigned char c : text) {
        h = (h ^ c) * 16777619u;
    }
    return h;
}

static uint64_t PackHidden(const std::string& session, const std::string& message_id) {
    return (static_cast<uint64_t>(Fnv32(message_id)) << 16) | (Fnv32(session) & 0xFFFFu);
}

bool HideState::MessageHidden(const std::string& session, const std::string& id) const {
    if (id.empty()) {
        return false;
    }
    for (const auto& c : cleared_ids) {
        if (c.second == id && c.first == session) {
            return true;
        }
    }
    const uint64_t packed = PackHidden(session, id);
    return std::find(msgs.begin(), msgs.end(), packed) != msgs.end();
}

// 服务端的时间文本 → Unix 秒；认不出返回 0。支持本机存的补零数字（秒或毫秒）与
// ISO 8601（YYYY-MM-DD[T ]HH:MM[:SS][.fff][Z|±HH[:MM]]，没写时区按 UTC）。
static int64_t WhenSeconds(const std::string& when) {
    if (when.empty()) {
        return 0;
    }
    if (when[0] == '0' && when.find('.') != std::string::npos) {
        const double v = std::atof(when.c_str());
        return static_cast<int64_t>(v > 1e11 ? v / 1000 : v);
    }
    if (when.size() < 16 || when[4] != '-' || when[7] != '-' || (when[10] != 'T' && when[10] != ' ') || when[13] != ':') {
        return 0;
    }
    auto num = [&](size_t pos, size_t len) { return std::atoi(when.substr(pos, len).c_str()); };
    int64_t y = num(0, 4);
    const int m = num(5, 2);
    const int d = num(8, 2);
    if (m < 1 || m > 12 || d < 1 || d > 31) {
        return 0;
    }
    int sec = 0;
    size_t pos = 16;
    if (when.size() >= 19 && when[16] == ':') {
        sec = num(17, 2);
        pos = 19;
    }
    while (pos < when.size() && (when[pos] == '.' || (when[pos] >= '0' && when[pos] <= '9'))) {
        ++pos;
    }
    int64_t offset = 0;
    if (pos < when.size() && (when[pos] == '+' || when[pos] == '-') && when.size() >= pos + 3) {
        const int oh = num(pos + 1, 2);
        int om = 0;
        if (when.size() >= pos + 6 && when[pos + 3] == ':') {
            om = num(pos + 4, 2);
        } else if (when.size() >= pos + 5) {
            om = num(pos + 3, 2);
        }
        offset = (when[pos] == '+' ? 1 : -1) * (oh * 3600 + om * 60);
    }
    // days_from_civil（Howard Hinnant）
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const int64_t days = era * 146097 + doe - 719468;
    return days * 86400 + num(11, 2) * 3600 + num(14, 2) * 60 + sec - offset;
}

static bool SafeHideId(const std::string& id) {
    return id.size() <= kHideIdMaxBytes && id.find_first_of("\t\r\n") == std::string::npos;
}

// ---- 落盘 ----

static const char kPack64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static std::string SerializeRemovedLocked() {
    std::string out;
    for (;;) {
        out.clear();
        for (const auto& r : s_hide.removed) {
            out += r.id + "\t" + (r.local ? "L" : "S") + "\t" + r.title + "\n";
        }
        if (out.size() <= kRemovedBytesMax || s_hide.removed.empty()) {
            return out;
        }
        s_hide.removed.erase(s_hide.removed.begin());  // 放不下：淘汰最旧的
    }
}

static std::string SerializeClearsLocked() {
    std::string out;
    for (;;) {
        out.clear();
        for (const auto& c : s_hide.clears) {
            out += c.id + "\t" + c.last_id + "\t" + std::to_string(static_cast<long long>(c.cut_s)) + "\n";
        }
        if (out.size() <= kClearsBytesMax || s_hide.clears.empty()) {
            return out;
        }
        s_hide.clears.erase(s_hide.clears.begin());
    }
}

static std::string SerializeMsgsLocked() {
    std::string out;
    out.reserve(s_hide.msgs.size() * 8);
    for (uint64_t v : s_hide.msgs) {
        for (int i = 7; i >= 0; --i) {
            out.push_back(kPack64[(v >> (6 * i)) & 63]);
        }
    }
    return out;
}

static std::vector<std::string> SplitFields(const std::string& line) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        const size_t tab = line.find('\t', start);
        out.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
        if (tab == std::string::npos) {
            return out;
        }
        start = tab + 1;
    }
}

template <typename F>
static void ForEachLine(const std::string& text, F f) {
    size_t start = 0;
    while (start < text.size()) {
        size_t nl = text.find('\n', start);
        if (nl == std::string::npos) {
            nl = text.size();
        }
        if (nl > start) {
            f(text.substr(start, nl - start));
        }
        start = nl + 1;
    }
}

// 写之前看 NVS 还剩多少：给配对凭据（token 轮换时要新旧两份同时在）留足地方，宁可这次不存。
static bool NvsHasRoom(size_t bytes) {
    nvs_stats_t stats{};
    if (nvs_get_stats(nullptr, &stats) != ESP_OK) {
        return true;  // 拿不到统计：照常写，失败时 Settings 会报
    }
    const uint32_t need = static_cast<uint32_t>(bytes / 32 + 3);
    const uint32_t reserve = 2 * (MuseStoreGetInfo().blob_bytes / 32 + 3) + kNvsReserveEntries;
    return stats.free_entries >= need + reserve;
}

enum : uint8_t { kSaveRemoved = 1, kSaveClears = 2, kSaveMsgs = 4 };

// 存储任务里执行
static void SaveHideWork(uint8_t what) {
    std::string texts[3];
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (what & kSaveRemoved) {
            texts[0] = SerializeRemovedLocked();
        }
        if (what & kSaveClears) {
            texts[1] = SerializeClearsLocked();
        }
        if (what & kSaveMsgs) {
            texts[2] = SerializeMsgsLocked();
        }
    }
    static const char* const kKeys[3] = {kRemovedKey, kClearsKey, kHidMsgKey};
    Settings settings(kPrefsNamespace, true);
    bool ok = true;
    for (int i = 0; i < 3; ++i) {
        if (!(what & (1 << i))) {
            continue;
        }
        if (texts[i].empty()) {
            ok &= settings.EraseKey(kKeys[i]);
        } else if (NvsHasRoom(texts[i].size())) {
            ok &= settings.SetString(kKeys[i], texts[i]);
        } else {
            ESP_LOGW(kTag, "operation=save_hide key=%s bytes=%u result=nvs_low", kKeys[i],
                     static_cast<unsigned>(texts[i].size()));
            ok = false;
        }
    }
    if (!ok || !settings.Commit()) {
        s_hide_save_failures.fetch_add(1);
        ESP_LOGW(kTag, "operation=save_hide what=%u result=failed", what);
    }
}

static void LoadHideWork() {
    std::string texts[3];
    {
        Settings settings(kPrefsNamespace, false);
        texts[0] = settings.GetString(kRemovedKey, "");
        texts[1] = settings.GetString(kClearsKey, "");
        texts[2] = settings.GetString(kHidMsgKey, "");
    }
    HideState loaded;
    ForEachLine(texts[0], [&](const std::string& line) {
        const auto f = SplitFields(line);
        if (f.size() >= 3 && !f[0].empty() && SafeHideId(f[0])) {
            loaded.removed.push_back({f[0], f[2], f[1] == "L"});
        }
    });
    ForEachLine(texts[1], [&](const std::string& line) {
        const auto f = SplitFields(line);
        if (f.size() >= 3) {
            loaded.clears.push_back({f[0], f[1], std::atoll(f[2].c_str())});
        }
    });
    for (size_t i = 0; i + 8 <= texts[2].size(); i += 8) {
        uint64_t v = 0;
        bool good = true;
        for (size_t k = 0; k < 8; ++k) {
            const char* at = std::strchr(kPack64, texts[2][i + k]);
            good &= at != nullptr && *at != '\0';
            v = (v << 6) | (good ? static_cast<uint64_t>(at - kPack64) : 0);
        }
        if (good) {
            loaded.msgs.push_back(v);
        }
    }
    bool merged = false;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        // 读出之前本机已经做过的操作排在后面（较新）
        for (auto& r : s_hide.removed) {
            loaded.removed.erase(std::remove_if(loaded.removed.begin(), loaded.removed.end(),
                                                [&](const RemovedChat& x) { return x.id == r.id; }),
                                 loaded.removed.end());
            loaded.removed.push_back(std::move(r));
            merged = true;
        }
        for (auto& c : s_hide.clears) {
            loaded.clears.erase(std::remove_if(loaded.clears.begin(), loaded.clears.end(),
                                               [&](const ClearPoint& x) { return x.id == c.id; }),
                                loaded.clears.end());
            loaded.clears.push_back(std::move(c));
            merged = true;
        }
        for (uint64_t v : s_hide.msgs) {
            loaded.msgs.erase(std::remove(loaded.msgs.begin(), loaded.msgs.end(), v), loaded.msgs.end());
            loaded.msgs.push_back(v);
            merged = true;
        }
        loaded.cleared_ids.swap(s_hide.cleared_ids);
        s_hide = std::move(loaded);
        s_hide_loaded = true;
        Bump();
        ESP_LOGI(kTag, "operation=load_hide removed=%u cleared=%u messages=%u merged=%d",
                 static_cast<unsigned>(s_hide.removed.size()), static_cast<unsigned>(s_hide.clears.size()),
                 static_cast<unsigned>(s_hide.msgs.size()), merged);
    }
    if (merged) {
        SaveHideWork(kSaveRemoved | kSaveClears | kSaveMsgs);
    }
}

static void EnsureHideLoaded() {
    if (s_hide_load_started.exchange(true)) {
        return;
    }
    if (!TaskExecutor::Schedule(LoadHideWork, TaskDomain::Storage)) {
        s_hide_load_started.store(false);
    }
}

// 存储任务串行执行：排在读盘之后，存的是合并后的内容
static void SaveHide(uint8_t what) {
    EnsureHideLoaded();
    if (!TaskExecutor::Schedule([what] { SaveHideWork(what); }, TaskDomain::Storage)) {
        s_hide_save_failures.fetch_add(1);
        ESP_LOGW(kTag, "operation=save_hide stage=schedule result=unavailable");
    }
}

// ---- 事件解析（对话任务里，持 s_mu） -----------------------------------------------

static const char* const kTerminalStatuses[] = {"completed", "failed", "errored", "cancelled", "canceled"};

static bool IsTerminal(const char* status) {
    for (const char* t : kTerminalStatuses) {
        if (status && std::strcmp(status, t) == 0) {
            return true;
        }
    }
    return false;
}

static void OnAgentStatus(const char* name, const cJSON* payload) {
    const char* code = Str(payload, "activity_code");
    const char* status = Str(payload, "status");
    const bool terminal = IsTerminal(status);
    if (std::strcmp(name, "task.status") == 0) {
        if (terminal && TurnActive()) {
            s_turn_task_finished = true;
        }
        if (status && TurnActive()) {
            s_turn_last_event_us = NowUs();
        }
        if (terminal) {
            s_status.agent_busy = false;
            s_status.activity_text.clear();
        }
        return;
    }
    // agent.status：这个会话的状态，不管是谁发起的请求（同 ESP32 固件把它显示在待机脸上）
    const char* value = code ? code : status;
    if (!value) {
        return;
    }
    const bool busy = value[0] && std::strcmp(value, "online") != 0 && std::strcmp(value, "idle") != 0 &&
                      !IsTerminal(value);
    s_status.agent_busy = busy;
    s_status.activity_text = busy ? Clean(Str(payload, "activity_text")) : std::string();
    if (s_status.activity_text.size() > 120) {
        s_status.activity_text.clear();  // 状态栏只有一行：太长的不显示，界面用默认文案
    }
    if (TurnActive()) {
        s_turn_last_event_us = NowUs();
    }
}

static void OnUserMessage(const cJSON* payload, const cJSON* event) {
    const char* role = Str(payload, "role");
    if (role && std::strcmp(role, "user") != 0) {
        return;
    }
    const cJSON* ready = cJSON_GetObjectItemCaseSensitive(payload, "display_text_ready");
    const char* id = MessageId(payload, event);
    if (!id || cJSON_IsFalse(ready)) {
        return;
    }
    std::string text;
    FinalText(payload, nullptr, text);
    if (MuseChatEntry* entry = FindById(id)) {
        // 已有（本机发的或之前见过的）：语音便签的转写会在这里补上
        if (!text.empty() && entry->text != text) {
            entry->text = std::move(text);
            Bump();
        }
        return;
    }
    if (s_status.phase == MuseChatPhase::Sending) {
        // 还不知道哪条是本机刚发的：等确认来了再决定（同 SDK LiveUsers）
        if (s_held.size() < kHeldMax) {
            s_held.push_back({id, std::move(text)});
        }
        return;
    }
    if (text.empty()) {
        return;
    }
    MuseChatEntry& entry = AppendEntry(MuseChatRole::User);
    entry.id = id;
    entry.text = std::move(text);
    Bump();
}

static void OnAssistantMessage(const char* name, const cJSON* payload, const cJSON* event) {
    const char* role = Str(payload, "role");
    if (role && std::strcmp(role, "user") == 0) {
        return;
    }
    const char* id = MessageId(payload, event);
    if (!id) {
        return;
    }
    const char* parent = ParentId(payload);
    MuseChatEntry* entry = FindById(id);
    if (!entry) {
        entry = &AppendEntry(MuseChatRole::Assistant);
        entry->id = id;
        entry->done = false;
    }
    if (parent && entry->parent.empty()) {
        entry->parent = parent;
    }
    const bool append = std::strcmp(name, "delta.text_append") == 0;
    const bool done_event = std::strcmp(name, "delta.message_done") == 0;
    const bool full = std::strcmp(name, "message.assistant") == 0;
    if (append) {
        const char* text = Str(payload, "text");
        if (text && text[0] && !entry->done) {
            AppendClean(entry->text, text, kMuseChatTextMaxBytes);
            s_status.turn_deltas++;
        }
    } else if (done_event || full) {
        std::string final_text;
        if (FinalText(payload, id, final_text)) {
            entry->text = std::move(final_text);
        }
        const cJSON* ready = cJSON_GetObjectItemCaseSensitive(payload, "display_text_ready");
        if (done_event || !cJSON_IsFalse(ready)) {
            entry->done = true;
        }
    }
    // 绑定到本机这一轮：父消息是本机发的那条；没有父消息时，进行中的一轮也认（同 MuseTurn 的兼容做法）
    const bool bound = TurnActive() && (IsTurnUserId(entry->parent.c_str()) ||
                                        (entry->parent.empty() && s_turn_reply_id.empty()) || s_turn_reply_id == id);
    if (bound) {
        s_turn_reply_id = id;
        s_turn_last_event_us = NowUs();
        if (!entry->text.empty() || entry->done) {
            s_status.phase = MuseChatPhase::Replying;
        }
    }
    Bump();
}

static const char* EventSession(const cJSON* payload, const cJSON* event) {
    if (const char* id = NonEmpty(Str(payload, "session_id"))) {
        return id;
    }
    return NonEmpty(Str(event, "session_id"));
}

// 当前会话订阅里的一条事件
static void HandleEvent(Sub& sub, const cJSON* event) {
    const char* type = Str(event, "type");
    if (!type || std::strcmp(type, "event") != 0) {
        return;  // 订阅确认等
    }
    const char* name = Str(event, "event");
    const cJSON* payload = cJSON_GetObjectItemCaseSensitive(event, "payload");
    if (!name || !cJSON_IsObject(payload)) {
        return;
    }
    s_status.events++;
    s_status.turn_events++;
    const bool row = std::strcmp(name, "message.user") == 0 || std::strcmp(name, "message.assistant") == 0;
    const cJSON* seq = cJSON_GetObjectItemCaseSensitive(event, "seq");
    if (cJSON_IsNumber(seq) && seq->valuedouble > 0) {
        int64_t& last = row ? sub.seq_row : sub.seq_live;
        const int64_t value = static_cast<int64_t>(seq->valuedouble);
        if (value <= last) {
            return;  // 重放
        }
        last = value;
    }
    const bool thread = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(payload, "is_thread"));
    const char* session = EventSession(payload, event);
    if (sub.session.empty()) {
        // 主聊天：旁聊（is_thread）的事件不算；顺便记下主聊天自己的 session_id，供会话列表认出它
        if (thread) {
            return;
        }
        if (session && s_main_key != session) {
            s_main_key = session;
        }
    } else if (session && sub.session != session) {
        return;  // 别的会话
    }
    if (std::strcmp(name, "agent.status") == 0 || std::strcmp(name, "task.status") == 0) {
        const bool was_busy = s_status.agent_busy;
        const std::string was_text = s_status.activity_text;
        OnAgentStatus(name, payload);
        if (was_busy != s_status.agent_busy || was_text != s_status.activity_text) {
            Bump();
        }
    } else if (std::strcmp(name, "message.user") == 0) {
        OnUserMessage(payload, event);
    } else if (std::strcmp(name, "delta.message_start") == 0 || std::strcmp(name, "delta.text_append") == 0 ||
               std::strcmp(name, "delta.message_done") == 0 || std::strcmp(name, "message.assistant") == 0) {
        OnAssistantMessage(name, payload, event);
    }
}

// 主聊天提示订阅里的一条事件：只数新消息
static void HandleWatchEvent(const cJSON* event) {
    const char* name = Str(event, "event");
    const cJSON* payload = cJSON_GetObjectItemCaseSensitive(event, "payload");
    if (!name || !cJSON_IsObject(payload) || cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(payload, "is_thread"))) {
        return;
    }
    if (const char* session = EventSession(payload, event)) {
        s_main_key = session;
    }
    if (std::strcmp(name, "message.user") != 0 && std::strcmp(name, "message.assistant") != 0) {
        return;
    }
    const char* id = MessageId(payload, event);
    if (!id || std::find(s_watch_seen.begin(), s_watch_seen.end(), id) != s_watch_seen.end()) {
        return;
    }
    s_watch_seen.emplace_back(id);
    while (s_watch_seen.size() > kWatchSeenMax) {
        s_watch_seen.pop_front();
    }
    s_status.main_unseen++;
    Bump();
}

static void HandleLine(Sub& sub, const char* data, size_t len) {
    while (len && (data[len - 1] == '\r' || data[len - 1] == ' ')) {
        --len;
    }
    if (len == 0) {
        return;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_ParseWithLength(data, len), cJSON_Delete);
    std::lock_guard<std::mutex> lock(s_mu);
    if (!cJSON_IsObject(root.get())) {
        s_status.dropped_lines++;
        return;
    }
    try {
        if (&sub == &s_watch) {
            HandleWatchEvent(root.get());
        } else {
            HandleEvent(sub, root.get());
        }
    } catch (const std::bad_alloc&) {
        s_status.dropped_lines++;
    }
}

// 把新到的字节切成行逐行处理
static void FeedBytes(Sub& sub, const std::string& bytes) {
    size_t start = 0;
    while (start < bytes.size()) {
        const size_t nl = bytes.find('\n', start);
        const size_t end = nl == std::string::npos ? bytes.size() : nl;
        if (sub.skip_line) {
            if (nl != std::string::npos) {
                sub.skip_line = false;
            }
        } else if (sub.line.size() + (end - start) > kLineMaxBytes) {
            sub.line.clear();
            sub.skip_line = nl == std::string::npos;
            std::lock_guard<std::mutex> lock(s_mu);
            s_status.dropped_lines++;
        } else if (nl == std::string::npos) {
            sub.line.append(bytes, start, end - start);
        } else if (sub.line.empty()) {
            HandleLine(sub, bytes.data() + start, end - start);
        } else {
            sub.line.append(bytes, start, end - start);
            HandleLine(sub, sub.line.data(), sub.line.size());
            sub.line.clear();
        }
        if (nl == std::string::npos) {
            break;
        }
        start = nl + 1;
    }
}

// ---- 历史（GET /chat/history；格式见 muse_apps_chat.c：{"result":{"chat_events":[…]}}，尽量容错） -----

struct HistRow {
    std::string key;        // 会话：payload.session_id，否则 chat_context.chat_id；没有为空
    bool thread = false;    // is_thread，或 chat_kind 含 thread
    std::string channel;    // chat_context.originating_channel
    std::string server_title;
    MuseChatRole role = MuseChatRole::User;
    std::string id;
    std::string parent;
    std::string text;
    std::string when;
};

// 同一个会话的一批历史行（旧 → 新）里哪些不在本机显示：隐藏的消息，以及清空点之前的
//（清空时最后那条及更早的；或服务端时间不晚于清空时刻的）。
static std::vector<bool> RowsHidden(const HideState& hide, const std::vector<const HistRow*>& rows,
                                    const std::string& session) {
    std::vector<bool> hidden(rows.size(), false);
    const ClearPoint* clear = hide.Clear(session);
    int cut = -1;
    if (clear && !clear->last_id.empty()) {
        for (size_t i = 0; i < rows.size(); ++i) {
            if (rows[i]->id == clear->last_id) {
                cut = static_cast<int>(i);
            }
        }
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        bool h = hide.MessageHidden(session, rows[i]->id);
        if (!h && clear) {
            const int64_t when = clear->cut_s ? WhenSeconds(rows[i]->when) : 0;
            h = static_cast<int>(i) <= cut || (when && when <= clear->cut_s);
        }
        hidden[i] = h;
    }
    return hidden;
}

static const cJSON* HistoryList(const cJSON* root) {
    if (cJSON_IsArray(root)) {
        return root;
    }
    static const char* const kKeys[] = {"chat_events", "messages", "events", "items", "history", "data"};
    for (const cJSON* obj : {static_cast<const cJSON*>(cJSON_GetObjectItemCaseSensitive(root, "result")), root}) {
        if (cJSON_IsArray(obj)) {
            return obj;
        }
        for (const char* key : kKeys) {
            const cJSON* list = cJSON_GetObjectItemCaseSensitive(obj, key);
            if (cJSON_IsArray(list)) {
                return list;
            }
        }
    }
    return nullptr;
}

static const char* FirstStr(const cJSON* a, const cJSON* b, std::initializer_list<const char*> keys) {
    for (const char* key : keys) {
        if (const char* v = NonEmpty(Str(a, key))) {
            return v;
        }
        if (const char* v = NonEmpty(Str(b, key))) {
            return v;
        }
    }
    return nullptr;
}

static bool ParseHistRow(const cJSON* item, HistRow& row) {
    const cJSON* inner = cJSON_GetObjectItemCaseSensitive(item, "payload");
    const cJSON* p = cJSON_IsObject(inner) ? inner : item;
    const char* name = FirstStr(item, p, {"event_name", "event"});
    const char* role = FirstStr(p, item, {"role"});
    const bool user = (role && std::strcmp(role, "user") == 0) || (name && std::strcmp(name, "message.user") == 0);
    const bool assistant = (role && std::strcmp(role, "assistant") == 0) ||
                           (name && (std::strcmp(name, "message.assistant") == 0 ||
                                     std::strcmp(name, "delta.message_done") == 0));
    if (!user && !assistant) {
        return false;
    }
    const cJSON* ctx = cJSON_GetObjectItemCaseSensitive(p, "chat_context");
    if (!cJSON_IsObject(ctx)) {
        ctx = cJSON_GetObjectItemCaseSensitive(item, "chat_context");
    }
    const char* key = FirstStr(p, item, {"session_id"});
    if (!key) {
        key = NonEmpty(Str(ctx, "chat_id"));
    }
    row.key = key ? key : "";
    const char* kind = Str(ctx, "chat_kind");
    row.thread = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(p, "is_thread")) ||
                 cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "is_thread")) ||
                 cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ctx, "is_thread")) || (kind && std::strstr(kind, "thread"));
    if (const char* channel = NonEmpty(Str(ctx, "originating_channel"))) {
        row.channel = Clean(channel);
    }
    if (const char* title = FirstStr(ctx, p, {"title", "chat_title", "thread_title", "chat_name"})) {
        row.server_title = Clean(title);
    }
    row.role = user ? MuseChatRole::User : MuseChatRole::Assistant;
    const char* id = MessageId(p, item);
    row.id = id ? id : "";
    if (const char* parent = ParentId(p)) {
        row.parent = parent;
    }
    if (!FinalText(p, id, row.text) && p != item) {
        FinalText(item, id, row.text);
    }
    if (row.text.empty()) {
        return false;
    }
    for (const char* key_name : {"created_at", "timestamp", "ts", "time", "sent_at"}) {
        for (const cJSON* obj : {p, item}) {
            const cJSON* when = cJSON_GetObjectItemCaseSensitive(obj, key_name);
            if (cJSON_IsString(when) && when->valuestring[0]) {
                row.when = when->valuestring;
            } else if (cJSON_IsNumber(when)) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%020.3f", when->valuedouble);
                row.when = buf;
            }
            if (!row.when.empty()) {
                break;
            }
        }
        if (!row.when.empty()) {
            break;
        }
    }
    return true;
}

// 取历史并解析成行（旧 → 新）。返回 false 表示没拿到。
static bool FetchHistory(const std::string& query, std::vector<HistRow>& rows, int* status_out, size_t* bytes_out) {
    std::unique_ptr<char, HeapFree> resp(reinterpret_cast<char*>(PsramAlloc(kHistoryRespBytes)));
    if (!resp) {
        return false;
    }
    std::string path = "/chat/history?" + query;
    int status = 0;
    size_t len = 0;
    const int err = MuseServiceRequest("GET", path.c_str(), nullptr, 20000, &status, resp.get(), kHistoryRespBytes, &len);
    if (status_out) {
        *status_out = err == 0 ? status : -err;
    }
    if (bytes_out) {
        *bytes_out = len;
    }
    if (err != 0 || status < 200 || status > 299) {
        ESP_LOGW(kTag, "operation=history err=%d status=%d", err, status);
        return false;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_ParseWithLength(resp.get(), len), cJSON_Delete);
    resp.reset();
    const cJSON* list = HistoryList(root.get());
    if (!list) {
        ESP_LOGW(kTag, "operation=history result=unknown_format bytes=%u", static_cast<unsigned>(len));
        return false;
    }
    bool have_time = true;
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, list) {
        HistRow row;
        if (ParseHistRow(item, row)) {
            have_time &= !row.when.empty();
            rows.push_back(std::move(row));
        }
    }
    if (have_time) {
        std::stable_sort(rows.begin(), rows.end(), [](const HistRow& a, const HistRow& b) { return a.when < b.when; });
    }
    ESP_LOGI(kTag, "operation=history result=ok rows=%u bytes=%u", static_cast<unsigned>(rows.size()),
             static_cast<unsigned>(len));
    return true;
}

// 主聊天在历史里的 key：订阅里学到的；没学到时取「非旁聊、来自 main 频道（或没写频道）」里出现最多的那个
static std::string GuessMainKey(const std::vector<HistRow>& rows) {
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!s_main_key.empty()) {
            return s_main_key;
        }
    }
    std::map<std::string, int> counts;
    for (const auto& row : rows) {
        if (!row.thread && !row.key.empty() && (row.channel.empty() || row.channel == "main")) {
            counts[row.key]++;
        }
    }
    std::string best;
    int most = 0;
    for (const auto& [key, count] : counts) {
        if (count > most) {
            best = key;
            most = count;
        }
    }
    return best;
}

static bool RowInSession(const HistRow& row, const std::string& session, const std::string& main_key) {
    if (!session.empty()) {
        return row.key == session;
    }
    return row.key.empty() || row.key == main_key;
}

// 把一个会话的历史并进当前缓存。append = false：排在已有内容之前（刚打开会话）；
// true：没见过的接在后面（新旁聊发出第一条后补取错过的回复）。
static void MergeHistory(const std::vector<HistRow>& rows, const std::string& session, bool append) {
    const std::string main_key = GuessMainKey(rows);
    std::lock_guard<std::mutex> lock(s_mu);
    if (session != s_want_session) {
        return;  // 取的时候用户已经切走了
    }
    std::vector<const HistRow*> mine;
    for (const auto& row : rows) {
        if (RowInSession(row, session, main_key)) {
            mine.push_back(&row);
        }
    }
    const std::vector<bool> hidden = RowsHidden(s_hide, mine, session);
    std::deque<MuseChatEntry> fresh;
    for (size_t i = 0; i < mine.size(); ++i) {
        const HistRow& row = *mine[i];
        if (hidden[i] || (!row.id.empty() && FindById(row.id))) {
            continue;
        }
        bool duplicate = false;
        for (const auto& e : fresh) {
            duplicate |= !row.id.empty() && e.id == row.id;
        }
        if (duplicate) {
            continue;
        }
        MuseChatEntry entry;
        entry.serial = ++s_serial;
        entry.role = row.role;
        entry.id = row.id;
        entry.parent = row.parent;
        entry.text = row.text;
        fresh.push_back(std::move(entry));
    }
    if (fresh.empty()) {
        return;
    }
    if (append) {
        for (auto& entry : fresh) {
            const bool bound = entry.role == MuseChatRole::Assistant && TurnActive() && IsTurnUserId(entry.parent.c_str());
            const std::string id = entry.id;
            AppendEntry(entry.role) = std::move(entry);
            if (bound) {
                s_turn_reply_id = id;
                s_turn_last_event_us = NowUs();
                s_status.phase = MuseChatPhase::Replying;
            }
        }
    } else {
        for (auto& entry : s_entries) {
            fresh.push_back(std::move(entry));
        }
        while (fresh.size() > kMuseChatMaxEntries) {
            fresh.pop_front();
        }
        s_entries.swap(fresh);
    }
    Bump();
}

static void LoadSessionHistory(const std::string& session, bool append) {
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_status.history_loading = true;
        Bump();
    }
    std::vector<HistRow> rows;
    char query[160];
    std::string encoded;
    UrlEncode(encoded, session);
    // 按会话过滤的参数是推测的（history 的返回里有 "channel":"all"）；不被接受时退回不带过滤、本地筛
    if (session.empty()) {
        std::snprintf(query, sizeof(query), "limit=%d&channel=main", kSessionHistoryLimit);
    } else {
        std::snprintf(query, sizeof(query), "limit=%d&session_id=%.100s", kSessionHistoryLimit, encoded.c_str());
    }
    bool ok = FetchHistory(query, rows, nullptr, nullptr);
    if (!ok) {
        std::snprintf(query, sizeof(query), "limit=%d", kListHistoryLimit);
        ok = FetchHistory(query, rows, nullptr, nullptr);
    }
    if (ok) {
        MergeHistory(rows, session, append);
    }
    std::lock_guard<std::mutex> lock(s_mu);
    s_status.history_loading = false;
    Bump();
}

// ---- 会话列表（没有官方的列表接口：从跨会话的历史按 chat_id 聚合） -----------------------

static std::string Snippet(const std::string& text, size_t max_bytes) {
    const size_t nl = text.find('\n');
    std::string first = text.substr(0, nl == std::string::npos ? text.size() : nl);
    if (first.size() > max_bytes) {
        first.resize(MuseUtf8Prefix(first, max_bytes));
        first.append("…");
    }
    return first;
}

static void RefreshSessionsWork() {
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_status.sessions_loading = true;
        Bump();
    }
    std::vector<HistRow> rows;
    char query[32];
    std::snprintf(query, sizeof(query), "limit=%d", kListHistoryLimit);
    int status = 0;
    bool ok = FetchHistory(query, rows, &status, nullptr);
    if (!ok && status == -static_cast<int>(MUSE_LINK_ERR_TOO_LARGE)) {
        rows.clear();
        std::snprintf(query, sizeof(query), "limit=%d", kListHistoryFallback);
        ok = FetchHistory(query, rows, nullptr, nullptr);
    }
    const std::string main_key = GuessMainKey(rows);
    HideState hide;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        hide = s_hide;
    }
    // 每个会话自己的行，用来判断哪些在本机隐藏或在清空点之前（这些不算进预览与条数，会话本身仍列出）
    std::map<std::string, std::vector<const HistRow*>> by_session;
    for (const auto& row : rows) {
        const bool is_main = row.key.empty() || row.key == main_key;
        by_session[is_main ? std::string() : row.key].push_back(&row);
    }
    std::map<const HistRow*, bool> row_hidden;
    for (const auto& [key, list] : by_session) {
        const std::vector<bool> flags = RowsHidden(hide, list, key);
        for (size_t i = 0; i < list.size(); ++i) {
            row_hidden[list[i]] = flags[i];
        }
    }
    struct Agg {
        MuseChatSession session;
        std::string first_user;
        size_t last_index = 0;
    };
    Agg main_agg;
    main_agg.session.main = true;
    std::map<std::string, Agg> others;
    for (size_t i = 0; i < rows.size(); ++i) {
        const HistRow& row = rows[i];
        const bool is_main = row.key.empty() || row.key == main_key;
        if (!is_main && hide.IsRemoved(row.key)) {
            continue;  // 从列表移除了：有新消息也不再出现
        }
        Agg& agg = is_main ? main_agg : others[row.key];
        if (!is_main) {
            agg.session.id = row.key;
        }
        agg.last_index = i;
        if (!row.server_title.empty()) {
            agg.session.title = Snippet(row.server_title, kMuseChatTitleMaxBytes);
        }
        if (row_hidden[&row]) {
            continue;
        }
        agg.session.messages++;
        agg.session.preview = Snippet(row.text, 60);
        agg.session.when = row.when;
        if (!row.channel.empty()) {
            agg.session.channel = row.channel;
        }
        if (agg.first_user.empty() && row.role == MuseChatRole::User) {
            agg.first_user = Snippet(row.text, 30);
        }
    }
    std::vector<Agg> sorted;
    for (auto& [key, agg] : others) {
        sorted.push_back(std::move(agg));
    }
    std::sort(sorted.begin(), sorted.end(), [](const Agg& a, const Agg& b) { return a.last_index > b.last_index; });
    std::lock_guard<std::mutex> lock(s_mu);
    std::vector<MuseChatSession> list;
    list.push_back(main_agg.session);
    // 本机新建、在取到的历史里还没出现的旁聊：排在主聊天后面（新建的在前）
    for (auto it = s_local_chats.rbegin(); it != s_local_chats.rend(); ++it) {
        const bool seen = std::any_of(sorted.begin(), sorted.end(), [&](const Agg& a) { return a.session.id == it->first; });
        if (!seen && !s_hide.IsRemoved(it->first)) {
            MuseChatSession local;
            local.id = it->first;
            local.title = it->second;
            local.local = true;
            list.push_back(std::move(local));
        }
    }
    for (auto& agg : sorted) {
        const std::string local_title = LocalTitle(agg.session.id);
        if (!local_title.empty()) {
            agg.session.title = local_title;
        } else if (agg.session.title.empty()) {
            agg.session.title = agg.first_user;
        }
        agg.session.local = IsLocalChat(agg.session.id);
        list.push_back(std::move(agg.session));
    }
    // 当前打开的旁聊不在列表里（例如历史窗口之外）：也放进来，免得列表里找不到自己
    if (!s_want_session.empty() && !s_hide.IsRemoved(s_want_session) &&
        std::none_of(list.begin(), list.end(), [](const MuseChatSession& s) { return s.id == s_want_session; })) {
        MuseChatSession current;
        current.id = s_want_session;
        current.title = s_status.title;
        list.insert(list.begin() + 1, std::move(current));
    }
    s_sessions.swap(list);
    s_status.sessions = static_cast<uint32_t>(s_sessions.size());
    s_status.sessions_loading = false;
    ESP_LOGI(kTag, "operation=sessions result=%s rows=%u sessions=%u", ok ? "ok" : "failed",
             static_cast<unsigned>(rows.size()), static_cast<unsigned>(s_sessions.size()));
    Bump();
}

// 本机新建旁聊的标题：NVS 里一个 JSON 对象 {"<id>":"标题", …}（按新建顺序），只在存储任务里读写
static void LoadLocalChats() {
    TaskExecutor::Schedule(
        [] {
            Settings settings(kPrefsNamespace, false);
            const std::string json = settings.GetString(kTitlesKey, "");
            std::vector<std::pair<std::string, std::string>> chats;
            std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(json.c_str()), cJSON_Delete);
            const cJSON* item = nullptr;
            if (cJSON_IsObject(root.get())) {
                cJSON_ArrayForEach(item, root.get()) {
                    if (item->string && cJSON_IsString(item)) {
                        chats.emplace_back(item->string, item->valuestring);
                    }
                }
            }
            std::lock_guard<std::mutex> lock(s_mu);
            // 加载之前本机已新建的排在后面
            for (auto& chat : s_local_chats) {
                chats.push_back(std::move(chat));
            }
            s_local_chats.swap(chats);
            s_local_loaded = true;
            Bump();
        },
        TaskDomain::Storage);
}

static void SaveLocalChats() {
    TaskExecutor::Schedule(
        [] {
            std::string json;
            {
                std::lock_guard<std::mutex> lock(s_mu);
                std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
                for (const auto& chat : s_local_chats) {
                    cJSON_AddStringToObject(root.get(), chat.first.c_str(), chat.second.c_str());
                }
                char* printed = cJSON_PrintUnformatted(root.get());
                if (printed) {
                    json = printed;
                    cJSON_free(printed);
                }
            }
            Settings settings(kPrefsNamespace, true);
            if (!settings.SetString(kTitlesKey, json) || !settings.Commit()) {
                ESP_LOGW(kTag, "operation=save_titles result=failed");
            }
        },
        TaskDomain::Storage);
}

// ---- 订阅管理（对话任务） ---------------------------------------------------------

static bool LinkReady() {
    return muse_link_get_state() == MUSE_LINK_STATE_REGISTERED;
}

static bool SubscriptionWanted(int64_t now) {
    std::lock_guard<std::mutex> lock(s_mu);
    return s_foreground.load() || s_outbox.has_value() || s_status.phase == MuseChatPhase::Sending ||
           TurnActive() || s_status.rec != MuseChatRecState::Idle || now < s_keep_until_us.load();
}

static void PublishSub() {
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_status.sub != s_cur.state) {
        s_status.sub = s_cur.state;
        Bump();
    }
    const int watch = s_watch.state == MuseChatSubState::Open ? 2 : s_watch.state == MuseChatSubState::Opening ? 1 : 0;
    if (s_status.watch_state != watch) {
        s_status.watch_state = watch;
        Bump();
    }
}

// 关掉并立刻放手：之后到达的数据与 on_end 都因编号对不上被忽略
static void DetachSub(Sub& sub) {
    muse_link_stream_t id = 0;
    {
        std::lock_guard<std::mutex> lock(s_rx_mu);
        id = sub.stream;
        sub.stream = 0;
        sub.rx.clear();
        sub.head = 0;
        sub.ended = false;
        sub.overflow = false;
    }
    if (id) {
        muse_link_stream_close(id);
    }
    sub.line.clear();
    sub.skip_line = false;
    sub.state = MuseChatSubState::Off;
}

static void OpenSub(Sub& sub) {
    std::string body = "{}";
    if (!sub.session.empty()) {
        body = "{\"session_id\":";
        AppendJsonString(body, sub.session.c_str());
        body.append("}");
    }
    muse_link_request_t req = {};
    req.method = "POST";
    req.path = "/chat/subscribe";
    req.body = body.data();
    req.body_len = body.size();
    req.accept = "application/x-ndjson";
    req.timeout_ms = kSubHeadTimeoutMs;
    const muse_link_stream_handlers_t handlers = {OnSubHead, OnSubData, OnSubEnd, &sub};
    muse_link_err_t err;
    {
        // 持 s_rx_mu 打开：回调要等编号写好之后才能认领数据
        std::lock_guard<std::mutex> lock(s_rx_mu);
        sub.rx.clear();
        sub.head = 0;
        sub.ended = false;
        sub.overflow = false;
        muse_link_stream_t id = 0;
        err = muse_link_stream_open(&req, &handlers, &id);
        sub.stream = err == MUSE_LINK_OK ? id : 0;
    }
    if (err == MUSE_LINK_ERR_BUSY) {
        // 刚关掉的旧流还占着流槽（会话任务下一拍才放）：很快再试，不算失败
        sub.retry_at_us = NowUs() + 300000;
        sub.state = MuseChatSubState::Retrying;
        return;
    }
    if (err != MUSE_LINK_OK) {
        ESP_LOGW(kTag, "operation=subscribe stage=open watch=%d err=%d", &sub == &s_watch, static_cast<int>(err));
        sub.retry_at_us = NowUs() + sub.retry_delay_us;
        sub.retry_delay_us = std::min(sub.retry_delay_us * 2, kRetryMaxUs);
        sub.state = MuseChatSubState::Retrying;
        return;
    }
    sub.line.clear();
    sub.skip_line = false;
    sub.seq_live = sub.seq_row = 0;
    sub.state = MuseChatSubState::Opening;
}

// 处理一条订阅流上发生的事：响应头、数据、结束
static void PumpSub(Sub& sub) {
    std::string bytes;
    int head = 0;
    bool ended = false;
    bool overflow = false;
    muse_link_err_t result = MUSE_LINK_OK;
    {
        std::lock_guard<std::mutex> lock(s_rx_mu);
        if (!sub.stream) {
            return;
        }
        bytes.swap(sub.rx);
        head = sub.head;
        sub.head = 0;
        ended = sub.ended;
        result = sub.end_result;
        overflow = sub.overflow;
        sub.overflow = false;
        if (ended) {
            sub.stream = 0;
        }
        if (&sub == &s_cur) {
            std::lock_guard<std::mutex> model(s_mu);
            s_status.rx_bytes = sub.rx_total;
        }
    }
    const bool watch = &sub == &s_watch;
    if (head) {
        if (head >= 200 && head <= 299) {
            ESP_LOGI(kTag, "operation=subscribe result=open watch=%d side=%d status=%d", watch, !sub.session.empty(), head);
            sub.retry_delay_us = kRetryMinUs;
            sub.state = MuseChatSubState::Open;
            if (!watch) {
                std::lock_guard<std::mutex> lock(s_mu);
                s_status.subscribes++;
            }
        } else if (head == 404 && !sub.session.empty()) {
            // 服务端还没有这个旁聊：第一条消息会创建它（同 SDK send_and_wait 的 fresh）
            ESP_LOGI(kTag, "operation=subscribe result=missing");
            DetachSub(sub);
            sub.state = MuseChatSubState::Missing;
            return;
        } else {
            ESP_LOGW(kTag, "operation=subscribe result=refused watch=%d status=%d", watch, head);
            DetachSub(sub);
            sub.retry_at_us = NowUs() + kRejectedRetryUs;
            sub.state = MuseChatSubState::Retrying;
            return;
        }
    }
    if (!bytes.empty()) {
        FeedBytes(sub, bytes);
    }
    if (overflow) {
        ESP_LOGW(kTag, "operation=subscribe result=overflow watch=%d", watch);
        {
            std::lock_guard<std::mutex> lock(s_mu);
            s_status.dropped_lines++;
        }
        DetachSub(sub);
        sub.state = MuseChatSubState::Retrying;
        sub.retry_at_us = NowUs() + kRetryMinUs;
        return;
    }
    if (ended) {
        ESP_LOGI(kTag, "operation=subscribe result=ended watch=%d err=%d", watch, static_cast<int>(result));
        sub.line.clear();
        sub.skip_line = false;
        sub.retry_at_us = NowUs() + sub.retry_delay_us;
        sub.retry_delay_us = std::min(sub.retry_delay_us * 2, kRetryMaxUs);
        sub.state = MuseChatSubState::Retrying;
    }
}

static void ManageSubscriptions() {
    const int64_t now = NowUs();
    const bool wanted = SubscriptionWanted(now);
    std::string want;
    uint32_t epoch = 0;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        want = s_want_session;
        epoch = s_want_epoch;
    }
    // 切了会话：关旧的，按新会话重来
    if (s_cur.epoch != epoch) {
        DetachSub(s_cur);
        s_cur.session = want;
        s_cur.epoch = epoch;
        s_cur.retry_at_us = 0;
        s_cur.retry_delay_us = kRetryMinUs;
        std::lock_guard<std::mutex> lock(s_mu);
        s_status.agent_busy = false;
        s_status.activity_text.clear();
        if (want.empty()) {
            s_status.main_unseen = 0;
        }
    }
    bool current_open = false;
    {
        std::lock_guard<std::mutex> lock(s_rx_mu);
        current_open = s_cur.stream != 0;
    }
    if (!wanted) {
        if (current_open) {
            ESP_LOGI(kTag, "operation=subscribe action=close reason=idle");
        }
        DetachSub(s_cur);
    } else if (!current_open && LinkReady() && s_cur.state != MuseChatSubState::Missing && now >= s_cur.retry_at_us) {
        OpenSub(s_cur);
    } else if (!current_open && !LinkReady() && s_cur.state != MuseChatSubState::Missing) {
        s_cur.state = MuseChatSubState::Off;
    }
    // 主聊天的提示订阅：只在前台看旁聊、且当前会话的订阅已经开着时开（占第二条流）
    // 语音模式不开：第二条流留给朗读
    const bool watch_wanted = s_foreground.load() && !want.empty() && s_cur.state == MuseChatSubState::Open &&
                              LinkReady() && !s_voice_mode.load();
    bool watch_open = false;
    {
        std::lock_guard<std::mutex> lock(s_rx_mu);
        watch_open = s_watch.stream != 0;
    }
    if (!watch_wanted) {
        if (watch_open || s_watch.state != MuseChatSubState::Off) {
            DetachSub(s_watch);
        }
    } else if (!watch_open && now >= s_watch.retry_at_us) {
        s_watch.session.clear();
        OpenSub(s_watch);
    }
    PublishSub();
}

// node id 只保留它自己的字符，拼进 JSON 不用转义（同 ESP32 的 muse_chat_node_field）
static std::string SafeNodeId() {
    std::string out;
    for (char c : s_node_id) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == ':') {
            out.push_back(c);
        }
        if (out.size() >= 64) {
            break;
        }
    }
    return out;
}

static void WriteWavHeader(uint8_t* h, uint32_t pcm_bytes) {
    auto le32 = [](uint8_t* p, uint32_t v) {
        p[0] = v & 0xff;
        p[1] = (v >> 8) & 0xff;
        p[2] = (v >> 16) & 0xff;
        p[3] = (v >> 24) & 0xff;
    };
    auto le16 = [](uint8_t* p, uint16_t v) {
        p[0] = v & 0xff;
        p[1] = (v >> 8) & 0xff;
    };
    std::memcpy(h, "RIFF", 4);
    le32(h + 4, 36 + pcm_bytes);
    std::memcpy(h + 8, "WAVEfmt ", 8);
    le32(h + 16, 16);
    le16(h + 20, 1);  // PCM
    le16(h + 22, 1);  // 单声道
    le32(h + 24, kSampleRate);
    le32(h + 28, kSampleRate * 2);
    le16(h + 32, 2);
    le16(h + 34, 16);
    std::memcpy(h + 36, "data", 4);
    le32(h + 40, pcm_bytes);
}

// 语音便签的 body：{"message":"","output_modality":…,"device":"mcu-wearable","device_id":…,"items":[{…,"data_base64":"…"}]}
static char* BuildVoiceBody(const uint8_t* wav, size_t wav_bytes, const std::string& session, bool voice_modality,
                            size_t* out_len) {
    std::string head = "{\"message\":\"\",\"output_modality\":\"";
    head.append(voice_modality ? "voice" : "text");
    head.append("\",\"device\":\"").append(kSpokenDevice).append("\",\"device_id\":\"").append(SafeNodeId());
    head.append("\",");
    if (!session.empty()) {
        head.append("\"session_id\":");
        AppendJsonString(head, session.c_str());
        head.append(",");
    }
    head.append("\"items\":[{\"type\":\"file\",\"mime_type\":\"audio/wav\",\"filename\":\"voice_note.wav\","
                "\"data_base64\":\"");
    static const char kTail[] = "\"}]}";
    const size_t b64_len = 4 * ((wav_bytes + 2) / 3);
    const size_t total = head.size() + b64_len + sizeof(kTail);  // 含结尾 0
    char* body = reinterpret_cast<char*>(PsramAlloc(total));
    if (!body) {
        return nullptr;
    }
    std::memcpy(body, head.data(), head.size());
    size_t written = 0;
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(body + head.size()), b64_len + 1, &written, wav,
                              wav_bytes) != 0) {
        heap_caps_free(body);
        return nullptr;
    }
    std::memcpy(body + head.size() + written, kTail, sizeof(kTail));
    *out_len = head.size() + written + sizeof(kTail) - 1;
    return body;
}

static std::string BuildTextBody(const std::string& text, const std::string& session, bool voice_modality) {
    std::string body = "{\"message\":";
    AppendJsonString(body, text.c_str());
    body.append(",\"output_modality\":\"").append(voice_modality ? "voice" : "text");
    body.append("\",\"device_id\":\"").append(SafeNodeId()).append("\"");
    if (!session.empty()) {
        body.append(",\"session_id\":");  // 旁聊；没见过的 id 由这条消息创建
        AppendJsonString(body, session.c_str());
    }
    body.append("}");
    return body;
}

// 确认里的用户消息 id（result.message_id / reply_to_message_id，或顶层）
static std::vector<std::string> AckIds(const char* resp, size_t len, const std::string& session, bool* thread_ok) {
    std::vector<std::string> ids;
    // 只看第一行：响应若是 NDJSON，第一行是确认
    const char* nl = static_cast<const char*>(std::memchr(resp, '\n', len));
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_ParseWithLength(resp, nl ? nl - resp : len),
                                                          cJSON_Delete);
    const cJSON* result = cJSON_GetObjectItemCaseSensitive(root.get(), "result");
    const cJSON* obj = cJSON_IsObject(result) ? result : root.get();
    if (!session.empty()) {
        // 旁聊的确认应当带同一个 session_id 与 is_thread:true（同 SDK MuseTurn owns_chat）；不符只记日志
        const char* acked = Str(obj, "session_id");
        *thread_ok = acked && session == acked && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(obj, "is_thread"));
    }
    for (const char* key : {"message_id", "reply_to_message_id"}) {
        if (const char* id = NonEmpty(Str(obj, key))) {
            if (std::find(ids.begin(), ids.end(), id) == ids.end()) {
                ids.emplace_back(id);
            }
        }
    }
    return ids;
}

// ---- 朗读：GET /api/voice/tts-stream?message_id=… 的 MP3，边收边用 minimp3 解码交 PlayPcm -------------

static std::atomic<bool> s_tts_enabled{false};
static std::atomic<bool> s_tts_touched{false};
static std::atomic<bool> s_tts_active{false};
static std::atomic<bool> s_tts_stop{false};
static int s_audio_refs = 0;                       // 只在 Audio 工作线程里读写：录音与朗读共用 AudioClient::Muse
static std::optional<PowerNeedHold> s_play_power;  // 只在 Audio 工作线程里读写

// 在 Audio 工作线程里申请音频；成功后计数加一
static bool AudioAcquireOnWorker(std::function<bool()> still_needed) {
    if (s_audio_refs > 0) {
        s_audio_refs++;
        return true;
    }
    if (!BluetoothAudio_WaitModeReady(3000, still_needed) ||
        !AudioRuntime::GetInstance().Acquire(AudioClient::Muse, std::move(still_needed))) {
        return false;
    }
    s_audio_refs = 1;
    return true;
}

static void AudioReleaseOnWorker() {
    if (s_audio_refs > 0 && --s_audio_refs == 0) {
        AudioRuntime::GetInstance().RequestRelease(AudioClient::Muse);
    }
}

// 把 fn 交给 Audio 工作线程并等它做完（最长 timeout_ms）；超时或投递失败返回 false
static bool RunOnAudioWorker(std::function<bool()> fn, uint32_t timeout_ms) {
    struct Ctx {
        SemaphoreHandle_t done = nullptr;
        std::atomic<bool> result{false};
        ~Ctx() {
            if (done) {
                vSemaphoreDelete(done);
            }
        }
    };
    auto ctx = std::make_shared<Ctx>();
    ctx->done = xSemaphoreCreateBinary();
    if (!ctx->done) {
        return false;
    }
    if (!TaskExecutor::Schedule(
            [ctx, fn = std::move(fn)] {
                ctx->result.store(fn());
                xSemaphoreGive(ctx->done);
            },
            TaskDomain::Audio)) {
        return false;
    }
    if (xSemaphoreTake(ctx->done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return false;
    }
    return ctx->result.load();
}

// 流式收 MP3：会话任务里的回调只往缓冲里拷，朗读任务边收边解
struct TtsStream {
    std::mutex mu;
    uint8_t* data = nullptr;   // PSRAM，kTtsMaxBytes
    size_t len = 0;
    int status = 0;
    bool ended = false;
    muse_link_err_t result = MUSE_LINK_OK;
    bool overflow = false;
    TaskHandle_t waiter = nullptr;
};
static TtsStream s_tts_stream;

static void OnTtsHead(muse_link_stream_t, int status, void*) {
    std::lock_guard<std::mutex> lock(s_tts_stream.mu);
    s_tts_stream.status = status;
    if (s_tts_stream.waiter) {
        xTaskNotifyGive(s_tts_stream.waiter);
    }
}

static void OnTtsData(muse_link_stream_t, const void* data, size_t len, void*) {
    std::lock_guard<std::mutex> lock(s_tts_stream.mu);
    if (s_tts_stream.len + len > kTtsMaxBytes) {
        s_tts_stream.overflow = true;
    } else {
        std::memcpy(s_tts_stream.data + s_tts_stream.len, data, len);
        s_tts_stream.len += len;
    }
    if (s_tts_stream.waiter) {
        xTaskNotifyGive(s_tts_stream.waiter);
    }
}

static void OnTtsEnd(muse_link_stream_t, muse_link_err_t result, void*) {
    std::lock_guard<std::mutex> lock(s_tts_stream.mu);
    s_tts_stream.ended = true;
    s_tts_stream.result = result;
    if (s_tts_stream.waiter) {
        xTaskNotifyGive(s_tts_stream.waiter);
    }
}

// 增量解码：available 是目前已收到的字节数，ended 表示不会再有更多。返回本次播放的采样数。
struct Mp3Player {
    mp3dec_t* dec = nullptr;
    mp3d_sample_t* frame = nullptr;
    size_t offset = 0;
    std::vector<int16_t> chunk;
    int rate = 0;
    bool audio_ready = false;

    ~Mp3Player() {
        delete dec;
        delete[] frame;
    }
    bool Init() {
        dec = new (std::nothrow) mp3dec_t;
        frame = new (std::nothrow) mp3d_sample_t[MINIMP3_MAX_SAMPLES_PER_FRAME];
        if (!dec || !frame) {
            return false;
        }
        mp3dec_init(dec);
        return true;
    }
    // 第一次有声音要放时才申请音频（拿不到就只解不放）
    void Flush(bool final) {
        if (chunk.empty() || rate <= 0) {
            return;
        }
        if (!final && chunk.size() < static_cast<size_t>(rate)) {
            return;  // 攒够约 1 秒再入队
        }
        if (!audio_ready) {
            audio_ready = RunOnAudioWorker(
                [] {
                    if (!AudioAcquireOnWorker([] { return !s_tts_stop.load(); })) {
                        return false;
                    }
                    s_play_power.emplace(PowerNeed::LocalPlayback);
                    return true;
                },
                8000);
            if (!audio_ready) {
                s_tts_stop.store(true);
                chunk.clear();
                return;
            }
        }
        AudioRuntime::GetInstance().Service().PlayPcm(std::move(chunk), rate, true);
        chunk = {};
    }
    size_t Feed(const uint8_t* data, size_t available, bool ended) {
        size_t played = 0;
        // 没结束时留一点余量：不足一帧的尾巴等后面的数据
        while (!s_tts_stop.load() && offset < available && (ended || available - offset >= 4096)) {
            mp3dec_frame_info_t info{};
            const int samples =
                mp3dec_decode_frame(dec, data + offset, static_cast<int>(available - offset), frame, &info);
            if (info.frame_bytes <= 0) {
                if (ended) {
                    offset = available;
                }
                break;
            }
            offset += static_cast<size_t>(info.frame_bytes);
            if (samples <= 0) {
                continue;
            }
            if (rate != 0 && info.hz != rate) {
                Flush(true);
            }
            rate = info.hz;
            for (int i = 0; i < samples; ++i) {
                const int v = info.channels == 2 ? (frame[2 * i] + frame[2 * i + 1]) / 2 : frame[i];
                chunk.push_back(static_cast<int16_t>(v));
            }
            played += static_cast<size_t>(samples);
            Flush(false);
        }
        if (ended && !s_tts_stop.load()) {
            Flush(true);
        }
        return played;
    }
};

static void TtsTask(void* arg) {
    std::unique_ptr<std::string> message_id(static_cast<std::string*>(arg));
    s_tts_stop.store(false);
    Bump();
    PsramBuffer buffer(PsramAlloc(kTtsMaxBytes));
    Mp3Player player;
    size_t played = 0;
    int status = 0;
    int err = -1;
    size_t total = 0;
    bool streamed = false;
    if (buffer && player.Init()) {
        for (const char* prefix : {"/api/voice/tts-stream", "/voice/tts-stream"}) {
            if (s_tts_stop.load()) {
                break;
            }
            std::string path = prefix;
            path.append("?message_id=");
            UrlEncode(path, *message_id);
            muse_link_request_t req = {};
            req.method = "GET";
            req.path = path.c_str();
            req.accept = "audio/mpeg";
            req.timeout_ms = kTtsTimeoutMs;
            {
                std::lock_guard<std::mutex> lock(s_tts_stream.mu);
                s_tts_stream.data = buffer.get();
                s_tts_stream.len = 0;
                s_tts_stream.status = 0;
                s_tts_stream.ended = false;
                s_tts_stream.overflow = false;
                s_tts_stream.waiter = xTaskGetCurrentTaskHandle();
            }
            const muse_link_stream_handlers_t handlers = {OnTtsHead, OnTtsData, OnTtsEnd, nullptr};
            muse_link_stream_t stream = 0;
            const muse_link_err_t opened = muse_link_stream_open(&req, &handlers, &stream);
            if (opened == MUSE_LINK_OK) {
                // 流式：一边收一边解码播放
                streamed = true;
                for (;;) {
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
                    size_t available = 0;
                    bool ended = false;
                    {
                        std::lock_guard<std::mutex> lock(s_tts_stream.mu);
                        available = s_tts_stream.len;
                        ended = s_tts_stream.ended;
                        status = s_tts_stream.status;
                    }
                    if (s_tts_stop.load()) {
                        muse_link_stream_close(stream);
                    }
                    if (status >= 200 && status <= 299) {
                        played += player.Feed(buffer.get(), available, ended);
                    }
                    if (ended) {
                        std::lock_guard<std::mutex> lock(s_tts_stream.mu);
                        err = s_tts_stream.result == MUSE_LINK_OK ? 0 : static_cast<int>(s_tts_stream.result);
                        total = s_tts_stream.len;
                        break;
                    }
                }
            } else {
                // 没有空的流槽（两条订阅都开着）：退回整段取完再放
                status = 0;
                size_t len = 0;
                err = static_cast<int>(muse_link_request(&req, &status, reinterpret_cast<char*>(buffer.get()),
                                                         kTtsMaxBytes, &len));
                total = len;
                if (err == 0 && status >= 200 && status <= 299) {
                    played += player.Feed(buffer.get(), len, true);
                }
            }
            {
                std::lock_guard<std::mutex> lock(s_tts_stream.mu);
                s_tts_stream.waiter = nullptr;
                s_tts_stream.data = nullptr;
            }
            if (!(status == 404 && std::strcmp(prefix, "/api/voice/tts-stream") == 0)) {
                break;  // 旧路径只在新路径 404 时再试（同 SDK stream_tts）
            }
            player.offset = 0;
        }
    }
    buffer.reset();
    if (player.audio_ready) {
        AudioService& audio = AudioRuntime::GetInstance().Service();
        // 等播完（或被打断）：最长 10 分钟
        for (int i = 0; i < 6000 && !audio.IsPlaybackIdle(); ++i) {
            if (s_tts_stop.load()) {
                audio.StopPlayback();
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (s_tts_stop.load()) {
            audio.StopPlayback();
        }
        TaskExecutor::Schedule(
            [] {
                s_play_power.reset();
                AudioReleaseOnWorker();
            },
            TaskDomain::Audio);
    }
    ESP_LOGI(kTag, "operation=tts streamed=%d err=%d status=%d mp3=%u samples=%u stopped=%d", streamed, err, status,
             static_cast<unsigned>(total), static_cast<unsigned>(played), s_tts_stop.load());
    message_id.reset();
    s_tts_active.store(false);
    Bump();
    Notify();
    vTaskDeleteWithCaps(nullptr);
}

static void StartTts(const std::string& message_id) {
    if (message_id.empty() || s_tts_active.exchange(true)) {
        return;
    }
    auto* arg = new (std::nothrow) std::string(message_id);
    if (!arg || FirmwareCreateTask(TtsTask, "muse_tts", kTtsStackBytes, arg, tskIDLE_PRIORITY + 2, nullptr,
                                   tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        delete arg;
        s_tts_active.store(false);
        ESP_LOGW(kTag, "operation=tts stage=create_task result=failed");
    }
}

static void FinishSend(const Outgoing& out, bool ok, int status, const std::vector<std::string>& ids,
                       MuseChatError error) {
    std::lock_guard<std::mutex> lock(s_mu);
    s_status.last_http_status = status;
    // 发送期间用户切走了：本地条目已随切换清掉，只记结果
    const bool same_session = out.session == s_want_session;
    MuseChatEntry* entry = same_session ? FindBySerial(out.serial) : nullptr;
    if (entry) {
        entry->pending = false;
        entry->failed = !ok;
        if (ok && !ids.empty()) {
            entry->id = ids.front();
        }
    }
    std::vector<HeldUser> held;
    held.swap(s_held);
    if (!ok) {
        s_status.send_failures++;
        s_status.phase = MuseChatPhase::Failed;
        s_status.error = error;
    } else if (!same_session) {
        s_status.phase = MuseChatPhase::Idle;
    } else {
        s_turn_user_ids = ids;
        s_turn_reply_id.clear();
        s_turn_task_finished = false;
        s_turn_last_event_us = NowUs();
        s_status.phase = MuseChatPhase::Waiting;
        // 确认之前已经到的回复：父消息是本条的，绑定到本轮
        for (auto it = s_entries.rbegin(); it != s_entries.rend(); ++it) {
            if (it->role == MuseChatRole::Assistant && IsTurnUserId(it->parent.c_str())) {
                s_turn_reply_id = it->id;
                if (!it->text.empty() || it->done) {
                    s_status.phase = MuseChatPhase::Replying;
                }
                break;
            }
        }
    }
    // 发送期间暂存的用户消息：本条的（id 对上）把文字并进本地条目（语音便签的转写），其余照常追加
    for (auto& user : held) {
        if (ok && entry && std::find(ids.begin(), ids.end(), user.id) != ids.end()) {
            if (!user.text.empty()) {
                entry->text = std::move(user.text);
            }
            continue;
        }
        if (!same_session || FindById(user.id) || user.text.empty()) {
            continue;
        }
        MuseChatEntry& added = AppendEntry(MuseChatRole::User);
        added.id = user.id;
        added.text = std::move(user.text);
    }
    Bump();
}

static void ProcessOutbox() {
    Outgoing out;
    bool voice_modality = false;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!s_outbox) {
            return;
        }
        const int64_t now = NowUs();
        const bool sub_settled = s_cur.state == MuseChatSubState::Open || s_cur.state == MuseChatSubState::Missing;
        if (!LinkReady()) {
            if (now - s_outbox->queued_us < kQueueNotConnectedUs) {
                return;
            }
        } else if (!sub_settled && now - s_outbox->queued_us < kWaitSubBeforeSendUs) {
            return;  // 先等订阅打开，免得漏掉回复的开头（新旁聊 404 时不用等）
        }
        out = std::move(*s_outbox);
        s_outbox.reset();
        voice_modality = MuseChatTtsEnabled() || s_voice_mode.load();
        s_turn_voice_modality = voice_modality;
        s_status.phase = MuseChatPhase::Sending;
        s_status.turn_events = 0;
        s_status.turn_deltas = 0;
        s_held.clear();
        Bump();
    }
    if (!LinkReady()) {
        FinishSend(out, false, 0, {}, MuseChatError::NotConnected);
        return;
    }
    if (s_node_id.empty()) {
        const MuseStoreInfo info = MuseStoreGetInfo();
        s_node_id = info.paired && info.node_id[0] ? info.node_id : MuseStoreDefaultNodeId();
    }
    std::unique_ptr<char, HeapFree> resp(reinterpret_cast<char*>(PsramAlloc(kAckRespBytes)));
    std::unique_ptr<char, HeapFree> voice_body;
    std::string text_body;
    size_t body_len = 0;
    const char* body = nullptr;
    try {
        if (out.voice) {
            voice_body.reset(BuildVoiceBody(out.wav.get(), out.wav_bytes, out.session, voice_modality, &body_len));
            out.wav.reset();  // body 已经含了它
            body = voice_body.get();
        } else {
            text_body = BuildTextBody(out.text, out.session, voice_modality);
            body = text_body.c_str();
            body_len = text_body.size();
        }
    } catch (const std::bad_alloc&) {
        body = nullptr;
    }
    if (!body || !resp) {
        FinishSend(out, false, 0, {}, MuseChatError::NoMemory);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_status.sends++;
    }
    const int64_t started = NowUs();
    int status = 0;
    size_t len = 0;
    const int err = MuseServiceRequest("POST", "/chat/stream", body, out.voice ? kVoicePostTimeoutMs : kTextPostTimeoutMs,
                                       &status, resp.get(), kAckRespBytes, &len);
    voice_body.reset();
    const bool ok = err == 0 && status >= 200 && status <= 299;
    std::vector<std::string> ids;
    bool thread_ok = true;
    if (ok) {
        try {
            ids = AckIds(resp.get(), len, out.session, &thread_ok);
        } catch (const std::bad_alloc&) {
        }
    }
    ESP_LOGI(kTag, "operation=send kind=%s side=%d body=%u err=%d status=%d ack_ids=%u thread_ok=%d ms=%u",
             out.voice ? "voice" : "text", !out.session.empty(), static_cast<unsigned>(body_len), err, status,
             static_cast<unsigned>(ids.size()), thread_ok, static_cast<unsigned>((NowUs() - started) / 1000));
    FinishSend(out, ok, status, ids,
               err == static_cast<int>(MUSE_LINK_ERR_NOT_CONNECTED) ? MuseChatError::NotConnected
               : err != 0                                            ? MuseChatError::SendFailed
                                                                     : MuseChatError::Rejected);
    if (ok && !out.session.empty() && s_cur.session == out.session && s_cur.state == MuseChatSubState::Missing) {
        // 新旁聊已由这条消息创建：现在去订阅，打开后补取一次历史（订阅打开前就答完的回复会错过，见 SDK AGENTS.md）
        s_cur.state = MuseChatSubState::Off;
        s_cur.retry_at_us = 0;
        std::lock_guard<std::mutex> lock(s_mu);
        s_catchup_needed = true;
    }
}

// ---- 录音 ---------------------------------------------------------------------------

static std::atomic<MuseChatRecState> s_rec{MuseChatRecState::Idle};
static std::atomic<uint32_t> s_rec_gen{0};
static std::atomic<bool> s_rec_stop{false};       // 用户已松开（或要求取消）
static std::atomic<bool> s_rec_send{false};
static std::atomic<bool> s_rec_ended{false};      // 采集已结束（到上限、读麦失败等）
static std::atomic<int64_t> s_rec_start_us{0};
static std::atomic<size_t> s_rec_bytes{0};
static std::atomic<uint8_t> s_rec_level{0};       // 最近一块的音量（0~100），语音模式的音量条用
static uint8_t* s_rec_buf = nullptr;              // 44 字节 WAV 头 + PCM；Audio 线程分配，audio_input 写，Audio 线程交出
static std::optional<PowerNeedHold> s_rec_power;  // 只在 Audio 工作线程里读写

static void SetRec(MuseChatRecState state) {
    s_rec.store(state);
    std::lock_guard<std::mutex> lock(s_mu);
    s_status.rec = state;
    Bump();
}

static void RecFail(MuseChatError error) {
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_status.error = error;
    }
    SetRec(MuseChatRecState::Idle);
}

static void RecStopOnWorker();

static void RecStartOnWorker(uint32_t gen) {
    auto still = [gen] { return s_rec_gen.load() == gen && !s_rec_stop.load(); };
    s_rec_power.emplace(PowerNeed::LocalMic);
    if (!AudioAcquireOnWorker(still)) {
        s_rec_power.reset();
        if (s_rec_stop.load()) {
            SetRec(MuseChatRecState::Idle);  // 还没开始就松开了
        } else {
            ESP_LOGW(kTag, "operation=record stage=acquire result=unavailable");
            RecFail(MuseChatError::MicUnavailable);
        }
        return;
    }
    if (!s_rec_buf) {
        s_rec_buf = PsramAlloc(kWavHeaderBytes + kRecordMaxPcmBytes);
    }
    if (!s_rec_buf) {
        AudioReleaseOnWorker();
        s_rec_power.reset();
        RecFail(MuseChatError::NoMemory);
        return;
    }
    s_rec_bytes.store(0);
    s_rec_ended.store(false);
    uint8_t* buffer = s_rec_buf;
    std::string error;
    const bool started = AudioRuntime::GetInstance().Service().StartCapture(
        [buffer](const int16_t* pcm, size_t samples) {
            // audio_input 任务：只拷数据
            if (!pcm) {
                s_rec_ended.store(true);
                Notify();
                return false;
            }
            const size_t have = s_rec_bytes.load();
            const size_t room = kRecordMaxPcmBytes - have;
            const size_t bytes = std::min(room, samples * sizeof(int16_t));
            std::memcpy(buffer + kWavHeaderBytes + have, pcm, bytes);
            s_rec_bytes.store(have + bytes);
            // 音量：平均绝对值，按大约 2 倍/格的对数刻度折成 0~100（只给界面看个大概）
            uint64_t sum = 0;
            for (size_t i = 0; i < samples; ++i) {
                sum += static_cast<uint32_t>(pcm[i] < 0 ? -pcm[i] : pcm[i]);
            }
            const uint32_t mean = samples ? static_cast<uint32_t>(sum / samples) : 0;
            int level = 0;
            for (uint32_t v = mean; v > 30 && level < 100; v >>= 1) {
                level += 12;
            }
            s_rec_level.store(static_cast<uint8_t>(std::min(level, 100)));
            return have + bytes < kRecordMaxPcmBytes;
        },
        kMuseChatRecordMaxMs, &error);
    if (!started) {
        ESP_LOGW(kTag, "operation=record stage=start result=failed");
        AudioReleaseOnWorker();
        s_rec_power.reset();
        RecFail(MuseChatError::MicUnavailable);
        return;
    }
    s_rec_start_us.store(NowUs());
    SetRec(MuseChatRecState::Recording);
    ESP_LOGI(kTag, "operation=record result=started");
    if (s_rec_stop.load()) {
        SetRec(MuseChatRecState::Stopping);
        RecStopOnWorker();  // 申请音频期间已经松开
    }
}

static void RecStopOnWorker() {
    if (s_rec.load() != MuseChatRecState::Stopping) {
        return;
    }
    AudioRuntime::GetInstance().Service().StopCapture();  // 等结束回调交付完
    AudioReleaseOnWorker();
    s_rec_power.reset();
    const size_t pcm_bytes = s_rec_bytes.load();
    const uint32_t ms = static_cast<uint32_t>(pcm_bytes / (kSampleRate * 2 / 1000));
    const bool send = s_rec_send.load();
    ESP_LOGI(kTag, "operation=record result=stopped ms=%u send=%d", static_cast<unsigned>(ms), send);
    if (!send) {
        SetRec(MuseChatRecState::Idle);
        return;
    }
    if (ms < kMuseChatRecordMinMs) {
        RecFail(MuseChatError::TooShort);
        return;
    }
    WriteWavHeader(s_rec_buf, static_cast<uint32_t>(pcm_bytes));
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_outbox) {
            s_status.error = MuseChatError::Busy;  // 不该发生：开始录音时已检查
        } else {
            MuseChatEntry& entry = AppendEntry(MuseChatRole::User);
            entry.from_device = true;
            entry.voice = true;
            entry.pending = true;
            char label[48];
            std::snprintf(label, sizeof(label), "%u\"", static_cast<unsigned>((ms + 500) / 1000));
            entry.text = label;  // 转写到了（message.user）会替换掉
            Outgoing out;
            out.voice = true;
            out.session = s_want_session;
            out.wav.reset(s_rec_buf);
            s_rec_buf = nullptr;  // 交给发送；下次录音重新分配
            out.wav_bytes = kWavHeaderBytes + pcm_bytes;
            out.serial = entry.serial;
            out.queued_us = NowUs();
            s_status.last_voice_bytes = static_cast<uint32_t>(out.wav_bytes);
            s_status.error = MuseChatError::None;
            s_outbox = std::move(out);
        }
        Bump();
    }
    s_rec_level.store(0);
    SetRec(MuseChatRecState::Idle);
    Notify();
}

// ---- 对话任务 -----------------------------------------------------------------------

static void CheckTurn() {
    const int64_t now = NowUs();
    std::string tts_id;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!TurnActive()) {
            return;
        }
        const MuseChatEntry* reply = s_turn_reply_id.empty() ? nullptr : FindById(s_turn_reply_id);
        const bool reply_done = reply && reply->done;
        const bool quiet = now - s_turn_last_event_us >= kReplyQuietUs;
        // 同 SDK MuseTurn.complete：回复都完整、Muse 不忙，且任务已结束或安静了一会儿
        if (reply_done && !s_status.agent_busy && (s_turn_task_finished || quiet)) {
            s_status.phase = MuseChatPhase::Idle;
            s_keep_until_us.store(now + kIdleCloseUs);
            if (s_turn_voice_modality && (MuseChatTtsEnabled() || s_voice_mode.load())) {
                tts_id = s_turn_reply_id;
            }
            Bump();
        } else if (now - s_turn_last_event_us >= kReplyTimeoutUs) {
            s_status.phase = MuseChatPhase::Failed;
            s_status.error = MuseChatError::NoReply;
            s_keep_until_us.store(now + kIdleCloseUs);
            Bump();
        }
    }
    if (!tts_id.empty()) {
        StartTts(tts_id);
    }
}

static void LoadPrefs() {
    // NVS 只能在内部 RAM 栈的任务里读
    TaskExecutor::Schedule(
        [] {
            Settings settings(kPrefsNamespace, false);
            const bool enabled = settings.GetBool(kTtsKey, false);
            if (!s_tts_touched.load()) {
                s_tts_enabled.store(enabled);
            }
        },
        TaskDomain::Storage);
    LoadLocalChats();
    EnsureHideLoaded();
}

// 当前会话的历史：订阅打开后取（之间到的事件按 id 去重）；订阅迟迟不开也先取
static void MaybeLoadHistory() {
    std::string session;
    bool initial = false;
    bool catchup = false;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        const bool open = s_cur.state == MuseChatSubState::Open;
        initial = s_history_needed &&
                  (open || s_cur.state == MuseChatSubState::Missing || NowUs() - s_want_since_us >= kHistoryWaitSubUs);
        catchup = s_catchup_needed && open;
        if (!initial && !catchup) {
            return;
        }
        if (s_cur.state == MuseChatSubState::Missing && initial) {
            s_history_needed = false;  // 服务端还没有这个旁聊
            return;
        }
        session = s_want_session;
        s_history_needed = false;
        s_catchup_needed = false;
    }
    if (!LinkReady()) {
        std::lock_guard<std::mutex> lock(s_mu);
        s_history_needed |= initial;
        s_catchup_needed |= catchup;
        return;
    }
    LoadSessionHistory(session, catchup && !initial);
}

static void ChatTask(void*) {
    LoadPrefs();
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kTickMs));
        try {
            PumpSub(s_cur);
            PumpSub(s_watch);
            ManageSubscriptions();
            // 录音到了上限（用户还按着）：当作松开
            if (s_rec.load() == MuseChatRecState::Recording && s_rec_ended.load() && !s_rec_stop.load()) {
                MuseChatRecordStop(true);
            }
            MaybeLoadHistory();
            bool refresh = false;
            {
                std::lock_guard<std::mutex> lock(s_mu);
                refresh = s_sessions_requested;
                s_sessions_requested = false;
            }
            if (refresh) {
                if (LinkReady()) {
                    RefreshSessionsWork();
                } else {
                    std::lock_guard<std::mutex> lock(s_mu);
                    s_status.sessions_loading = false;
                    Bump();
                }
            }
            ProcessOutbox();
            PumpSub(s_cur);  // 发送、取历史期间攒下的事件
            CheckTurn();
            PublishSub();
        } catch (const std::bad_alloc&) {
            ESP_LOGE(kTag, "operation=chat_task result=no_memory");
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
}

static bool EnsureTask() {
    if (s_task.load()) {
        return true;
    }
    if (s_task_starting.exchange(true)) {
        return false;
    }
    TaskHandle_t handle = nullptr;
    const bool ok = FirmwareCreateTask(ChatTask, "muse_chat", kTaskStackBytes, nullptr, tskIDLE_PRIORITY + 2, &handle,
                                       tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
    if (ok) {
        s_task.store(handle);
    } else {
        ESP_LOGE(kTag, "operation=start stage=create_task result=no_memory");
    }
    s_task_starting.store(false);
    return ok;
}

// ---- 对外接口 -----------------------------------------------------------------------

void MuseChatSetForeground(bool foreground) {
    EnsureHideLoaded();  // 设置里的「恢复」要知道条数：进 Muse 页面就读
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_want_since_us == 0) {
            s_want_since_us = NowUs();  // 第一次打开：取历史也先等订阅
        }
    }
    const bool was = s_foreground.exchange(foreground);
    if (was && !foreground) {
        s_keep_until_us.store(NowUs() + kIdleCloseUs);
    }
    if (foreground) {
        EnsureTask();
    }
    Notify();
}

MuseChatStatus MuseChatGetStatus() {
    MuseChatStatus status;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        status = s_status;
        status.entries = static_cast<uint32_t>(s_entries.size());
        status.session = s_want_session;
    }
    status.version = s_version.load();
    status.rec = s_rec.load();
    if (status.rec == MuseChatRecState::Recording) {
        status.record_ms = static_cast<uint32_t>((NowUs() - s_rec_start_us.load()) / 1000);
    }
    status.tts_enabled = s_tts_enabled.load();
    status.tts_active = s_tts_active.load();
    status.voice_mode = s_voice_mode.load();
    status.level = status.rec == MuseChatRecState::Recording ? s_rec_level.load() : 0;
    return status;
}

uint32_t MuseChatVersion() {
    return s_version.load();
}

std::vector<MuseChatEntry> MuseChatGetEntries() {
    std::lock_guard<std::mutex> lock(s_mu);
    std::vector<MuseChatEntry> out;
    out.reserve(s_entries.size());
    for (const auto& entry : s_entries) {
        if (!s_hide.MessageHidden(s_want_session, entry.id)) {
            out.push_back(entry);
        }
    }
    return out;
}

void MuseChatRefreshSessions() {
    if (!EnsureTask()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_status.sessions_loading) {
            return;
        }
        s_sessions_requested = true;
        s_status.sessions_loading = true;
        Bump();
    }
    Notify();
}

std::vector<MuseChatSession> MuseChatGetSessions() {
    std::lock_guard<std::mutex> lock(s_mu);
    if (!s_sessions.empty()) {
        return s_sessions;
    }
    // 还没刷新过：至少有主聊天与本机新建的旁聊
    std::vector<MuseChatSession> list(1);
    list[0].main = true;
    for (auto it = s_local_chats.rbegin(); it != s_local_chats.rend(); ++it) {
        if (s_hide.IsRemoved(it->first)) {
            continue;
        }
        MuseChatSession local;
        local.id = it->first;
        local.title = it->second;
        local.local = true;
        list.push_back(std::move(local));
    }
    return list;
}

// 切到某个会话（调用方持 s_mu，已确认不在发送中）：换 epoch 让对话任务关旧订阅开新订阅
static void SwitchSessionLocked(const std::string& id, const std::string& title) {
    s_want_session = id;
    s_want_epoch++;
    s_want_since_us = NowUs();
    std::string shown = LocalTitle(id);
    if (shown.empty()) {
        shown = Snippet(Clean(title.c_str()), kMuseChatTitleMaxBytes);
    }
    s_status.title = id.empty() ? std::string() : shown;
    s_entries.clear();
    ResetTurn();
    s_status.phase = MuseChatPhase::Idle;
    s_status.error = MuseChatError::None;
    s_status.agent_busy = false;
    s_status.activity_text.clear();
    s_history_needed = true;
    s_catchup_needed = false;
    Bump();
}

bool MuseChatOpenSession(const std::string& id, const std::string& title) try {
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_outbox || s_status.phase == MuseChatPhase::Sending) {
            return false;
        }
        SwitchSessionLocked(id, title);
    }
    ESP_LOGI(kTag, "operation=open_session side=%d", !id.empty());
    EnsureTask();
    Notify();
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

std::string MuseChatNewSideChat(const std::string& title) try {
    uint8_t rnd[16];
    esp_fill_random(rnd, sizeof(rnd));
    rnd[6] = (rnd[6] & 0x0f) | 0x40;  // UUIDv4
    rnd[8] = (rnd[8] & 0x3f) | 0x80;
    char id[37];
    std::snprintf(id, sizeof(id), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", rnd[0], rnd[1],
                  rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7], rnd[8], rnd[9], rnd[10], rnd[11], rnd[12], rnd[13],
                  rnd[14], rnd[15]);
    std::string clean = Snippet(Clean(title.c_str()), kMuseChatTitleMaxBytes);
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_outbox || s_status.phase == MuseChatPhase::Sending) {
            return {};
        }
        s_local_chats.emplace_back(id, clean);
        while (s_local_chats.size() > kLocalChatsMax) {
            s_local_chats.erase(s_local_chats.begin());
        }
        // 列表里立刻能看到
        MuseChatSession local;
        local.id = id;
        local.title = clean;
        local.local = true;
        if (!s_sessions.empty()) {
            s_sessions.insert(s_sessions.begin() + 1, local);
            s_status.sessions = static_cast<uint32_t>(s_sessions.size());
        }
    }
    SaveLocalChats();
    if (!MuseChatOpenSession(id, clean)) {
        return {};
    }
    {
        // 新 id：服务端一定还没有，不必先去撞 404
        std::lock_guard<std::mutex> lock(s_mu);
        s_history_needed = false;
    }
    ESP_LOGI(kTag, "operation=new_side_chat title_bytes=%u", static_cast<unsigned>(clean.size()));
    return id;
} catch (const std::bad_alloc&) {
    return {};
}

MuseChatError MuseChatSendText(const std::string& input) try {
    std::string text = Clean(input.c_str());
    while (!text.empty() && (text.back() == ' ' || text.back() == '\n')) {
        text.pop_back();
    }
    if (text.empty()) {
        return MuseChatError::TooShort;
    }
    if (input.size() > kMuseChatInputMaxBytes) {
        return MuseChatError::TooLong;
    }
    if (muse_link_get_state() != MUSE_LINK_STATE_REGISTERED) {
        return MuseChatError::NotConnected;
    }
    if (!EnsureTask()) {
        return MuseChatError::NoMemory;
    }
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_outbox || s_status.phase == MuseChatPhase::Sending) {
            return MuseChatError::Busy;
        }
        MuseChatEntry& entry = AppendEntry(MuseChatRole::User);
        entry.from_device = true;
        entry.pending = true;
        entry.text = text;
        Outgoing out;
        out.session = s_want_session;
        out.text = std::move(text);
        out.serial = entry.serial;
        out.queued_us = NowUs();
        s_outbox = std::move(out);
        s_status.error = MuseChatError::None;
        Bump();
    }
    Notify();
    return MuseChatError::None;
} catch (const std::bad_alloc&) {
    return MuseChatError::NoMemory;
}

MuseChatError MuseChatRecordStart() {
    if (muse_link_get_state() != MUSE_LINK_STATE_REGISTERED) {
        return MuseChatError::NotConnected;
    }
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_outbox || s_status.phase == MuseChatPhase::Sending) {
            return MuseChatError::Busy;
        }
    }
    MuseChatRecState expected = MuseChatRecState::Idle;
    if (!s_rec.compare_exchange_strong(expected, MuseChatRecState::Starting)) {
        return MuseChatError::Busy;
    }
    if (!EnsureTask()) {
        s_rec.store(MuseChatRecState::Idle);
        return MuseChatError::NoMemory;
    }
    MuseChatStopSpeaking();  // 说话前停掉朗读
    const uint32_t gen = s_rec_gen.fetch_add(1) + 1;
    s_rec_stop.store(false);
    s_rec_send.store(false);
    s_rec_ended.store(false);
    s_rec_bytes.store(0);
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_status.rec = MuseChatRecState::Starting;
        s_status.error = MuseChatError::None;
        Bump();
    }
    if (!TaskExecutor::Schedule([gen] { RecStartOnWorker(gen); }, TaskDomain::Audio)) {
        SetRec(MuseChatRecState::Idle);
        return MuseChatError::Busy;
    }
    Notify();
    return MuseChatError::None;
}

void MuseChatRecordStop(bool send) {
    const MuseChatRecState state = s_rec.load();
    if (state != MuseChatRecState::Starting && state != MuseChatRecState::Recording) {
        return;
    }
    s_rec_send.store(send);
    s_rec_stop.store(true);
    if (state == MuseChatRecState::Starting) {
        return;  // 申请音频的那一步会看到停止标志
    }
    MuseChatRecState expected = MuseChatRecState::Recording;
    if (!s_rec.compare_exchange_strong(expected, MuseChatRecState::Stopping)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_status.rec = MuseChatRecState::Stopping;
        Bump();
    }
    if (!TaskExecutor::Schedule(RecStopOnWorker, TaskDomain::Audio)) {
        ESP_LOGE(kTag, "operation=record stage=stop_schedule result=unavailable");
    }
}

bool MuseChatTtsEnabled() {
    return s_tts_enabled.load();
}

void MuseChatSetTtsEnabled(bool enabled) {
    s_tts_touched.store(true);
    s_tts_enabled.store(enabled);
    Bump();
    if (!enabled) {
        MuseChatStopSpeaking();
    }
    TaskExecutor::Schedule(
        [] {
            Settings settings(kPrefsNamespace, true);
            if (!settings.SetBool(kTtsKey, s_tts_enabled.load()) || !settings.Commit()) {
                ESP_LOGW(kTag, "operation=save_prefs result=failed");
            }
        },
        TaskDomain::Storage);
}

void MuseChatSetVoiceMode(bool enabled) {
    if (s_voice_mode.exchange(enabled) != enabled) {
        ESP_LOGI(kTag, "operation=voice_mode enabled=%d", enabled);
        if (!enabled) {
            MuseChatStopSpeaking();
            MuseChatRecordStop(false);
        }
        Bump();
        Notify();
    }
}

bool MuseChatVoiceMode() {
    return s_voice_mode.load();
}

void MuseChatStopSpeaking() {
    if (s_tts_active.load()) {
        s_tts_stop.store(true);
    }
}

// ---- 本机隐藏与清空：对外接口 ----------------------------------------------------------

// 调用方持 s_mu：已知的会话标题（本机标题 > 列表里的 > 当前标题）
static std::string KnownTitleLocked(const std::string& id) {
    std::string title = LocalTitle(id);
    if (title.empty()) {
        for (const auto& session : s_sessions) {
            if (session.id == id && !session.main) {
                title = session.title;
                break;
            }
        }
    }
    if (title.empty() && id == s_want_session) {
        title = s_status.title;
    }
    return title;
}

static void RequestRefreshLocked() {
    if (!s_status.sessions_loading) {
        s_sessions_requested = true;
        s_status.sessions_loading = true;
    }
}

MuseChatHideResult MuseChatRemoveSession(const std::string& id) try {
    if (id.empty() || !SafeHideId(id)) {
        return MuseChatHideResult::Invalid;  // 主聊天不能移除
    }
    EnsureHideLoaded();
    bool local_changed = false;
    bool was_current = false;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        was_current = s_want_session == id;
        if (was_current && (s_outbox || s_status.phase == MuseChatPhase::Sending)) {
            return MuseChatHideResult::Busy;
        }
        RemovedChat removed;
        removed.id = id;
        std::string title = KnownTitleLocked(id);
        title.resize(MuseUtf8Prefix(title, kRemovedTitleBytes));
        removed.title = title;
        const auto listed = std::find_if(s_sessions.begin(), s_sessions.end(),
                                         [&](const MuseChatSession& s) { return s.id == id; });
        removed.local = IsLocalChat(id) && (listed == s_sessions.end() || listed->messages == 0);
        auto& list = s_hide.removed;
        list.erase(std::remove_if(list.begin(), list.end(), [&](const RemovedChat& r) { return r.id == id; }), list.end());
        list.push_back(std::move(removed));
        while (list.size() > kRemovedMax) {
            list.erase(list.begin());
        }
        // 本机新建旁聊的标题一并删除
        const size_t before = s_local_chats.size();
        s_local_chats.erase(std::remove_if(s_local_chats.begin(), s_local_chats.end(),
                                           [&](const auto& chat) { return chat.first == id; }),
                            s_local_chats.end());
        local_changed = s_local_chats.size() != before;
        if (listed != s_sessions.end()) {
            s_sessions.erase(listed);
            s_status.sessions = static_cast<uint32_t>(s_sessions.size());
        }
        if (was_current) {
            // 正看着的会话被移除：切回主聊天（关掉它的订阅），界面回到会话列表
            SwitchSessionLocked("", "");
        }
        Bump();
    }
    if (local_changed) {
        SaveLocalChats();
    }
    SaveHide(kSaveRemoved);
    ESP_LOGI(kTag, "operation=remove_session current=%d local=%d", was_current, local_changed);
    Notify();
    return MuseChatHideResult::Ok;
} catch (const std::bad_alloc&) {
    return MuseChatHideResult::Busy;
}

MuseChatHideResult MuseChatClearSession(const std::string& id) try {
    if (!SafeHideId(id)) {
        return MuseChatHideResult::Invalid;
    }
    EnsureHideLoaded();
    bool current = false;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        current = s_want_session == id;
        if (current && (s_outbox || s_status.phase == MuseChatPhase::Sending)) {
            return MuseChatHideResult::Busy;
        }
        ClearPoint clear;
        clear.id = id;
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        clear.cut_s = now >= kSaneUnixTime ? now : 0;
        if (current) {
            for (auto it = s_entries.rbegin(); it != s_entries.rend(); ++it) {
                if (!it->id.empty() && SafeHideId(it->id)) {
                    clear.last_id = it->id;
                    break;
                }
            }
        }
        if (!clear.cut_s && clear.last_id.empty()) {
            return MuseChatHideResult::NoClock;
        }
        if (current) {
            // 缓存里现有的都隐藏（本次开机内）：流式中的回复之后再来事件也不会冒出来
            for (const auto& entry : s_entries) {
                if (!entry.id.empty()) {
                    s_hide.cleared_ids.emplace_back(id, entry.id);
                }
            }
            while (s_hide.cleared_ids.size() > kClearedIdsMax) {
                s_hide.cleared_ids.erase(s_hide.cleared_ids.begin());
            }
            s_entries.clear();
            ResetTurn();
            s_status.phase = MuseChatPhase::Idle;
            s_status.error = MuseChatError::None;
        }
        auto& list = s_hide.clears;
        list.erase(std::remove_if(list.begin(), list.end(), [&](const ClearPoint& c) { return c.id == id; }), list.end());
        list.push_back(std::move(clear));
        while (list.size() > kClearsMax) {
            list.erase(list.begin());
        }
        for (auto& session : s_sessions) {
            if (session.id == id) {
                session.preview.clear();
                session.when.clear();
                session.messages = 0;
            }
        }
        Bump();
    }
    SaveHide(kSaveClears);
    ESP_LOGI(kTag, "operation=clear_session side=%d current=%d", !id.empty(), current);
    return MuseChatHideResult::Ok;
} catch (const std::bad_alloc&) {
    return MuseChatHideResult::Busy;
}

MuseChatHideResult MuseChatHideMessage(const std::string& message_id) try {
    if (message_id.empty()) {
        return MuseChatHideResult::Invalid;
    }
    EnsureHideLoaded();
    {
        std::lock_guard<std::mutex> lock(s_mu);
        const uint64_t packed = PackHidden(s_want_session, message_id);
        auto& list = s_hide.msgs;
        list.erase(std::remove(list.begin(), list.end(), packed), list.end());
        list.push_back(packed);
        while (list.size() > kHiddenMsgsMax) {
            list.erase(list.begin());
        }
        Bump();
    }
    SaveHide(kSaveMsgs);
    ESP_LOGI(kTag, "operation=hide_message");
    return MuseChatHideResult::Ok;
} catch (const std::bad_alloc&) {
    return MuseChatHideResult::Busy;
}

// 调用方持 s_mu。返回撤销了几项；what 记下要重写哪些键。
static size_t RestoreLocked(const std::string& id, uint8_t& what, bool& local_changed) {
    size_t restored = 0;
    auto& removed = s_hide.removed;
    for (auto it = removed.begin(); it != removed.end();) {
        if (it->id == id) {
            if (it->local && !IsLocalChat(id)) {
                s_local_chats.emplace_back(id, it->title);
                while (s_local_chats.size() > kLocalChatsMax) {
                    s_local_chats.erase(s_local_chats.begin());
                }
                local_changed = true;
            }
            it = removed.erase(it);
            what |= kSaveRemoved;
            ++restored;
        } else {
            ++it;
        }
    }
    const size_t clears = s_hide.clears.size();
    s_hide.clears.erase(std::remove_if(s_hide.clears.begin(), s_hide.clears.end(),
                                       [&](const ClearPoint& c) { return c.id == id; }),
                        s_hide.clears.end());
    if (s_hide.clears.size() != clears) {
        what |= kSaveClears;
        ++restored;
    }
    s_hide.cleared_ids.erase(std::remove_if(s_hide.cleared_ids.begin(), s_hide.cleared_ids.end(),
                                            [&](const auto& c) { return c.first == id; }),
                             s_hide.cleared_ids.end());
    const uint32_t session_hash = Fnv32(id) & 0xFFFFu;
    const size_t msgs = s_hide.msgs.size();
    s_hide.msgs.erase(std::remove_if(s_hide.msgs.begin(), s_hide.msgs.end(),
                                     [&](uint64_t v) { return (v & 0xFFFFu) == session_hash; }),
                      s_hide.msgs.end());
    if (s_hide.msgs.size() != msgs) {
        what |= kSaveMsgs;
        restored += msgs - s_hide.msgs.size();
    }
    return restored;
}

// 恢复之后：当前会话重新取历史（以前藏起来的会补回来），会话列表重新刷新
static void AfterRestoreLocked(bool current_affected) {
    if (current_affected) {
        s_entries.clear();
        s_history_needed = true;
        s_want_since_us = NowUs() - kHistoryWaitSubUs;  // 订阅已开着时立刻取
    }
    RequestRefreshLocked();
    Bump();
}

bool MuseChatRestoreSession(const std::string& id) try {
    EnsureHideLoaded();
    uint8_t what = 0;
    bool local_changed = false;
    size_t restored = 0;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        restored = RestoreLocked(id, what, local_changed);
        if (restored) {
            AfterRestoreLocked(id == s_want_session && s_outbox == std::nullopt &&
                               s_status.phase != MuseChatPhase::Sending);
        }
    }
    if (local_changed) {
        SaveLocalChats();
    }
    if (what) {
        SaveHide(what);
    }
    ESP_LOGI(kTag, "operation=restore_session side=%d restored=%u", !id.empty(), static_cast<unsigned>(restored));
    EnsureTask();
    Notify();
    return restored > 0;
} catch (const std::bad_alloc&) {
    return false;
}

size_t MuseChatRestoreAll() try {
    EnsureHideLoaded();
    bool local_changed = false;
    size_t restored = 0;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        for (const auto& r : s_hide.removed) {
            if (r.local && !IsLocalChat(r.id)) {
                s_local_chats.emplace_back(r.id, r.title);
                local_changed = true;
            }
        }
        while (s_local_chats.size() > kLocalChatsMax) {
            s_local_chats.erase(s_local_chats.begin());
        }
        restored = s_hide.removed.size() + s_hide.clears.size() + s_hide.msgs.size();
        s_hide.removed.clear();
        s_hide.clears.clear();
        s_hide.msgs.clear();
        s_hide.cleared_ids.clear();
        AfterRestoreLocked(s_outbox == std::nullopt && s_status.phase != MuseChatPhase::Sending);
    }
    if (local_changed) {
        SaveLocalChats();
    }
    SaveHide(kSaveRemoved | kSaveClears | kSaveMsgs);
    ESP_LOGI(kTag, "operation=restore_all restored=%u", static_cast<unsigned>(restored));
    EnsureTask();
    Notify();
    return restored;
} catch (const std::bad_alloc&) {
    return 0;
}

std::vector<MuseChatHiddenInfo> MuseChatGetHidden() {
    EnsureHideLoaded();
    std::lock_guard<std::mutex> lock(s_mu);
    std::vector<MuseChatHiddenInfo> out;
    auto find = [&](const std::string& id) -> MuseChatHiddenInfo& {
        for (auto& info : out) {
            if (!info.other && info.id == id) {
                return info;
            }
        }
        MuseChatHiddenInfo info;
        info.id = id;
        info.main = id.empty();
        out.push_back(std::move(info));
        return out.back();
    };
    for (const auto& r : s_hide.removed) {
        MuseChatHiddenInfo& info = find(r.id);
        info.removed = true;
        info.title = r.title;
    }
    for (const auto& c : s_hide.clears) {
        find(c.id).cleared = true;
    }
    // 隐藏的消息只存了会话 id 的哈希：在已知的会话里找它属于谁
    std::vector<std::string> known = {std::string(), s_want_session};
    for (const auto& r : s_hide.removed) {
        known.push_back(r.id);
    }
    for (const auto& c : s_hide.clears) {
        known.push_back(c.id);
    }
    for (const auto& session : s_sessions) {
        known.push_back(session.id);
    }
    for (const auto& chat : s_local_chats) {
        known.push_back(chat.first);
    }
    uint32_t other = 0;
    for (uint64_t v : s_hide.msgs) {
        const std::string* owner = nullptr;
        for (const auto& id : known) {
            if ((Fnv32(id) & 0xFFFFu) == (v & 0xFFFFu)) {
                owner = &id;
                break;
            }
        }
        if (owner) {
            find(*owner).hidden_messages++;
        } else {
            ++other;
        }
    }
    for (auto& info : out) {
        if (info.title.empty() && !info.main) {
            info.title = KnownTitleLocked(info.id);
        }
    }
    if (other) {
        MuseChatHiddenInfo info;
        info.other = true;
        info.hidden_messages = other;
        out.push_back(std::move(info));
    }
    return out;
}

MuseChatHideCounts MuseChatGetHideCounts() {
    EnsureHideLoaded();
    MuseChatHideCounts counts;
    std::lock_guard<std::mutex> lock(s_mu);
    counts.removed = static_cast<uint32_t>(s_hide.removed.size());
    counts.cleared = static_cast<uint32_t>(s_hide.clears.size());
    counts.messages = static_cast<uint32_t>(s_hide.msgs.size());
    counts.loaded = s_hide_loaded;
    counts.save_failures = s_hide_save_failures.load();
    return counts;
}

const char* MuseChatHideResultName(MuseChatHideResult result) {
    switch (result) {
        case MuseChatHideResult::Ok:
            return "ok";
        case MuseChatHideResult::Invalid:
            return "invalid";
        case MuseChatHideResult::Busy:
            return "busy";
        case MuseChatHideResult::NoClock:
            return "no_clock";
    }
    return "?";
}

static std::atomic<MuseChatUiRequest> s_ui_request{MuseChatUiRequest::None};

void MuseChatPostUiRequest(MuseChatUiRequest request) {
    s_ui_request.store(request);
}

MuseChatUiRequest MuseChatTakeUiRequest() {
    return s_ui_request.exchange(MuseChatUiRequest::None);
}

const char* MuseChatErrorName(MuseChatError error) {
    switch (error) {
        case MuseChatError::None: return "none";
        case MuseChatError::NotConnected: return "not_connected";
        case MuseChatError::Busy: return "busy";
        case MuseChatError::MicUnavailable: return "mic_unavailable";
        case MuseChatError::TooShort: return "too_short";
        case MuseChatError::SendFailed: return "send_failed";
        case MuseChatError::Rejected: return "rejected";
        case MuseChatError::NoReply: return "no_reply";
        case MuseChatError::NoMemory: return "no_memory";
        case MuseChatError::TooLong: return "too_long";
    }
    return "?";
}

const char* MuseChatSubStateName(MuseChatSubState state) {
    switch (state) {
        case MuseChatSubState::Off: return "off";
        case MuseChatSubState::Opening: return "opening";
        case MuseChatSubState::Open: return "open";
        case MuseChatSubState::Retrying: return "retrying";
        case MuseChatSubState::Missing: return "missing";
    }
    return "?";
}

const char* MuseChatPhaseName(MuseChatPhase phase) {
    switch (phase) {
        case MuseChatPhase::Idle: return "idle";
        case MuseChatPhase::Sending: return "sending";
        case MuseChatPhase::Waiting: return "waiting";
        case MuseChatPhase::Replying: return "replying";
        case MuseChatPhase::Failed: return "failed";
    }
    return "?";
}

const char* MuseChatRecStateName(MuseChatRecState state) {
    switch (state) {
        case MuseChatRecState::Idle: return "idle";
        case MuseChatRecState::Starting: return "starting";
        case MuseChatRecState::Recording: return "recording";
        case MuseChatRecState::Stopping: return "stopping";
    }
    return "?";
}
