#include "business/minutes/minutes_service.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <utility>
#include <sys/stat.h>
#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_paths.h"
#include "infra/tasks/task_create.h"

// 网关接口（字段以网关 minutes.py 的 device_route 为准）：
//   GET /device/minutes?k=&h=[&device=]            列表（最近 50 条），h 未变回 204
//   GET /device/minutes/<id>?k=&h=                 详情
//   GET /device/minutes/<id>/transcript?k=&page=N  逐字稿分页（网关约 900 字一页）
//   GET /device/minutes/events?k=&since=N          新纪要事件
// 缓存全部在内存（PSRAM）：列表 1 份、详情最近 4 条、逐字稿最近 4 页；会议内容不落盘。

static constexpr const char* kTag = "Minutes";
static constexpr int kHttpTimeoutMs = 20000;
static constexpr int kEnsureNetworkMs = 20000;
static constexpr size_t kMaxBody = 256 * 1024;    // 详情实测约 12KB；留足余量但防异常响应
static constexpr size_t kDetailCache = 4;
static constexpr size_t kTranscriptCache = 4;
static constexpr size_t kMaxPendingDetails = 2;
static constexpr size_t kMaxPendingTranscripts = 3;
#define MINUTES_GATEWAY_PATH SD_PATH_SETTINGS "/gateway.txt"  // 第一行基础 URL，第二行设备令牌

namespace {  // 本文件私有类型，避免与其他翻译单元同名类型冲突（ODR）

struct Config {
    std::string base;   // 不带结尾 '/'
    std::string token;
};

struct DetailEntry {
    std::string id;
    uint32_t crc = 0;
    MinutesDetailPtr detail;
    uint32_t used = 0;
};

struct TranscriptEntry {
    std::string id;
    int page = 0;
    MinutesTranscriptPtr data;
    uint32_t used = 0;
};

struct TranscriptKey {
    std::string id;
    int page = 0;
};

}  // namespace

static std::mutex s_mutex;   // 保护以下全部状态
static MinutesConfig s_config_state = MinutesConfig::Unknown;
static MinutesListPtr s_list;
static uint32_t s_list_crc = 0;
static MinutesFetchState s_list_state;
static std::vector<DetailEntry> s_details;
static std::string s_detail_state_id;
static MinutesFetchState s_detail_state;
static std::vector<TranscriptEntry> s_transcripts;
static TranscriptKey s_transcript_state_key;
static MinutesFetchState s_transcript_state;
static uint32_t s_use_clock = 0;
static std::set<std::string> s_fresh;      // 标「新」的 id
static std::vector<std::pair<std::string, std::string>> s_notice;  // 待提示的新纪要（id、标题）
static int64_t s_event_seq = -1;           // 事件序号基线；-1 = 还没取过
// 待办请求
static bool s_want_list = false;
static std::string s_want_list_device;
static std::deque<std::string> s_want_details;
static std::deque<TranscriptKey> s_want_transcripts;
static bool s_want_events = false;
static std::string s_open_request;

static std::atomic<bool> s_task_running{false};
static std::atomic<void (*)()> s_listener{nullptr};
static std::atomic<void (*)()> s_open_hook{nullptr};

// ---- 小工具 -------------------------------------------------------------------------

uint32_t MinutesCrc32(const char* data, size_t length) {
    // 与 zlib.crc32 相同（反射多项式 0xEDB88320，初值与终值取反）；逐位算，十几 KB 也只要几毫秒
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < length; ++i) {
        crc ^= static_cast<uint8_t>(data[i]);
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

static bool IsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static std::string Trim(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && IsSpace(text[begin])) {
        ++begin;
    }
    while (end > begin && IsSpace(text[end - 1])) {
        --end;
    }
    return text.substr(begin, end - begin);
}

std::string MinutesCleanText(const std::string& text) {
    // 千问摘要里的引用标记形如「{origin:22.31,49.10}」，网关没有去掉；缺右括号（被截断）时删到结尾
    std::string out;
    out.reserve(text.size());
    size_t at = 0;
    while (at < text.size()) {
        const size_t mark = text.find("{origin:", at);
        if (mark == std::string::npos) {
            out.append(text, at, std::string::npos);
            break;
        }
        out.append(text, at, mark - at);
        const size_t close = text.find('}', mark);
        at = close == std::string::npos ? text.size() : close + 1;
    }
    return Trim(out);
}

static int64_t NowEpoch() {
    const time_t now = time(nullptr);
    return now >= 1577836800 ? static_cast<int64_t>(now) : 0;  // 2020 年之前视为未对时
}

static std::string UrlEncode(const std::string& text) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (const char c : text) {
        const auto u = static_cast<unsigned char>(c);
        if ((u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '-' || u == '_' ||
            u == '.' || u == '~') {
            out.push_back(c);
        } else {
            out.push_back('%');
            out.push_back(kHex[u >> 4]);
            out.push_back(kHex[u & 15]);
        }
    }
    return out;
}

static void Notify() {
    if (auto listener = s_listener.load()) {
        listener();
    }
}

// ---- 配置 -------------------------------------------------------------------------

// 每轮任务开头读一次（文件很小）；U 盘模式改了文件后不用重启
static MinutesConfig LoadConfig(Config& config) {
    std::string content;
    {
        SdAccessTransaction access;
        if (!access) {
            return MinutesConfig::NoSd;
        }
        std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(MINUTES_GATEWAY_PATH, "rb"), std::fclose);
        if (!file) {
            struct stat st {};
            return stat(SD_APP_ROOT, &st) == 0 ? MinutesConfig::Missing : MinutesConfig::NoSd;
        }
        char buffer[600];
        const size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, file.get());
        content.assign(buffer, n);
    }
    if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB && static_cast<unsigned char>(content[2]) == 0xBF) {
        content.erase(0, 3);  // Windows 记事本的 BOM
    }
    std::vector<std::string> lines;
    size_t at = 0;
    while (at <= content.size() && lines.size() < 2) {
        size_t end = content.find_first_of("\r\n", at);
        if (end == std::string::npos) {
            end = content.size();
        }
        std::string line = Trim(content.substr(at, end - at));
        if (!line.empty() && line[0] != '#') {
            lines.push_back(line);
        }
        at = end + 1;
    }
    if (lines.size() < 2) {
        return MinutesConfig::Invalid;
    }
    std::string base = lines[0];
    while (!base.empty() && base.back() == '/') {
        base.pop_back();
    }
    const bool scheme = base.rfind("https://", 0) == 0 || base.rfind("http://", 0) == 0;
    const std::string& token = lines[1];
    if (!scheme || base.size() > 200 || token.empty() || token.size() > 200 ||
        token.find_first_of(" \t") != std::string::npos) {
        return MinutesConfig::Invalid;
    }
    config.base = base;
    config.token = token;
    return MinutesConfig::Ok;
}

static MinutesError ConfigError(MinutesConfig state) {
    switch (state) {
        case MinutesConfig::Missing:
            return MinutesError::NoConfig;
        case MinutesConfig::Invalid:
            return MinutesError::BadConfig;
        case MinutesConfig::NoSd:
            return MinutesError::NoSd;
        default:
            return MinutesError::None;
    }
}

// ---- HTTP -------------------------------------------------------------------------

namespace {
struct Response {
    int status = 0;
    std::string body;
};

}  // namespace

static MinutesError EnsureNetwork() {
    auto& board = Board::GetInstance();
    if (board.IsNetworkReady()) {
        return MinutesError::None;
    }
    // 正在配网或用户关了网络：不空等
    if (board.IsWifiConfigMode() || board.GetNetworkErrorText(nullptr) != nullptr) {
        return MinutesError::Offline;
    }
    return board.EnsureNetworkReady(kEnsureNetworkMs) ? MinutesError::None : MinutesError::Offline;
}

// path 形如 "/device/minutes/xxx"，query 为额外参数（不含 k），h 为 0 时不带校验值。地址含令牌，不打日志。
static MinutesError HttpGet(const Config& config, const std::string& path, const std::string& query, uint32_t h,
                            Response& response) {
    const MinutesError net = EnsureNetwork();
    if (net != MinutesError::None) {
        return net;
    }
    auto* network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        return MinutesError::Offline;
    }
    auto http = network->CreateHttp(0);
    if (http == nullptr) {
        return MinutesError::NoMemory;
    }
    std::string url = config.base + path + "?k=" + UrlEncode(config.token);
    if (!query.empty()) {
        url.append("&").append(query);
    }
    if (h != 0) {
        char hex[16];
        std::snprintf(hex, sizeof(hex), "&h=%08lx", static_cast<unsigned long>(h));
        url.append(hex);
    }
    http->SetTimeout(kHttpTimeoutMs);
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Connection", "close");
    const int64_t started = esp_timer_get_time();
    if (!http->Open("GET", url)) {
        ESP_LOGW(kTag, "operation=get path_kind=%s result=connect_failed ms=%d",
                 path.find("/transcript") != std::string::npos ? "transcript" : "minutes",
                 static_cast<int>((esp_timer_get_time() - started) / 1000));
        return MinutesError::Network;
    }
    response.status = http->GetStatusCode();
    if (response.status != 204) {
        response.body = http->ReadAll();
    }
    http->Close();
    ESP_LOGI(kTag, "operation=get status=%d bytes=%u ms=%d", response.status, static_cast<unsigned>(response.body.size()),
             static_cast<int>((esp_timer_get_time() - started) / 1000));
    if (response.status == 200 && (response.body.empty() || response.body.size() > kMaxBody)) {
        return MinutesError::BadData;
    }
    return MinutesError::None;
}

// 非 200/204 的状态码 → 错误；503 看正文里的 error
static MinutesError StatusError(const Response& response) {
    switch (response.status) {
        case 200:
        case 204:
            return MinutesError::None;
        case 403:
            return MinutesError::Forbidden;
        case 404:
            return MinutesError::NotFound;
        case 503:
            if (response.body.find("need_reauth") != std::string::npos) {
                return MinutesError::NeedReauth;
            }
            if (response.body.find("not_configured") != std::string::npos) {
                return MinutesError::ServerNotConfigured;
            }
            return MinutesError::Busy;
        default:
            return MinutesError::Server;
    }
}

// ---- JSON 解析 ----------------------------------------------------------------------

using JsonPtr = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

static std::string JsonString(const cJSON* object, const char* key) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) && item->valuestring != nullptr ? item->valuestring : "";
}

static int64_t JsonInt(const cJSON* object, const char* key, int64_t fallback = 0) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsNumber(item) ? static_cast<int64_t>(item->valuedouble) : fallback;
}

static MinutesAuth ParseAuth(const std::string& text) {
    if (text == "ok") {
        return MinutesAuth::Ok;
    }
    if (text == "need_reauth") {
        return MinutesAuth::NeedReauth;
    }
    if (text == "not_configured") {
        return MinutesAuth::NotConfigured;
    }
    return MinutesAuth::Unknown;
}

static void ParseRow(const cJSON* item, MinutesRow& row) {
    row.id = JsonString(item, "id");
    row.title = MinutesCleanText(JsonString(item, "title"));
    row.when = JsonString(item, "when");
    row.dur = JsonString(item, "dur");
    row.state_text = JsonString(item, "state_text");
    row.device = JsonString(item, "device");
    row.start = JsonInt(item, "start");
    row.duration_s = static_cast<int32_t>(JsonInt(item, "duration_s"));
    row.todo_n = static_cast<int32_t>(JsonInt(item, "todo_n"));
    row.processing = JsonString(item, "state") == "processing";
}

static void ParseStrings(const cJSON* object, const char* key, std::vector<std::string>& out, bool clean) {
    const cJSON* array = cJSON_GetObjectItemCaseSensitive(object, key);
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, array) {
        if (!cJSON_IsString(item) || item->valuestring == nullptr) {
            continue;
        }
        std::string text = clean ? MinutesCleanText(item->valuestring) : Trim(item->valuestring);
        if (!text.empty()) {
            out.push_back(std::move(text));
        }
    }
}

// 网关目前把部分行动项原样透传成 {"mark":[],"value":"…"} 的字符串：取出 value
static std::string TodoText(const std::string& raw) {
    std::string text = Trim(raw);
    if (!text.empty() && text[0] == '{') {
        JsonPtr inner(cJSON_Parse(text.c_str()), cJSON_Delete);
        const std::string value = inner ? JsonString(inner.get(), "value") : "";
        if (!value.empty()) {
            text = value;
        }
    }
    return MinutesCleanText(text);
}

static std::shared_ptr<MinutesList> ParseList(const std::string& body, const std::string& device) {
    JsonPtr root(cJSON_ParseWithLength(body.data(), body.size()), cJSON_Delete);
    if (!root || !cJSON_IsObject(root.get())) {
        return nullptr;
    }
    auto list = std::make_shared<MinutesList>();
    list->auth = ParseAuth(JsonString(root.get(), "auth"));
    list->synced_at = JsonInt(root.get(), "synced_at");
    list->total = static_cast<int32_t>(JsonInt(root.get(), "total", -1));
    list->note = JsonString(root.get(), "note");
    list->device = device;
    ParseStrings(root.get(), "devices", list->devices, false);
    const cJSON* rows = cJSON_GetObjectItemCaseSensitive(root.get(), "rows");
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, rows) {
        MinutesRow row;
        ParseRow(item, row);
        if (!row.id.empty()) {
            list->rows.push_back(std::move(row));
        }
    }
    return list;
}

static std::shared_ptr<MinutesDetail> ParseDetail(const std::string& body) {
    JsonPtr root(cJSON_ParseWithLength(body.data(), body.size()), cJSON_Delete);
    if (!root || !cJSON_IsObject(root.get())) {
        return nullptr;
    }
    auto detail = std::make_shared<MinutesDetail>();
    ParseRow(root.get(), detail->row);
    if (detail->row.id.empty()) {
        return nullptr;
    }
    detail->auth = ParseAuth(JsonString(root.get(), "auth"));
    ParseStrings(root.get(), "paragraphs", detail->paragraphs, true);
    ParseStrings(root.get(), "points", detail->points, true);
    ParseStrings(root.get(), "keywords", detail->keywords, true);
    ParseStrings(root.get(), "speakers", detail->speakers, false);
    const cJSON* todos = cJSON_GetObjectItemCaseSensitive(root.get(), "todos");
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, todos) {
        MinutesTodo todo;
        todo.text = TodoText(JsonString(item, "text"));
        if (todo.text.empty()) {
            continue;
        }
        todo.owner = Trim(JsonString(item, "owner"));
        todo.due = JsonInt(item, "due");
        todo.done = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "done"));
        detail->todos.push_back(std::move(todo));
    }
    return detail;
}

static std::shared_ptr<MinutesTranscript> ParseTranscript(const std::string& body) {
    JsonPtr root(cJSON_ParseWithLength(body.data(), body.size()), cJSON_Delete);
    if (!root || !cJSON_IsObject(root.get())) {
        return nullptr;
    }
    auto transcript = std::make_shared<MinutesTranscript>();
    transcript->id = JsonString(root.get(), "id");
    transcript->page = static_cast<int32_t>(JsonInt(root.get(), "page", 1));
    transcript->pages = static_cast<int32_t>(JsonInt(root.get(), "pages", 0));
    const cJSON* items = cJSON_GetObjectItemCaseSensitive(root.get(), "items");
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, items) {
        MinutesTranscriptItem entry;
        entry.speaker = Trim(JsonString(item, "speaker"));
        entry.ts = JsonString(item, "ts");
        entry.text = Trim(JsonString(item, "text"));
        entry.t = static_cast<int32_t>(JsonInt(item, "t"));
        if (!entry.text.empty()) {
            transcript->items.push_back(std::move(entry));
        }
    }
    return transcript;
}

// ---- 各项请求 ---------------------------------------------------------------------

// 新旧列表对比：本次开机里新出现的、或从「处理中」变成「已完成」的标「新」（第一次取列表不标）
static void MarkFreshLocked(const MinutesList* previous, const MinutesList& current) {
    if (previous == nullptr) {
        return;
    }
    for (const auto& row : current.rows) {
        const auto old = std::find_if(previous->rows.begin(), previous->rows.end(),
                                      [&](const MinutesRow& r) { return r.id == row.id; });
        const bool appeared = old == previous->rows.end() && row.start >= (previous->rows.empty()
                                                                                ? 0
                                                                                : previous->rows.back().start);
        const bool finished = old != previous->rows.end() && old->processing && !row.processing;
        if ((appeared && !row.processing) || finished) {
            s_fresh.insert(row.id);
        }
    }
}

static void DoList(const Config& config, const std::string& device) {
    uint32_t crc = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_list && s_list->device == device) {
            crc = s_list_crc;
        }
    }
    Response response;
    MinutesError error = HttpGet(config, "/device/minutes", device.empty() ? "" : "device=" + UrlEncode(device), crc,
                                 response);
    std::shared_ptr<MinutesList> parsed;
    if (error == MinutesError::None) {
        error = StatusError(response);
    }
    if (error == MinutesError::None && response.status == 200) {
        parsed = ParseList(response.body, device);
        if (!parsed) {
            error = MinutesError::BadData;
        }
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    s_list_state.loading = s_want_list;
    s_list_state.error = error;
    if (error != MinutesError::None) {
        ESP_LOGW(kTag, "operation=list result=%s status=%d", MinutesErrorName(error), response.status);
        return;
    }
    s_list_state.ok_epoch = NowEpoch();
    if (parsed) {
        MarkFreshLocked(s_list && s_list->device == device ? s_list.get() : nullptr, *parsed);
        s_list_crc = MinutesCrc32(response.body.data(), response.body.size());
        ESP_LOGI(kTag, "operation=list result=ok rows=%u auth=%s", static_cast<unsigned>(parsed->rows.size()),
                 MinutesAuthName(parsed->auth));
        s_list = std::move(parsed);
    }
}

static DetailEntry* FindDetailLocked(const std::string& id) {
    for (auto& entry : s_details) {
        if (entry.id == id) {
            return &entry;
        }
    }
    return nullptr;
}

static void DoDetail(const Config& config, const std::string& id) {
    uint32_t crc = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (const DetailEntry* entry = FindDetailLocked(id)) {
            crc = entry->crc;
        }
    }
    Response response;
    MinutesError error = HttpGet(config, "/device/minutes/" + UrlEncode(id), "", crc, response);
    std::shared_ptr<MinutesDetail> parsed;
    if (error == MinutesError::None) {
        error = StatusError(response);
    }
    if (error == MinutesError::None && response.status == 200) {
        parsed = ParseDetail(response.body);
        if (!parsed) {
            error = MinutesError::BadData;
        }
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_detail_state_id == id) {
        s_detail_state.loading = std::find(s_want_details.begin(), s_want_details.end(), id) != s_want_details.end();
        s_detail_state.error = error;
        if (error == MinutesError::None) {
            s_detail_state.ok_epoch = NowEpoch();
        }
    }
    if (error != MinutesError::None) {
        ESP_LOGW(kTag, "operation=detail result=%s status=%d", MinutesErrorName(error), response.status);
        return;
    }
    if (!parsed) {
        if (DetailEntry* entry = FindDetailLocked(id)) {
            entry->used = ++s_use_clock;  // 204：内容未变
        }
        return;
    }
    const uint32_t body_crc = MinutesCrc32(response.body.data(), response.body.size());
    DetailEntry* entry = FindDetailLocked(id);
    if (entry == nullptr) {
        if (s_details.size() >= kDetailCache) {
            s_details.erase(std::min_element(s_details.begin(), s_details.end(),
                                             [](const DetailEntry& a, const DetailEntry& b) { return a.used < b.used; }));
        }
        s_details.push_back({});
        entry = &s_details.back();
        entry->id = id;
    }
    entry->crc = body_crc;
    entry->detail = std::move(parsed);
    entry->used = ++s_use_clock;
    ESP_LOGI(kTag, "operation=detail result=ok paragraphs=%u todos=%u", static_cast<unsigned>(entry->detail->paragraphs.size()),
             static_cast<unsigned>(entry->detail->todos.size()));
}

static TranscriptEntry* FindTranscriptLocked(const std::string& id, int page) {
    for (auto& entry : s_transcripts) {
        if (entry.id == id && entry.page == page) {
            return &entry;
        }
    }
    return nullptr;
}

static void DoTranscript(const Config& config, const TranscriptKey& key) {
    Response response;
    char query[24];
    std::snprintf(query, sizeof(query), "page=%d", key.page);
    MinutesError error = HttpGet(config, "/device/minutes/" + UrlEncode(key.id) + "/transcript", query, 0, response);
    std::shared_ptr<MinutesTranscript> parsed;
    if (error == MinutesError::None) {
        error = StatusError(response);
    }
    if (error == MinutesError::None) {
        parsed = response.status == 200 ? ParseTranscript(response.body) : nullptr;
        if (!parsed) {
            error = MinutesError::BadData;
        }
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    const bool current = s_transcript_state_key.id == key.id && s_transcript_state_key.page == key.page;
    if (current) {
        s_transcript_state.loading = false;
        s_transcript_state.error = error;
        if (error == MinutesError::None) {
            s_transcript_state.ok_epoch = NowEpoch();
        }
    }
    if (error != MinutesError::None) {
        ESP_LOGW(kTag, "operation=transcript page=%d result=%s status=%d", key.page, MinutesErrorName(error),
                 response.status);
        return;
    }
    // 网关会把越界页码夹到最后一页：按请求的页码存，界面按返回的 page/pages 判断
    TranscriptEntry* entry = FindTranscriptLocked(key.id, key.page);
    if (entry == nullptr) {
        if (s_transcripts.size() >= kTranscriptCache) {
            s_transcripts.erase(std::min_element(
                s_transcripts.begin(), s_transcripts.end(),
                [](const TranscriptEntry& a, const TranscriptEntry& b) { return a.used < b.used; }));
        }
        s_transcripts.push_back({});
        entry = &s_transcripts.back();
        entry->id = key.id;
        entry->page = key.page;
    }
    entry->data = std::move(parsed);
    entry->used = ++s_use_clock;
}

static void DoEvents(const Config& config) {
    int64_t since = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        since = s_event_seq < 0 ? 0 : s_event_seq;
    }
    char query[32];
    std::snprintf(query, sizeof(query), "since=%lld", static_cast<long long>(since));
    Response response;
    MinutesError error = HttpGet(config, "/device/minutes/events", query, 0, response);
    if (error == MinutesError::None) {
        error = StatusError(response);
    }
    if (error != MinutesError::None || response.status != 200) {
        ESP_LOGW(kTag, "operation=events result=%s status=%d", MinutesErrorName(error), response.status);
        return;
    }
    JsonPtr root(cJSON_ParseWithLength(response.body.data(), response.body.size()), cJSON_Delete);
    if (!root) {
        return;
    }
    const int64_t last = JsonInt(root.get(), "last", -1);
    int fresh = 0;
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_event_seq >= 0) {
        const cJSON* events = cJSON_GetObjectItemCaseSensitive(root.get(), "events");
        const cJSON* item = nullptr;
        cJSON_ArrayForEach(item, events) {
            if (JsonString(item, "kind") != "summary_ready") {
                continue;
            }
            const std::string id = JsonString(item, "id");
            if (id.empty()) {
                continue;
            }
            s_fresh.insert(id);
            s_notice.emplace_back(id, MinutesCleanText(JsonString(item, "title")));
            ++fresh;
        }
    }
    // 第一次只取基线（开机前的事件不提示）；网关重启后序号变小时也重置基线
    if (last >= 0) {
        s_event_seq = last;
    }
    if (fresh > 0) {
        s_want_list = true;  // 列表里的状态也要更新
        s_list_state.loading = true;
        ESP_LOGI(kTag, "operation=events result=ok fresh=%d", fresh);
    }
}

// ---- 任务 -------------------------------------------------------------------------

namespace {
enum class JobKind : uint8_t { None, Transcript, Detail, List, Events };

struct Job {
    JobKind kind = JobKind::None;
    std::string id;
    int page = 0;
};

}  // namespace

// 用户在等的先做：逐字稿 > 详情 > 列表 > 事件
static Job TakeJobLocked() {
    Job job;
    if (!s_want_transcripts.empty()) {
        job.kind = JobKind::Transcript;
        job.id = s_want_transcripts.front().id;
        job.page = s_want_transcripts.front().page;
        s_want_transcripts.pop_front();
    } else if (!s_want_details.empty()) {
        job.kind = JobKind::Detail;
        job.id = s_want_details.front();
        s_want_details.pop_front();
    } else if (s_want_list) {
        job.kind = JobKind::List;
        job.id = s_want_list_device;
        s_want_list = false;
    } else if (s_want_events) {
        job.kind = JobKind::Events;
        s_want_events = false;
    }
    return job;
}

// 配置有问题时把所有在排队的请求以同一个错误结束
static void FailAllLocked(MinutesError error) {
    if (s_want_list || s_list_state.loading) {
        s_list_state = {false, error, s_list_state.ok_epoch};
    }
    s_want_list = false;
    if (!s_want_details.empty() || s_detail_state.loading) {
        s_detail_state = {false, error, s_detail_state.ok_epoch};
    }
    s_want_details.clear();
    if (!s_want_transcripts.empty() || s_transcript_state.loading) {
        s_transcript_state = {false, error, s_transcript_state.ok_epoch};
    }
    s_want_transcripts.clear();
    s_want_events = false;
}

static void WorkerTask(void*) {
    Config config;
    const MinutesConfig state = LoadConfig(config);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_config_state = state;
        if (state != MinutesConfig::Ok) {
            FailAllLocked(ConfigError(state));
        }
    }
    if (state != MinutesConfig::Ok) {
        ESP_LOGW(kTag, "operation=load_config result=%s", MinutesConfigName(state));
        Notify();
    }
    for (;;) {
        Job job;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            if (s_config_state == MinutesConfig::Ok) {
                job = TakeJobLocked();
            }
            if (job.kind == JobKind::None) {
                // 在锁内清掉运行标记：此后新来的请求会自己起任务
                s_task_running.store(false, std::memory_order_release);
                break;
            }
        }
        try {
            switch (job.kind) {
                case JobKind::Transcript:
                    DoTranscript(config, {job.id, job.page});
                    break;
                case JobKind::Detail:
                    DoDetail(config, job.id);
                    break;
                case JobKind::List:
                    DoList(config, job.id);
                    break;
                case JobKind::Events:
                    DoEvents(config);
                    break;
                default:
                    break;
            }
        } catch (const std::bad_alloc&) {
            ESP_LOGW(kTag, "operation=job kind=%d result=no_memory", static_cast<int>(job.kind));
            std::lock_guard<std::mutex> lock(s_mutex);
            if (job.kind == JobKind::List) {
                s_list_state = {false, MinutesError::NoMemory, s_list_state.ok_epoch};
            } else if (job.kind == JobKind::Detail && s_detail_state_id == job.id) {
                s_detail_state = {false, MinutesError::NoMemory, s_detail_state.ok_epoch};
            } else if (job.kind == JobKind::Transcript) {
                s_transcript_state = {false, MinutesError::NoMemory, s_transcript_state.ok_epoch};
            }
        }
        Notify();
    }
    vTaskDelete(nullptr);
}

// 调用方已持锁
static void KickLocked() {
    if (s_task_running.exchange(true, std::memory_order_acq_rel)) {
        return;  // 正在跑：循环会取到新请求
    }
    // 内部 RAM 栈：TLS 握手与 SD 访问（ReadAll 在栈上用 2KB 缓冲）
    if (FirmwareCreateTask(WorkerTask, "minutes_net", 10 * 1024, nullptr, tskIDLE_PRIORITY + 2, nullptr, 0, 0) !=
        pdPASS) {
        s_task_running.store(false, std::memory_order_release);
        ESP_LOGW(kTag, "operation=start_task result=no_memory");
        FailAllLocked(MinutesError::NoMemory);
    }
}

// ---- 对外接口 ---------------------------------------------------------------------

const char* MinutesGatewayPath() {
    return MINUTES_GATEWAY_PATH;
}

void MinutesSetListener(void (*listener)()) {
    s_listener.store(listener);
}

void MinutesRequestList(const std::string& device) {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_want_list = true;
    s_want_list_device = device;
    s_list_state.loading = true;
    KickLocked();
}

void MinutesRequestDetail(const std::string& id) {
    if (id.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_detail_state_id != id) {
        s_detail_state_id = id;
        s_detail_state = {};
    }
    s_detail_state.loading = true;
    if (std::find(s_want_details.begin(), s_want_details.end(), id) == s_want_details.end()) {
        s_want_details.push_front(id);  // 最新的先做
        while (s_want_details.size() > kMaxPendingDetails) {
            s_want_details.pop_back();
        }
    }
    KickLocked();
}

void MinutesRequestTranscript(const std::string& id, int page) {
    if (id.empty() || page < 1) {
        return;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    s_transcript_state_key = {id, page};
    if (TranscriptEntry* entry = FindTranscriptLocked(id, page)) {
        entry->used = ++s_use_clock;
        s_transcript_state = {false, MinutesError::None, s_transcript_state.ok_epoch};
        return;  // 已缓存：逐字稿不会再变
    }
    s_transcript_state = {true, MinutesError::None, 0};
    const auto same = [&](const TranscriptKey& k) { return k.id == id && k.page == page; };
    if (std::find_if(s_want_transcripts.begin(), s_want_transcripts.end(), same) == s_want_transcripts.end()) {
        s_want_transcripts.push_front({id, page});
        while (s_want_transcripts.size() > kMaxPendingTranscripts) {
            s_want_transcripts.pop_back();
        }
    }
    KickLocked();
}

// 预取用：排在后面、不改「当前页」状态
static void PrefetchTranscriptLocked(const std::string& id, int page) {
    if (FindTranscriptLocked(id, page) != nullptr) {
        return;
    }
    const auto same = [&](const TranscriptKey& k) { return k.id == id && k.page == page; };
    if (std::find_if(s_want_transcripts.begin(), s_want_transcripts.end(), same) == s_want_transcripts.end() &&
        s_want_transcripts.size() < kMaxPendingTranscripts) {
        s_want_transcripts.push_back({id, page});
    }
}

void MinutesRequestEvents() {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_want_events = true;
    KickLocked();
}

MinutesConfig MinutesGetConfig() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_config_state;
}

MinutesListPtr MinutesGetList() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_list;
}

MinutesDetailPtr MinutesGetDetail(const std::string& id) {
    std::lock_guard<std::mutex> lock(s_mutex);
    const DetailEntry* entry = FindDetailLocked(id);
    return entry != nullptr ? entry->detail : nullptr;
}

MinutesTranscriptPtr MinutesGetTranscript(const std::string& id, int page) {
    std::lock_guard<std::mutex> lock(s_mutex);
    TranscriptEntry* entry = FindTranscriptLocked(id, page);
    if (entry == nullptr) {
        return nullptr;
    }
    // 看到这一页时顺手预取下一页（翻到页尾不用等）
    if (entry->data && entry->data->page < entry->data->pages && entry->data->page == page) {
        PrefetchTranscriptLocked(id, page + 1);
        KickLocked();
    }
    return entry->data;
}

MinutesFetchState MinutesListState() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_list_state;
}

MinutesFetchState MinutesDetailState(const std::string& id) {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_detail_state_id == id ? s_detail_state : MinutesFetchState{};
}

MinutesFetchState MinutesTranscriptState(const std::string& id, int page) {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_transcript_state_key.id == id && s_transcript_state_key.page == page ? s_transcript_state
                                                                                   : MinutesFetchState{};
}

bool MinutesIsFresh(const std::string& id) {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_fresh.count(id) != 0;
}

void MinutesMarkSeen(const std::string& id) {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_fresh.erase(id);
}

MinutesNotice MinutesTakeNotice() {
    std::lock_guard<std::mutex> lock(s_mutex);
    MinutesNotice notice;
    if (s_notice.empty()) {
        return notice;
    }
    notice.id = s_notice.back().first;
    notice.title = s_notice.back().second.empty() ? std::string("未命名听记") : s_notice.back().second;
    notice.count = static_cast<int>(s_notice.size());
    s_notice.clear();
    return notice;
}

const char* MinutesErrorText(MinutesError error) {
    switch (error) {
        case MinutesError::None:
            return "";
        case MinutesError::NoConfig:
            return "未配置服务器";
        case MinutesError::BadConfig:
            return "服务器配置格式不对";
        case MinutesError::NoSd:
            return "读不到存储卡";
        case MinutesError::Offline:
            return "设备未联网";
        case MinutesError::Network:
            return "连不上服务器";
        case MinutesError::Forbidden:
            return "设备令牌不对";
        case MinutesError::NotFound:
            return "服务器上没有这条听记";
        case MinutesError::NeedReauth:
            return "需要重新授权（在服务器上运行授权脚本）";
        case MinutesError::ServerNotConfigured:
            return "服务器还没有授权千问听记";
        case MinutesError::Busy:
            return "服务器忙，稍后再试";
        case MinutesError::Server:
            return "服务器出错";
        case MinutesError::BadData:
            return "服务器返回的数据无法解析";
        case MinutesError::NoMemory:
        default:
            return "内存不足，稍后再试";
    }
}

const char* MinutesErrorName(MinutesError error) {
    static constexpr const char* kNames[] = {"none",    "no_config", "bad_config", "no_sd",    "offline",
                                             "network", "forbidden", "not_found",  "need_reauth",
                                             "server_not_configured", "busy", "server", "bad_data", "no_memory"};
    const auto index = static_cast<size_t>(error);
    return index < sizeof(kNames) / sizeof(kNames[0]) ? kNames[index] : "unknown";
}

const char* MinutesAuthName(MinutesAuth auth) {
    switch (auth) {
        case MinutesAuth::Ok:
            return "ok";
        case MinutesAuth::NeedReauth:
            return "need_reauth";
        case MinutesAuth::NotConfigured:
            return "not_configured";
        case MinutesAuth::Unknown:
        default:
            return "unknown";
    }
}

const char* MinutesConfigName(MinutesConfig config) {
    switch (config) {
        case MinutesConfig::Missing:
            return "missing";
        case MinutesConfig::Invalid:
            return "invalid";
        case MinutesConfig::NoSd:
            return "no_sd";
        case MinutesConfig::Ok:
            return "ok";
        case MinutesConfig::Unknown:
        default:
            return "unknown";
    }
}

void MinutesPostOpenRequest(const std::string& id) {
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_open_request = id;
    }
    if (auto hook = s_open_hook.load()) {
        hook();
    }
}

std::string MinutesTakeOpenRequest() {
    std::lock_guard<std::mutex> lock(s_mutex);
    std::string id;
    id.swap(s_open_request);
    return id;
}

void MinutesSetOpenHook(void (*hook)()) {
    s_open_hook.store(hook);
}
