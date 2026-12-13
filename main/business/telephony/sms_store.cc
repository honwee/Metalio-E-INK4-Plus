#include "sms_store.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <new>
#include <cJSON.h>
#include <esp_log.h>
#include "boards/common/storage/sd_access.h"
#include "infra/storage/file_write.h"
#include "infra/storage/sd_paths.h"

static constexpr const char* kTag = "SmsStore";
#define SMS_DIR SD_APP_ROOT "/sms"
static constexpr const char* kIndexPath = SMS_DIR "/index.json";
static constexpr size_t kMaxFileBytes = 256 * 1024;
static constexpr size_t kMaxMessages = 300;  // 每个会话保留最近的条数
static constexpr size_t kMaxThreads = 100;   // 超出时删除最久未更新的会话
static constexpr size_t kPreviewChars = 40;

using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

namespace {
struct ThreadFile {
    std::string address;
    uint32_t next_id = 1;
    std::vector<SmsMessage> messages;
};
}  // namespace

static std::mutex s_mutex;  // 保护以下快照
static SmsThreadList s_threads = std::make_shared<const std::vector<SmsThreadSummary>>();
static std::string s_open_key;
static SmsMessageList s_open;
static std::atomic<uint32_t> s_version{0};
static std::atomic<bool> s_loaded{false};
static std::atomic<uint32_t> s_unread{0};

// 以下仅工作任务访问
static std::vector<SmsThreadSummary> s_index;
static uint32_t s_order = 0;

static std::string ThreadPath(const std::string& key) {
    return std::string(SMS_DIR "/t_") + key + ".json";
}

namespace {
enum class ReadStatus : uint8_t { Ok, Missing, IoError, Corrupt };
}  // namespace

static ReadStatus ReadJson(const std::string& path, Json& json) {
    SdAccessTransaction access;
    if (!access) {
        return ReadStatus::IoError;
    }
    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(path.c_str(), "rb"), std::fclose);
    if (!file) {
        return errno == ENOENT ? ReadStatus::Missing : ReadStatus::IoError;
    }
    if (std::fseek(file.get(), 0, SEEK_END) != 0) {
        return ReadStatus::IoError;
    }
    const long size = std::ftell(file.get());
    if (size <= 0 || static_cast<size_t>(size) > kMaxFileBytes) {
        return ReadStatus::Corrupt;
    }
    if (std::fseek(file.get(), 0, SEEK_SET) != 0) {
        return ReadStatus::IoError;
    }
    std::unique_ptr<char[]> body(new char[static_cast<size_t>(size) + 1]);
    if (std::fread(body.get(), 1, static_cast<size_t>(size), file.get()) != static_cast<size_t>(size)) {
        return ReadStatus::IoError;
    }
    body[size] = '\0';
    json.reset(cJSON_ParseWithLength(body.get(), static_cast<size_t>(size)));
    return cJSON_IsObject(json.get()) ? ReadStatus::Ok : ReadStatus::Corrupt;
}

static bool WriteJson(const std::string& path, const cJSON* json) {
    std::unique_ptr<char, decltype(&cJSON_free)> text(cJSON_PrintUnformatted(json), cJSON_free);
    if (!text) {
        ESP_LOGE(kTag, "operation=save stage=json result=no_memory");
        return false;
    }
    {
        SdAccessTransaction access;
        if (!access) {
            LogStorageError(kTag, access.Error());
            return false;
        }
        if (SdEnsureDirectory(SD_APP_ROOT) != 1 || SdEnsureDir(SMS_DIR) != 1) {
            ESP_LOGE(kTag, "operation=save stage=directory errno=%d", errno);
            return false;
        }
    }
    return WriteFileAtomic(path.c_str(), reinterpret_cast<const uint8_t*>(text.get()), std::strlen(text.get()));
}

static void RemoveFile(const std::string& path) {
    SdAccessTransaction access;
    if (access) {
        std::remove(path.c_str());
    }
}

// ---- JSON 编解码 ----

static int64_t NumberOr(const cJSON* object, const char* name, int64_t fallback) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsNumber(item) ? static_cast<int64_t>(item->valuedouble) : fallback;
}

static std::string StringOr(const cJSON* object, const char* name) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsString(item) ? std::string(item->valuestring) : std::string();
}

static bool DecodeMessage(const cJSON* item, SmsMessage& m) {
    if (!cJSON_IsObject(item)) {
        return false;
    }
    m.id = static_cast<uint32_t>(NumberOr(item, "i", 0));
    m.outgoing = NumberOr(item, "o", 0) != 0;
    m.timestamp = NumberOr(item, "t", 0);
    m.received_at = NumberOr(item, "rx", 0);
    m.text = StringOr(item, "x");
    m.read = NumberOr(item, "rd", 0) != 0;
    const int64_t state = NumberOr(item, "st", 0);
    m.state = state >= 0 && state <= static_cast<int64_t>(SmsSendState::Failed) ? static_cast<SmsSendState>(state)
                                                                                 : SmsSendState::None;
    m.parts = static_cast<uint8_t>(NumberOr(item, "p", 0));
    m.parts_sent = static_cast<uint8_t>(NumberOr(item, "ps", 0));
    m.error = static_cast<int>(NumberOr(item, "e", -1));
    m.concat_ref = static_cast<uint16_t>(NumberOr(item, "cr", 0));
    m.concat_total = static_cast<uint8_t>(NumberOr(item, "ct", 0));
    m.raw = StringOr(item, "raw");
    if (m.concat_total > 0) {
        m.segments.assign(m.concat_total, std::string());
        m.have.assign(m.concat_total, false);
        const cJSON* segments = cJSON_GetObjectItemCaseSensitive(item, "sg");
        int index = 0;
        const cJSON* segment = nullptr;
        cJSON_ArrayForEach(segment, segments) {
            if (index >= m.concat_total) {
                break;
            }
            if (cJSON_IsString(segment)) {
                m.segments[index] = segment->valuestring;
                m.have[index] = true;
            }
            ++index;
        }
    }
    const cJSON* hashes = cJSON_GetObjectItemCaseSensitive(item, "h");
    const cJSON* hash = nullptr;
    cJSON_ArrayForEach(hash, hashes) {
        if (cJSON_IsNumber(hash)) {
            m.pdu_hashes.push_back(static_cast<uint32_t>(hash->valuedouble));
        }
    }
    return m.id != 0;
}

static cJSON* EncodeMessage(const SmsMessage& m) {
    cJSON* item = cJSON_CreateObject();
    if (item == nullptr) {
        return nullptr;
    }
    bool ok = cJSON_AddNumberToObject(item, "i", m.id) && cJSON_AddNumberToObject(item, "t", static_cast<double>(m.timestamp));
    if (m.outgoing) {
        ok = ok && cJSON_AddNumberToObject(item, "o", 1) && cJSON_AddNumberToObject(item, "st", static_cast<int>(m.state)) &&
             cJSON_AddNumberToObject(item, "p", m.parts) && cJSON_AddNumberToObject(item, "ps", m.parts_sent) &&
             (m.error < 0 || cJSON_AddNumberToObject(item, "e", m.error));
    } else {
        ok = ok && cJSON_AddNumberToObject(item, "rx", static_cast<double>(m.received_at));
    }
    if (m.read) {
        ok = ok && cJSON_AddNumberToObject(item, "rd", 1);
    }
    if (!m.raw.empty()) {
        ok = ok && cJSON_AddStringToObject(item, "raw", m.raw.c_str());
    }
    if (m.concat_total > 0) {
        ok = ok && cJSON_AddNumberToObject(item, "cr", m.concat_ref) && cJSON_AddNumberToObject(item, "ct", m.concat_total);
        cJSON* segments = ok ? cJSON_AddArrayToObject(item, "sg") : nullptr;
        ok = segments != nullptr;
        for (size_t i = 0; ok && i < m.segments.size(); ++i) {
            cJSON* value = i < m.have.size() && m.have[i] ? cJSON_CreateString(m.segments[i].c_str()) : cJSON_CreateNull();
            ok = value != nullptr && cJSON_AddItemToArray(segments, value);
        }
    } else {
        ok = ok && cJSON_AddStringToObject(item, "x", m.text.c_str());
    }
    if (ok && !m.pdu_hashes.empty()) {
        cJSON* hashes = cJSON_AddArrayToObject(item, "h");
        ok = hashes != nullptr;
        for (uint32_t h : m.pdu_hashes) {
            cJSON* value = ok ? cJSON_CreateNumber(h) : nullptr;
            ok = value != nullptr && cJSON_AddItemToArray(hashes, value);
        }
    }
    if (!ok) {
        cJSON_Delete(item);
        return nullptr;
    }
    return item;
}

// 读取会话文件；文件损坏时改名保留并从空会话开始，避免模组上的短信因此一直无法落盘
static bool LoadThread(const std::string& key, ThreadFile& out) {
    out = ThreadFile{};
    Json root(nullptr, cJSON_Delete);
    const ReadStatus status = ReadJson(ThreadPath(key), root);
    if (status == ReadStatus::Missing) {
        return true;
    }
    if (status == ReadStatus::IoError) {
        ESP_LOGW(kTag, "operation=load_thread result=io_error");
        return false;
    }
    if (status == ReadStatus::Corrupt) {
        ESP_LOGE(kTag, "operation=load_thread result=corrupt; kept as .bad");
        SdAccessTransaction access;
        if (access) {
            const std::string bad = std::string(SMS_DIR "/t_") + key + ".bad";
            std::remove(bad.c_str());
            std::rename(ThreadPath(key).c_str(), bad.c_str());
        }
        return true;
    }
    out.address = StringOr(root.get(), "a");
    out.next_id = static_cast<uint32_t>(NumberOr(root.get(), "next", 1));
    const cJSON* items = cJSON_GetObjectItemCaseSensitive(root.get(), "m");
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, items) {
        SmsMessage message;
        if (DecodeMessage(item, message)) {
            out.next_id = std::max(out.next_id, message.id + 1);
            out.messages.push_back(std::move(message));
        }
    }
    return true;
}

static bool SaveThread(const std::string& key, ThreadFile& file) {
    if (file.messages.size() > kMaxMessages) {
        file.messages.erase(file.messages.begin(), file.messages.end() - kMaxMessages);
    }
    Json root(cJSON_CreateObject(), cJSON_Delete);
    cJSON* items = root ? cJSON_AddArrayToObject(root.get(), "m") : nullptr;
    if (!items || !cJSON_AddNumberToObject(root.get(), "v", 1) ||
        !cJSON_AddStringToObject(root.get(), "a", file.address.c_str()) ||
        !cJSON_AddNumberToObject(root.get(), "next", file.next_id)) {
        ESP_LOGE(kTag, "operation=save_thread stage=json result=no_memory");
        return false;
    }
    for (const auto& message : file.messages) {
        cJSON* item = EncodeMessage(message);
        if (item == nullptr || !cJSON_AddItemToArray(items, item)) {
            cJSON_Delete(item);
            ESP_LOGE(kTag, "operation=save_thread stage=json result=no_memory");
            return false;
        }
    }
    return WriteJson(ThreadPath(key), root.get());
}

static SmsThreadSummary Summarize(const std::string& key, const ThreadFile& file, uint32_t order) {
    SmsThreadSummary summary;
    summary.key = key;
    summary.address = file.address;
    summary.order = order;
    summary.count = static_cast<uint16_t>(std::min<size_t>(file.messages.size(), 0xFFFF));
    for (const auto& message : file.messages) {
        if (!message.outgoing && !message.read) {
            ++summary.unread;
        }
    }
    if (!file.messages.empty()) {
        const SmsMessage& last = file.messages.back();
        summary.last_time = last.timestamp;
        summary.last_outgoing = last.outgoing;
        summary.last_state = last.state;
        std::string preview = sms::Utf8Prefix(last.raw.empty() ? SmsMessageText(last) : std::string("?"), kPreviewChars);
        for (char& c : preview) {
            if (c == '\n' || c == '\r') {
                c = ' ';
            }
        }
        summary.preview = std::move(preview);
    }
    return summary;
}

static void PublishIndex() {
    auto sorted = std::make_shared<std::vector<SmsThreadSummary>>(s_index);
    std::sort(sorted->begin(), sorted->end(),
              [](const SmsThreadSummary& a, const SmsThreadSummary& b) { return a.order > b.order; });
    uint32_t unread = 0;
    for (const auto& thread : *sorted) {
        unread += thread.unread;
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_threads = std::move(sorted);
    }
    s_unread.store(unread);
    s_version.fetch_add(1);
}

static bool SaveIndex() {
    Json root(cJSON_CreateObject(), cJSON_Delete);
    cJSON* items = root ? cJSON_AddArrayToObject(root.get(), "th") : nullptr;
    if (!items || !cJSON_AddNumberToObject(root.get(), "v", 1) || !cJSON_AddNumberToObject(root.get(), "seq", s_order)) {
        return false;
    }
    for (const auto& t : s_index) {
        cJSON* item = cJSON_CreateObject();
        if (item == nullptr || !cJSON_AddItemToArray(items, item) || !cJSON_AddStringToObject(item, "k", t.key.c_str()) ||
            !cJSON_AddStringToObject(item, "a", t.address.c_str()) ||
            !cJSON_AddNumberToObject(item, "t", static_cast<double>(t.last_time)) ||
            !cJSON_AddNumberToObject(item, "s", t.order) || !cJSON_AddStringToObject(item, "p", t.preview.c_str()) ||
            !cJSON_AddNumberToObject(item, "u", t.unread) || !cJSON_AddNumberToObject(item, "c", t.count) ||
            !cJSON_AddNumberToObject(item, "o", t.last_outgoing ? 1 : 0) ||
            !cJSON_AddNumberToObject(item, "st", static_cast<int>(t.last_state))) {
            return false;
        }
    }
    const bool ok = WriteJson(kIndexPath, root.get());
    if (!ok) {
        ESP_LOGW(kTag, "operation=save_index result=failed");
    }
    return ok;
}

static void PublishOpen(const std::string& key, const ThreadFile& file) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_open_key == key) {
        s_open = std::make_shared<const std::vector<SmsMessage>>(file.messages);
        s_version.fetch_add(1);
    }
}

// 会话内容变化后更新索引；超过会话上限时删除最久未更新的会话
static void UpdateIndex(const std::string& key, const ThreadFile& file) {
    const SmsThreadSummary summary = Summarize(key, file, ++s_order);
    auto it = std::find_if(s_index.begin(), s_index.end(), [&](const SmsThreadSummary& t) { return t.key == key; });
    if (it != s_index.end()) {
        *it = summary;
    } else {
        s_index.push_back(summary);
    }
    while (s_index.size() > kMaxThreads) {
        auto oldest = std::min_element(s_index.begin(), s_index.end(),
                                       [](const SmsThreadSummary& a, const SmsThreadSummary& b) { return a.order < b.order; });
        RemoveFile(ThreadPath(oldest->key));
        s_index.erase(oldest);
    }
    SaveIndex();
    PublishIndex();
}

static bool RebuildIndex() {
    std::vector<std::string> keys;
    {
        SdAccessTransaction access;
        if (!access) {
            return false;
        }
        DIR* dir = opendir(SMS_DIR);
        if (dir == nullptr) {
            return errno == ENOENT;  // 尚无短信目录：空索引
        }
        while (dirent* entry = readdir(dir)) {
            const size_t len = std::strlen(entry->d_name);
            if (len > 7 && std::strncmp(entry->d_name, "t_", 2) == 0 &&
                std::strcmp(entry->d_name + len - 5, ".json") == 0) {
                keys.emplace_back(entry->d_name + 2, len - 7);
            }
        }
        closedir(dir);
    }
    s_index.clear();
    for (const auto& key : keys) {
        ThreadFile file;
        if (LoadThread(key, file) && !file.messages.empty()) {
            s_index.push_back(Summarize(key, file, ++s_order));
        }
    }
    ESP_LOGI(kTag, "operation=rebuild_index threads=%u", static_cast<unsigned>(s_index.size()));
    SaveIndex();
    return true;
}

bool SmsStoreLoadIndex() try {
    Json root(nullptr, cJSON_Delete);
    const ReadStatus status = ReadJson(kIndexPath, root);
    if (status == ReadStatus::IoError) {
        return false;
    }
    bool ok = true;
    if (status == ReadStatus::Ok) {
        s_index.clear();
        s_order = static_cast<uint32_t>(NumberOr(root.get(), "seq", 0));
        const cJSON* items = cJSON_GetObjectItemCaseSensitive(root.get(), "th");
        const cJSON* item = nullptr;
        cJSON_ArrayForEach(item, items) {
            SmsThreadSummary t;
            t.key = StringOr(item, "k");
            if (t.key.empty()) {
                continue;
            }
            t.address = StringOr(item, "a");
            t.last_time = NumberOr(item, "t", 0);
            t.order = static_cast<uint32_t>(NumberOr(item, "s", 0));
            t.preview = StringOr(item, "p");
            t.unread = static_cast<uint16_t>(NumberOr(item, "u", 0));
            t.count = static_cast<uint16_t>(NumberOr(item, "c", 0));
            t.last_outgoing = NumberOr(item, "o", 0) != 0;
            t.last_state = static_cast<SmsSendState>(NumberOr(item, "st", 0) & 0x03);
            s_order = std::max(s_order, t.order);
            s_index.push_back(std::move(t));
        }
    } else {
        ok = RebuildIndex();  // 缺失或损坏
    }
    if (!ok) {
        return false;
    }
    s_loaded.store(true);
    PublishIndex();
    ESP_LOGI(kTag, "operation=load_index threads=%u unread=%u", static_cast<unsigned>(s_index.size()),
             static_cast<unsigned>(s_unread.load()));
    return true;
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=load_index result=no_memory");
    return false;
}

static SmsStoreResult AppendIncoming(const std::string& address, const sms::Deliver& deliver,
                                     const std::string& raw, uint32_t hash, int64_t now) try {
    const std::string key = SmsThreadKey(address.empty() ? std::string("unknown") : address);
    ThreadFile file;
    if (!LoadThread(key, file)) {
        return SmsStoreResult::Failed;
    }
    if (!address.empty()) {
        file.address = address;  // 采用最近一条的写法（如 +86…）
    }
    SmsMergeResult merged;
    if (raw.empty()) {
        merged = SmsMergeIncoming(file.messages, deliver, hash, now, file.next_id);
    } else {
        merged = SmsMergeResult::Added;
        for (const auto& m : file.messages) {
            if (std::find(m.pdu_hashes.begin(), m.pdu_hashes.end(), hash) != m.pdu_hashes.end()) {
                merged = SmsMergeResult::Duplicate;
                break;
            }
        }
        if (merged == SmsMergeResult::Added) {
            SmsMessage message;
            message.id = file.next_id++;
            message.timestamp = now;
            message.received_at = now;
            message.raw = raw;
            message.pdu_hashes.push_back(hash);
            file.messages.push_back(std::move(message));
        }
    }
    if (merged == SmsMergeResult::Duplicate) {
        return SmsStoreResult::Duplicate;
    }
    if (!SaveThread(key, file)) {
        return SmsStoreResult::Failed;
    }
    UpdateIndex(key, file);
    PublishOpen(key, file);
    return SmsStoreResult::Added;
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=append_incoming result=no_memory");
    return SmsStoreResult::Failed;
}

SmsStoreResult SmsStoreAppendIncoming(const sms::Deliver& deliver, uint32_t pdu_hash, int64_t now) {
    return AppendIncoming(deliver.sender, deliver, std::string(), pdu_hash, now);
}

SmsStoreResult SmsStoreAppendUndecodable(const std::string& pdu, uint32_t pdu_hash, int64_t now) {
    return AppendIncoming(std::string(), sms::Deliver{}, pdu, pdu_hash, now);
}

bool SmsStoreAppendOutgoing(const std::string& address, const std::string& text, uint8_t parts, int64_t now,
                            std::string& key, uint32_t& id) try {
    key = SmsThreadKey(address);
    ThreadFile file;
    if (!LoadThread(key, file)) {
        return false;
    }
    file.address = address;
    SmsMessage message;
    message.id = id = file.next_id++;
    message.outgoing = true;
    message.read = true;
    message.timestamp = now;
    message.text = text;
    message.state = SmsSendState::Sending;
    message.parts = parts;
    file.messages.push_back(std::move(message));
    if (!SaveThread(key, file)) {
        return false;
    }
    UpdateIndex(key, file);
    PublishOpen(key, file);
    return true;
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=append_outgoing result=no_memory");
    return false;
}

bool SmsStoreUpdateOutgoing(const std::string& key, uint32_t id, SmsSendState state, uint8_t parts_sent,
                            int error) try {
    ThreadFile file;
    if (!LoadThread(key, file)) {
        return false;
    }
    for (auto& message : file.messages) {
        if (message.id == id && message.outgoing) {
            message.state = state;
            message.parts_sent = parts_sent;
            message.error = error;
            if (!SaveThread(key, file)) {
                return false;
            }
            UpdateIndex(key, file);
            PublishOpen(key, file);
            return true;
        }
    }
    return false;
} catch (const std::bad_alloc&) {
    return false;
}

bool SmsStoreMarkRead(const std::string& key) try {
    ThreadFile file;
    if (!LoadThread(key, file)) {
        return false;
    }
    bool changed = false;
    for (auto& message : file.messages) {
        if (!message.outgoing && !message.read) {
            message.read = true;
            changed = true;
        }
    }
    if (!changed) {
        return true;
    }
    if (!SaveThread(key, file)) {
        return false;
    }
    // 已读不改变会话顺序
    auto it = std::find_if(s_index.begin(), s_index.end(), [&](const SmsThreadSummary& t) { return t.key == key; });
    if (it != s_index.end()) {
        const uint32_t order = it->order;
        *it = Summarize(key, file, order);
        SaveIndex();
        PublishIndex();
    }
    PublishOpen(key, file);
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

bool SmsStoreDeleteThread(const std::string& key) {
    RemoveFile(ThreadPath(key));
    s_index.erase(std::remove_if(s_index.begin(), s_index.end(), [&](const SmsThreadSummary& t) { return t.key == key; }),
                  s_index.end());
    SaveIndex();
    PublishIndex();
    return true;
}

bool SmsStoreOpenThread(const std::string& key) try {
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_open_key = key;
        s_open.reset();
    }
    ThreadFile file;
    if (!LoadThread(key, file)) {
        return false;
    }
    PublishOpen(key, file);
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

void SmsStoreCloseThread() {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_open_key.clear();
    s_open.reset();
}

bool SmsStoreIndexLoaded() {
    return s_loaded.load();
}

SmsThreadList SmsStoreThreads() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_threads;
}

uint32_t SmsStoreVersion() {
    return s_version.load();
}

SmsMessageList SmsStoreOpenMessages(std::string* key) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (key != nullptr) {
        *key = s_open_key;
    }
    return s_open;
}

uint32_t SmsStoreUnreadTotal() {
    return s_unread.load();
}
