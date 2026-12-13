#include "business/muse/muse_briefs.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <cJSON.h>
#include <esp_log.h>
#include "boards/common/storage/sd_access.h"
#include "business/muse/muse_inbox.h"
#include "infra/storage/file_write.h"
#include "infra/storage/sd_paths.h"
#include "sysmgmt/tasks/task_executor.h"

static constexpr const char* kTag = "MuseBriefs";
static constexpr size_t kMaxFileBytes = 64 * 1024;  // 单期文件与索引的读入上限

using EntryList = std::vector<MuseBriefEntry>;

static std::mutex s_mutex;
static MuseBriefList s_snapshot = std::make_shared<const EntryList>();
static uint32_t s_next_id = 1;
static bool s_loaded = false;       // 已与 SD 上的文件合并过
static bool s_index_dirty = false;  // 索引有未落盘的修改
static bool s_running = false;      // 后台任务在跑
static std::vector<MuseBriefPtr> s_pending_write;  // 待写的单期文件
static std::vector<uint32_t> s_pending_delete;     // 待删的单期文件
static std::unique_ptr<SdAccessDeferredTransaction> s_access;  // 新简报到达后预留，待机卸卡会等它写完
static std::atomic<uint32_t> s_version{0};
static std::atomic<void (*)()> s_latest_hook{nullptr};  // 最新一期变了（新到、开机读入）时通知

static void NotifyLatestChanged() {
    if (auto hook = s_latest_hook.load()) {
        hook();
    }
}

static void BriefPath(uint32_t id, char* out, size_t size) {
    std::snprintf(out, size, SD_PATH_MUSE_BRIEFS "/%u.json", static_cast<unsigned>(id));
}

// 调用方持有 s_mutex
static void PublishLocked(EntryList&& list) {
    s_snapshot = std::make_shared<const EntryList>(std::move(list));
    s_version.fetch_add(1);
}

// 读整个文件；不存在返回 0 并置 missing，读不了返回 -1。
static int ReadWholeFile(const char* path, std::string& out, bool& missing) {
    missing = false;
    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(path, "rb"), std::fclose);
    if (!file) {
        missing = errno == ENOENT;
        return missing ? 0 : -1;
    }
    if (std::fseek(file.get(), 0, SEEK_END) != 0) {
        return -1;
    }
    const long size = std::ftell(file.get());
    if (size < 0 || std::fseek(file.get(), 0, SEEK_SET) != 0) {
        return -1;
    }
    if (size == 0 || static_cast<size_t>(size) > kMaxFileBytes) {
        missing = true;  // 空文件或大得离谱：当作没有
        return 0;
    }
    out.resize(static_cast<size_t>(size));
    if (std::fread(out.data(), 1, out.size(), file.get()) != out.size()) {
        return -1;
    }
    return 1;
}

enum class LoadResult { Ok, Unavailable };

// 索引不存在或损坏都按「没有历史」处理；只有读不了卡才返回 Unavailable。
static LoadResult LoadFiles(EntryList& out) {
    SdAccessTransaction access;
    if (!access) {
        ESP_LOGW(kTag, "operation=load stage=access code=%s", StorageErrorName(access.Error().code));
        return LoadResult::Unavailable;
    }
    std::string text;
    bool missing = false;
    const int index_result = ReadWholeFile(SD_PATH_MUSE_BRIEF_INDEX, text, missing);
    if (index_result < 0) {
        ESP_LOGW(kTag, "operation=load stage=index errno=%d", errno);
        return LoadResult::Unavailable;
    }
    if (index_result == 0) {
        return LoadResult::Ok;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_ParseWithLength(text.data(), text.size()), cJSON_Delete);
    const cJSON* briefs = cJSON_GetObjectItemCaseSensitive(root.get(), "briefs");
    if (!cJSON_IsArray(briefs)) {
        ESP_LOGW(kTag, "operation=load stage=index result=invalid; starting empty");
        return LoadResult::Ok;
    }
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, briefs) {
        if (out.size() >= kMuseBriefsCapacity) {
            break;
        }
        const cJSON* id = cJSON_GetObjectItemCaseSensitive(item, "id");
        if (!cJSON_IsNumber(id) || id->valuedouble < 1 || id->valuedouble > 4294967295.0) {
            continue;
        }
        const uint32_t brief_id = static_cast<uint32_t>(id->valuedouble);
        char path[96];
        BriefPath(brief_id, path, sizeof(path));
        if (ReadWholeFile(path, text, missing) != 1) {
            ESP_LOGW(kTag, "operation=load stage=brief id=%u result=%s", static_cast<unsigned>(brief_id),
                     missing ? "missing" : "unreadable");
            continue;
        }
        auto brief = std::make_shared<MuseBrief>();
        std::string error;
        if (!MuseBriefFromJson(text.data(), text.size(), false, *brief, error)) {
            ESP_LOGW(kTag, "operation=load stage=parse id=%u error=%s", static_cast<unsigned>(brief_id), error.c_str());
            continue;
        }
        brief->id = brief_id;
        out.push_back({std::move(brief), cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "read")) != 0});
    }
    return LoadResult::Ok;
}

static std::string SerializeIndex(const EntryList& list) {
    std::string out = "{\"version\":1,\"briefs\":[";
    bool first = true;
    for (const auto& entry : list) {
        // 标题与期号只是给人看文件时方便，读回时以单期文件为准
        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> row(cJSON_CreateObject(), cJSON_Delete);
        if (!row || !cJSON_AddNumberToObject(row.get(), "id", entry.brief->id) ||
            !cJSON_AddNumberToObject(row.get(), "time", static_cast<double>(entry.brief->received_at)) ||
            !cJSON_AddBoolToObject(row.get(), "read", entry.read) ||
            !cJSON_AddStringToObject(row.get(), "title", entry.brief->title.c_str()) ||
            !cJSON_AddStringToObject(row.get(), "issue", entry.brief->issue.c_str())) {
            throw std::bad_alloc();
        }
        std::unique_ptr<char, decltype(&cJSON_free)> encoded(cJSON_PrintUnformatted(row.get()), cJSON_free);
        if (!encoded) {
            throw std::bad_alloc();
        }
        out.append(first ? "\n" : ",\n").append(encoded.get());
        first = false;
    }
    out.append("\n]}\n");
    return out;
}

// 开机后到读卡完成之间到达的简报在前，文件里的旧简报接在后面；id 冲突（极少见：未对时又没读到卡时
// 分配的 id）时保留新的。放不下的旧简报删掉文件。调用方持有 s_mutex
static void MergeLoadedLocked(EntryList&& loaded) {
    EntryList merged(*s_snapshot);
    uint32_t highest = s_next_id - 1;
    for (const auto& entry : loaded) {
        highest = std::max(highest, entry.brief->id);
    }
    s_next_id = highest + 1;
    for (auto& entry : loaded) {
        const uint32_t id = entry.brief->id;
        const bool clash = std::any_of(merged.begin(), merged.end(),
                                       [id](const MuseBriefEntry& other) { return other.brief->id == id; });
        if (clash) {
            continue;  // 同名文件会被新简报覆盖
        }
        if (merged.size() >= kMuseBriefsCapacity) {
            s_pending_delete.push_back(id);
            s_index_dirty = true;
            continue;
        }
        merged.push_back(std::move(entry));
    }
    PublishLocked(std::move(merged));
}

static bool SaveAll(const std::vector<MuseBriefPtr>& writes, const std::vector<uint32_t>& deletes,
                    const MuseBriefList& index) {
    {
        SdAccessTransaction access;
        if (!access) {
            return false;
        }
        if (SdEnsureDirectory(SD_PATH_MUSE_BRIEFS) != 1) {
            ESP_LOGW(kTag, "operation=save stage=directory errno=%d", errno);
            return false;
        }
        for (const uint32_t id : deletes) {
            char path[96];
            BriefPath(id, path, sizeof(path));
            std::remove(path);  // 不存在也无妨
        }
    }
    char path[96];
    for (const auto& brief : writes) {
        BriefPath(brief->id, path, sizeof(path));
        const std::string text = MuseBriefToJson(*brief);
        if (!WriteFileAtomic(path, reinterpret_cast<const uint8_t*>(text.data()), text.size())) {
            return false;
        }
    }
    if (index) {
        const std::string text = SerializeIndex(*index);
        if (!WriteFileAtomic(SD_PATH_MUSE_BRIEF_INDEX, reinterpret_cast<const uint8_t*>(text.data()), text.size())) {
            return false;
        }
    }
    return true;
}

static void BriefsWorker() {
    try {
        std::optional<SdAccessTransaction> transaction;
        for (;;) {
            bool need_load = false;
            std::vector<MuseBriefPtr> writes;
            std::vector<uint32_t> deletes;
            MuseBriefList index;
            std::unique_ptr<SdAccessDeferredTransaction> deferred;
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                deferred = std::move(s_access);
                need_load = !s_loaded;
                if (!need_load) {
                    writes.swap(s_pending_write);
                    deletes.swap(s_pending_delete);
                    if (s_index_dirty) {
                        index = s_snapshot;
                        s_index_dirty = false;
                    }
                    if (writes.empty() && deletes.empty() && !index) {
                        s_running = false;
                        return;
                    }
                }
            }
            if (deferred && *deferred && !transaction) {
                transaction.emplace(*deferred);
            }
            if (need_load) {
                EntryList loaded;
                const LoadResult result = LoadFiles(loaded);
                std::lock_guard<std::mutex> lock(s_mutex);
                if (result != LoadResult::Ok) {
                    // 读不了卡：保持仅内存，下次有新简报时再试；不保存，免得覆盖卡上的历史
                    s_running = false;
                    return;
                }
                MergeLoadedLocked(std::move(loaded));
                s_loaded = true;
                ESP_LOGI(kTag, "operation=load result=ok briefs=%u", static_cast<unsigned>(s_snapshot->size()));
                if (!s_snapshot->empty()) {
                    // 钩子只投递后台工作，不回调本模块：持锁调用不会自锁
                    NotifyLatestChanged();
                }
            } else if (!SaveAll(writes, deletes, index)) {
                ESP_LOGW(kTag, "operation=save result=failed; kept in memory");
                std::lock_guard<std::mutex> lock(s_mutex);
                // 放回队列，下次有改动时重试；已被挤出内存的不再写
                for (auto& brief : writes) {
                    const uint32_t id = brief->id;
                    if (std::any_of(s_snapshot->begin(), s_snapshot->end(),
                                    [id](const MuseBriefEntry& entry) { return entry.brief->id == id; })) {
                        s_pending_write.push_back(std::move(brief));
                    }
                }
                s_pending_delete.insert(s_pending_delete.end(), deletes.begin(), deletes.end());
                s_index_dirty = true;
                s_running = false;
                return;
            }
        }
    } catch (const std::bad_alloc&) {
        ESP_LOGE(kTag, "operation=worker result=no_memory");
        std::lock_guard<std::mutex> lock(s_mutex);
        s_access.reset();
        s_index_dirty = true;
        s_running = false;
    }
}

// 调用方持有 s_mutex
static void StartWorkerLocked() {
    if (s_running) {
        return;
    }
    s_running = true;
    if (!TaskExecutor::Schedule(BriefsWorker, TaskDomain::Storage)) {
        s_running = false;
        s_access.reset();
        ESP_LOGW(kTag, "operation=worker stage=submit result=unavailable");
    }
}

void MuseBriefsInit() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_loaded) {
        StartWorkerLocked();
    }
}

uint32_t MuseBriefsAdd(MuseBrief&& brief) {
    auto stored = std::make_shared<MuseBrief>(std::move(brief));
    const std::time_t now = std::time(nullptr);
    const bool clock_valid = now >= kMuseMinValidEpoch;
    stored->received_at = clock_valid ? static_cast<int64_t>(now) : 0;
    std::lock_guard<std::mutex> lock(s_mutex);
    // 已对时就让 id 不小于「距 2024 年的秒数」：即使这时还没读到卡上的历史，也不会和旧文件重号
    uint32_t id = s_next_id;
    if (clock_valid) {
        id = std::max(id, static_cast<uint32_t>(now - kMuseMinValidEpoch));
    }
    s_next_id = id + 1;
    stored->id = id;
    EntryList list;
    list.reserve(std::min(kMuseBriefsCapacity, s_snapshot->size() + 1));
    list.push_back({stored, false});
    for (const auto& older : *s_snapshot) {
        if (list.size() >= kMuseBriefsCapacity) {
            s_pending_delete.push_back(older.brief->id);
            continue;
        }
        list.push_back(older);
    }
    auto access = s_access ? nullptr : std::make_unique<SdAccessDeferredTransaction>();
    s_pending_write.push_back(stored);
    PublishLocked(std::move(list));
    s_index_dirty = true;
    if (access && *access) {
        s_access = std::move(access);
    }
    StartWorkerLocked();
    ESP_LOGI(kTag, "operation=add id=%u sections=%u items=%u from_text=%d", static_cast<unsigned>(id),
             static_cast<unsigned>(stored->sections.size()), static_cast<unsigned>(stored->ItemCount()),
             stored->from_text);
    NotifyLatestChanged();
    return id;
}

void MuseBriefsSetLatestHook(void (*hook)()) {
    s_latest_hook.store(hook);
}

MuseBriefList MuseBriefsGet() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_snapshot;
}

MuseBriefPtr MuseBriefsLatest() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_snapshot->empty() ? nullptr : s_snapshot->front().brief;
}

MuseBriefPtr MuseBriefsFind(uint32_t id) {
    if (id == 0) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    for (const auto& entry : *s_snapshot) {
        if (entry.brief->id == id) {
            return entry.brief;
        }
    }
    return nullptr;
}

uint32_t MuseBriefsVersion() {
    return s_version.load();
}

void MuseBriefsMarkRead(uint32_t id) try {
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto found = std::find_if(s_snapshot->begin(), s_snapshot->end(),
                                    [id](const MuseBriefEntry& entry) { return entry.brief->id == id; });
    if (found == s_snapshot->end() || found->read) {
        return;
    }
    EntryList list(*s_snapshot);
    list[static_cast<size_t>(found - s_snapshot->begin())].read = true;
    PublishLocked(std::move(list));
    s_index_dirty = true;
    StartWorkerLocked();
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=mark_read result=no_memory");
}
