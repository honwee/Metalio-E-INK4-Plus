#include "business/muse/muse_inbox.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <new>
#include <optional>
#include <cJSON.h>
#include <esp_log.h>
#include "boards/common/storage/sd_access.h"
#include "infra/storage/file_write.h"
#include "infra/storage/sd_paths.h"
#include "sysmgmt/tasks/task_executor.h"

static constexpr const char* kTag = "MuseInbox";
static constexpr size_t kMaxFileBytes = 512 * 1024;

using MessageList = std::vector<MuseMessagePtr>;

static std::mutex s_mutex;
static MuseInboxList s_snapshot = std::make_shared<const MessageList>();
static uint32_t s_next_id = 1;
static bool s_loaded = false;   // 已与 SD 上的文件合并过
static bool s_dirty = false;    // 有未落盘的修改
static bool s_running = false;  // 后台任务在跑
static std::unique_ptr<SdAccessDeferredTransaction> s_access;  // 新消息到达后预留，待机卸卡会等它写完
static std::atomic<uint32_t> s_version{0};
static std::atomic<uint32_t> s_unread{0};
static std::atomic<uint32_t> s_latest_arrival{0};
static std::atomic<void (*)(uint32_t)> s_urgent_listener{nullptr};

// 调用方持有 s_mutex
static void PublishLocked(MessageList&& list) {
    uint32_t unread = 0;
    for (const auto& message : list) {
        unread += message->read ? 0 : 1;
    }
    s_snapshot = std::make_shared<const MessageList>(std::move(list));
    s_unread.store(unread);
    s_version.fetch_add(1);
}

// 统一换行、去掉控制字符与首尾空白；max_bytes 为 0 表示不截断。
static std::string Clean(const char* text, size_t max_bytes, bool single_line) {
    std::string out;
    if (!text) {
        return out;
    }
    out.reserve(std::strlen(text));
    for (const char* p = text; *p; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        if (c == '\r') {
            if (p[1] != '\n') {
                out.push_back(single_line ? ' ' : '\n');
            }
        } else if (c == '\n') {
            out.push_back(single_line ? ' ' : '\n');
        } else if (c == '\t') {
            out.push_back(' ');
        } else if (c >= 0x20 && c != 0x7f) {
            out.push_back(static_cast<char>(c));
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\n')) {
        out.pop_back();
    }
    size_t start = 0;
    while (start < out.size() && (out[start] == ' ' || out[start] == '\n')) {
        ++start;
    }
    out.erase(0, start);
    if (max_bytes && out.size() > max_bytes) {
        out.resize(SdUtf8PrefixLength(out.c_str(), max_bytes));
    }
    return out;
}

// ---- 文件格式 ---------------------------------------------------------------------
// {"version":1,"messages":[{"id":3,"time":1765600000,"read":false,"urgent":false,"brief":0,
//   "title":"…","source":"…","text":"…"}, …]}   最新的在前；brief 非 0 时是对应简报的 id

static void AppendJsonString(std::string& out, const std::string& text) {
    out.push_back('"');
    for (const char ch : text) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(ch);
        } else if (c == '\n') {
            out.append("\\n");
        } else if (c < 0x20) {
            char escaped[8];
            std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
            out.append(escaped);
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('"');
}

static std::string Serialize(const MessageList& list) {
    std::string out;
    size_t estimate = 64;
    for (const auto& message : list) {
        estimate += message->text.size() + message->title.size() + message->source.size() + 128;
    }
    out.reserve(estimate + estimate / 16);
    out.append("{\"version\":1,\"messages\":[");
    bool first = true;
    for (const auto& message : list) {
        char head[128];
        std::snprintf(head, sizeof(head),
                      "%s\n{\"id\":%u,\"time\":%lld,\"read\":%s,\"urgent\":%s,\"brief\":%u,\"title\":",
                      first ? "" : ",", static_cast<unsigned>(message->id),
                      static_cast<long long>(message->received_at), message->read ? "true" : "false",
                      message->urgent ? "true" : "false", static_cast<unsigned>(message->brief_id));
        first = false;
        out.append(head);
        AppendJsonString(out, message->title);
        out.append(",\"source\":");
        AppendJsonString(out, message->source);
        out.append(",\"text\":");
        AppendJsonString(out, message->text);
        out.push_back('}');
    }
    out.append("\n]}\n");
    return out;
}

enum class LoadResult { Ok, Unavailable };

// 文件不存在或内容损坏都按空收件箱处理（之后的保存会覆盖它）；只有读不了卡才返回 Unavailable。
static LoadResult LoadFile(MessageList& out) {
    SdAccessTransaction access;
    if (!access) {
        ESP_LOGW(kTag, "operation=load stage=access code=%s", StorageErrorName(access.Error().code));
        return LoadResult::Unavailable;
    }
    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(SD_PATH_MUSE_INBOX, "rb"), std::fclose);
    if (!file) {
        if (errno == ENOENT) {
            return LoadResult::Ok;
        }
        ESP_LOGW(kTag, "operation=load stage=open errno=%d", errno);
        return LoadResult::Unavailable;
    }
    if (std::fseek(file.get(), 0, SEEK_END) != 0) {
        return LoadResult::Unavailable;
    }
    const long size = std::ftell(file.get());
    if (size <= 0 || static_cast<size_t>(size) > kMaxFileBytes || std::fseek(file.get(), 0, SEEK_SET) != 0) {
        ESP_LOGW(kTag, "operation=load stage=size result=ignored bytes=%ld", size);
        return size < 0 ? LoadResult::Unavailable : LoadResult::Ok;
    }
    const size_t bytes = static_cast<size_t>(size);
    std::unique_ptr<char[]> body(new char[bytes + 1]);
    if (std::fread(body.get(), 1, bytes, file.get()) != bytes) {
        ESP_LOGW(kTag, "operation=load stage=read errno=%d", errno);
        return LoadResult::Unavailable;
    }
    body[bytes] = '\0';
    file.reset();
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_ParseWithLength(body.get(), bytes), cJSON_Delete);
    body.reset();
    const cJSON* messages = cJSON_GetObjectItemCaseSensitive(root.get(), "messages");
    if (!cJSON_IsArray(messages)) {
        ESP_LOGW(kTag, "operation=load stage=json result=invalid; starting empty");
        return LoadResult::Ok;
    }
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, messages) {
        if (out.size() >= kMuseInboxCapacity) {
            break;
        }
        const cJSON* id = cJSON_GetObjectItemCaseSensitive(item, "id");
        const cJSON* time = cJSON_GetObjectItemCaseSensitive(item, "time");
        const cJSON* text = cJSON_GetObjectItemCaseSensitive(item, "text");
        const cJSON* title = cJSON_GetObjectItemCaseSensitive(item, "title");
        const cJSON* source = cJSON_GetObjectItemCaseSensitive(item, "source");
        if (!cJSON_IsNumber(id) || id->valuedouble < 1 || id->valuedouble > 4294967295.0 || !cJSON_IsString(text) ||
            std::strlen(text->valuestring) > kMuseTextMaxBytes) {
            continue;
        }
        auto message = std::make_shared<MuseMessage>();
        message->id = static_cast<uint32_t>(id->valuedouble);
        message->received_at = cJSON_IsNumber(time) && time->valuedouble > 0 ? static_cast<int64_t>(time->valuedouble) : 0;
        message->read = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "read"));
        message->urgent = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "urgent"));
        const cJSON* brief = cJSON_GetObjectItemCaseSensitive(item, "brief");
        message->brief_id = cJSON_IsNumber(brief) && brief->valuedouble >= 1 && brief->valuedouble <= 4294967295.0
                                ? static_cast<uint32_t>(brief->valuedouble)
                                : 0;
        message->text = Clean(text->valuestring, 0, false);
        message->title = Clean(cJSON_IsString(title) ? title->valuestring : "", kMuseTitleMaxBytes, true);
        message->source = Clean(cJSON_IsString(source) ? source->valuestring : "", kMuseSourceMaxBytes, true);
        if (!message->text.empty()) {
            out.push_back(std::move(message));
        }
    }
    return LoadResult::Ok;
}

static bool SaveFile(const MessageList& list) {
    {
        SdAccessTransaction access;
        if (!access) {
            return false;
        }
        if (SdEnsureDirectory(SD_PATH_MUSE) != 1) {
            ESP_LOGW(kTag, "operation=save stage=directory errno=%d", errno);
            return false;
        }
    }
    const std::string text = Serialize(list);
    return WriteFileAtomic(SD_PATH_MUSE_INBOX, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

// 开机后到读卡完成之间到达的消息在前，文件里的旧消息接在后面；id 冲突的旧消息换新 id。
// 调用方持有 s_mutex
static void MergeLoadedLocked(MessageList&& loaded) {
    MessageList merged(*s_snapshot);
    uint32_t highest = s_next_id - 1;
    for (const auto& message : loaded) {
        highest = std::max(highest, message->id);
    }
    s_next_id = highest + 1;
    for (auto& message : loaded) {
        if (merged.size() >= kMuseInboxCapacity) {
            break;
        }
        const bool clash = std::any_of(merged.begin(), merged.end(),
                                       [&](const MuseMessagePtr& other) { return other->id == message->id; });
        if (clash) {
            auto renamed = std::make_shared<MuseMessage>(*message);
            renamed->id = s_next_id++;
            merged.push_back(std::move(renamed));
        } else {
            merged.push_back(std::move(message));
        }
    }
    PublishLocked(std::move(merged));
}

static void InboxWorker() {
    try {
        std::optional<SdAccessTransaction> transaction;
        for (;;) {
            bool need_load = false;
            bool need_save = false;
            MuseInboxList to_save;
            std::unique_ptr<SdAccessDeferredTransaction> deferred;
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                deferred = std::move(s_access);
                need_load = !s_loaded;
                if (!need_load && s_dirty) {
                    to_save = s_snapshot;
                    s_dirty = false;
                    need_save = true;
                }
                if (!need_load && !need_save) {
                    s_running = false;
                    return;
                }
            }
            if (deferred && *deferred && !transaction) {
                transaction.emplace(*deferred);
            }
            if (need_load) {
                MessageList loaded;
                const LoadResult result = LoadFile(loaded);
                std::lock_guard<std::mutex> lock(s_mutex);
                if (result != LoadResult::Ok) {
                    // 读不了卡：保持仅内存，下次有新消息时再试；不保存，免得覆盖卡上的历史
                    s_running = false;
                    return;
                }
                MergeLoadedLocked(std::move(loaded));
                s_loaded = true;
                ESP_LOGI(kTag, "operation=load result=ok messages=%u unread=%u",
                         static_cast<unsigned>(s_snapshot->size()), static_cast<unsigned>(s_unread.load()));
            } else if (!SaveFile(*to_save)) {
                ESP_LOGW(kTag, "operation=save result=failed; kept in memory");
                std::lock_guard<std::mutex> lock(s_mutex);
                s_dirty = true;
                s_running = false;
                return;
            }
        }
    } catch (const std::bad_alloc&) {
        ESP_LOGE(kTag, "operation=worker result=no_memory");
        std::lock_guard<std::mutex> lock(s_mutex);
        s_access.reset();
        s_running = false;
    }
}

// 调用方持有 s_mutex
static void StartWorkerLocked() {
    if (s_running) {
        return;
    }
    s_running = true;
    if (!TaskExecutor::Schedule(InboxWorker, TaskDomain::Storage)) {
        s_running = false;
        s_access.reset();
        ESP_LOGW(kTag, "operation=worker stage=submit result=unavailable");
    }
}

void MuseInboxInit() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_loaded) {
        StartWorkerLocked();
    }
}

MuseInboxAddResult MuseInboxAdd(const char* title, const char* source, const char* text, bool urgent,
                                uint32_t* id, uint32_t brief_id) try {
    if (!text || std::strlen(text) > kMuseTextMaxBytes) {
        return text ? MuseInboxAddResult::TextTooLong : MuseInboxAddResult::EmptyText;
    }
    auto message = std::make_shared<MuseMessage>();
    message->text = Clean(text, 0, false);
    if (message->text.empty()) {
        return MuseInboxAddResult::EmptyText;
    }
    message->title = Clean(title, kMuseTitleMaxBytes, true);
    message->source = Clean(source, kMuseSourceMaxBytes, true);
    message->urgent = urgent;
    message->brief_id = brief_id;
    const std::time_t now = std::time(nullptr);
    message->received_at = now >= kMuseMinValidEpoch ? static_cast<int64_t>(now) : 0;
    uint32_t assigned = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        assigned = message->id = s_next_id++;
        MessageList list;
        list.reserve(std::min(kMuseInboxCapacity, s_snapshot->size() + 1));
        list.push_back(std::move(message));
        for (const auto& older : *s_snapshot) {
            if (list.size() >= kMuseInboxCapacity) {
                break;
            }
            list.push_back(older);
        }
        auto access = s_access ? nullptr : std::make_unique<SdAccessDeferredTransaction>();
        PublishLocked(std::move(list));
        s_latest_arrival.store(assigned);
        s_dirty = true;
        if (access && *access) {
            s_access = std::move(access);
        }
        StartWorkerLocked();
    }
    if (id) {
        *id = assigned;
    }
    ESP_LOGI(kTag, "operation=add id=%u urgent=%d brief=%u text_bytes=%u unread=%u", static_cast<unsigned>(assigned),
             urgent, static_cast<unsigned>(brief_id), static_cast<unsigned>(std::strlen(text)), static_cast<unsigned>(s_unread.load()));
    if (urgent) {
        if (auto* listener = s_urgent_listener.load()) {
            listener(assigned);
        }
    }
    return MuseInboxAddResult::Ok;
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=add result=no_memory");
    return MuseInboxAddResult::NoMemory;
}

MuseInboxList MuseInboxGet() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_snapshot;
}

uint32_t MuseInboxVersion() {
    return s_version.load();
}

uint32_t MuseInboxLatestArrivalId() {
    return s_latest_arrival.load();
}

uint32_t MuseInboxUnreadCount() {
    return s_unread.load();
}

void MuseInboxMarkRead(uint32_t id) try {
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto found = std::find_if(s_snapshot->begin(), s_snapshot->end(),
                                    [id](const MuseMessagePtr& message) { return message->id == id; });
    if (found == s_snapshot->end() || (*found)->read) {
        return;
    }
    MessageList list(*s_snapshot);
    auto updated = std::make_shared<MuseMessage>(**found);
    updated->read = true;
    list[static_cast<size_t>(found - s_snapshot->begin())] = std::move(updated);
    PublishLocked(std::move(list));
    s_dirty = true;
    StartWorkerLocked();
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=mark_read result=no_memory");
}

void MuseInboxSetUrgentListener(void (*listener)(uint32_t id)) {
    s_urgent_listener.store(listener);
}
