#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "infra/tasks/task_create.h"
#include "weather_cache.h"
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "business/weather/lunar_calendar.h"
#include "business/weather/open_meteo.h"
#include "infra/storage/sd_paths.h"
#include "infra/storage/settings.h"

// 天气来源：Open-Meteo（免密钥）。位置来自设置→天气、Muse 的 ink.set_location 或 SD 上的 weather_location.txt，
// 写同一份 NVS 位置，以最后一次为准；不做 IP 定位（设备走漫游卡时 IP 会被定位到别的国家）。没有位置就不显示天气。
// 农历在本地算（lunar_calendar），与天气来源、网络都无关。

static const char* TAG = "Weather";
static constexpr int kHttpTimeoutMs = 15000;
static constexpr size_t kResponseMaxBytes = 8 * 1024;
static constexpr size_t kGeocodeMaxBytes = 16 * 1024;   // 8 条候选实测约 2-3KB
static constexpr const char* kNs = "wx";                         // 新命名空间；出厂固件的 weather 缓存不再读取
static constexpr int64_t kRefreshIntervalUs = 60LL * 60 * 1000000;   // 成功后一小时再取
static constexpr int64_t kRetryIntervalUs = 10LL * 60 * 1000000;     // 失败后十分钟再试
static constexpr int64_t kNoLocationRecheckUs = 30LL * 60 * 1000000; // 没有位置时隔半小时再看一次 SD 文件
static constexpr int64_t kMaxAgeSeconds = 24 * 60 * 60;              // 超过一天的天气不再显示

static std::mutex s_mutex;            // 保护下面这些状态
static WeatherSnap s_cache;           // 天气部分（lunar 在快照时现算）
static WeatherLocation s_location;
static bool s_location_loaded = false;  // 已从 NVS 读过位置
static bool s_location_dirty = false;   // 内存里的位置还没落盘
static int64_t s_fetched_us = 0;        // 本次开机最近一次成功的单调时间；0 = 没有
static int64_t s_attempt_us = 0;        // 最近一次尝试（含读 SD）的单调时间
static WeatherStatus s_status;

static std::mutex s_fetch_mutex;
// 调试注入的假天气（standby_weather_test）：from_us 之后 WeatherCacheSnapshot 返回它；受 s_mutex 保护
static struct {
    bool on = false;
    int temp = 0;
    char code[8] = {};
    int64_t from_us = 0;
} s_override;
static std::atomic<bool> s_task_running{false};
static std::atomic<bool> s_again{false};
static std::atomic<bool> s_force{false};
static void (*s_refresh_completed)() = nullptr;

static int64_t NowEpoch() {
    const time_t now = time(nullptr);
    return now >= 1577836800 ? static_cast<int64_t>(now) : 0;  // 2020 年之前视为未对时
}

static void FormatCoord(double value, char* out, size_t capacity) {
    std::snprintf(out, capacity, "%.5f", value);
}

// ---- NVS（内部 RAM 栈的后台任务里调用） ---------------------------------------------

static void LoadLocationLocked(Settings& settings) {
    const std::string city = settings.GetString("city");
    const std::string lat = settings.GetString("lat");
    const std::string lon = settings.GetString("lon");
    s_location = {};
    if (city.empty() || lat.empty() || lon.empty()) {
        return;
    }
    const double latitude = std::strtod(lat.c_str(), nullptr);
    const double longitude = std::strtod(lon.c_str(), nullptr);
    if (!WeatherLocationValid(city, latitude, longitude) || city.size() >= sizeof(s_location.city)) {
        return;
    }
    s_location.valid = true;
    strlcpy(s_location.city, city.c_str(), sizeof(s_location.city));
    s_location.latitude = latitude;
    s_location.longitude = longitude;
    const int32_t source = settings.GetInt("src", 0);
    s_location.source = source >= 0 && source <= static_cast<int32_t>(WeatherSource::kDebug)
                            ? static_cast<WeatherSource>(source)
                            : WeatherSource::kUnknown;
}

static bool SameLocation(const WeatherLocation& a, double latitude, double longitude) {
    return a.valid && std::fabs(a.latitude - latitude) < 1e-4 && std::fabs(a.longitude - longitude) < 1e-4;
}

// 上次存下的天气（同一位置、一天以内）读回内存：开机后不联网也能显示
static void LoadSnapshotLocked(Settings& settings) {
    const std::string lat = settings.GetString("s_lat");
    const std::string lon = settings.GetString("s_lon");
    const int64_t at = settings.GetInt("s_at", 0);
    const int64_t now = NowEpoch();
    if (lat.empty() || lon.empty() || at <= 0 ||
        !SameLocation(s_location, std::strtod(lat.c_str(), nullptr), std::strtod(lon.c_str(), nullptr)) ||
        (now != 0 && (now - at > kMaxAgeSeconds || now < at))) {
        return;
    }
    WeatherSnap snap;
    const std::string icon = settings.GetString("s_icon");
    strlcpy(snap.icon_code, icon.c_str(), sizeof(snap.icon_code));
    if (const WeatherPhenom* phenom = WeatherFindPhenom(snap.icon_code)) {
        strlcpy(snap.text, phenom->zh, sizeof(snap.text));
    }
    snap.has_temp = true;
    snap.temp = settings.GetInt("s_temp", 0);
    snap.humidity = settings.GetInt("s_hum", -1);
    snap.has_range = settings.GetBool("s_hr", false);
    snap.temp_max = settings.GetInt("s_tmax", 0);
    snap.temp_min = settings.GetInt("s_tmin", 0);
    snap.fetched_at = at;
    snap.valid = true;
    s_cache = snap;
    ESP_LOGI(TAG, "operation=load_snapshot age_s=%ld", static_cast<long>(now ? now - at : -1));
}

static void SaveLocation(const WeatherLocation& location, const char* file_line) {
    Settings settings(kNs, true);
    if (!location.valid) {
        // 清除：只删位置（上次的天气快照按经纬度对不上，自然不会再读回）；loc_file 保留，旧 SD 文件不会被重新采用
        bool ok = true;
        for (const char* key : {"city", "lat", "lon", "src"}) {
            ok = settings.EraseKey(key) && ok;
        }
        if (!ok || !settings.Commit()) {
            ESP_LOGW(TAG, "operation=clear_location result=storage_error");
        }
        return;
    }
    char lat[24];
    char lon[24];
    FormatCoord(location.latitude, lat, sizeof(lat));
    FormatCoord(location.longitude, lon, sizeof(lon));
    bool ok = settings.SetString("city", location.city) && settings.SetString("lat", lat) &&
              settings.SetString("lon", lon) && settings.SetInt("src", static_cast<int32_t>(location.source));
    if (file_line != nullptr) {
        ok = settings.SetString("loc_file", file_line) && ok;
    }
    if (!ok || !settings.Commit()) {
        ESP_LOGW(TAG, "operation=save_location result=storage_error; RAM retained");
    }
}

static void SaveSnapshot(const WeatherSnap& snap, const WeatherLocation& location) {
    Settings settings(kNs, true);
    char lat[24];
    char lon[24];
    FormatCoord(location.latitude, lat, sizeof(lat));
    FormatCoord(location.longitude, lon, sizeof(lon));
    const bool ok = settings.SetString("s_lat", lat) && settings.SetString("s_lon", lon) &&
                    settings.SetInt("s_at", static_cast<int32_t>(snap.fetched_at)) &&
                    settings.SetString("s_icon", snap.icon_code) && settings.SetInt("s_temp", snap.temp) &&
                    settings.SetInt("s_hum", snap.humidity) && settings.SetBool("s_hr", snap.has_range) &&
                    settings.SetInt("s_tmax", snap.temp_max) && settings.SetInt("s_tmin", snap.temp_min);
    if (!ok || !settings.Commit()) {
        ESP_LOGW(TAG, "operation=save_snapshot result=storage_error; RAM retained");
    }
}

// SD 上的 weather_location.txt：内容与上次采用的不同时才采用（之后 Muse 设置的位置不会被旧文件覆盖）
static void AdoptSdLocationFile() {
    std::string line;
    {
        SdAccessTransaction access;
        if (!access) {
            return;
        }
        std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(SD_PATH_WEATHER_LOCATION, "rb"), std::fclose);
        if (!file) {
            return;
        }
        char buffer[160];
        const size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, file.get());
        buffer[n] = '\0';
        line.assign(buffer, n);
    }
    const size_t newline = line.find_first_of("\r\n");
    if (newline != std::string::npos) {
        line.resize(newline);
    }
    if (line.empty()) {
        return;
    }
    std::string adopted;
    {
        Settings settings(kNs, false);
        adopted = settings.GetString("loc_file");
    }
    if (adopted == line) {
        return;
    }
    WeatherLocationText parsed;
    if (!WeatherParseLocationLine(line, parsed) || parsed.city.size() >= sizeof(WeatherLocation::city)) {
        ESP_LOGW(TAG, "operation=sd_location result=invalid bytes=%u", static_cast<unsigned>(line.size()));
        return;
    }
    WeatherLocation location;
    location.valid = true;
    strlcpy(location.city, parsed.city.c_str(), sizeof(location.city));
    location.latitude = parsed.latitude;
    location.longitude = parsed.longitude;
    location.source = WeatherSource::kSdFile;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!SameLocation(s_location, location.latitude, location.longitude)) {
            s_cache = {};
            s_fetched_us = 0;
        }
        s_location = location;
        s_location_dirty = false;
    }
    SaveLocation(location, line.c_str());
    ESP_LOGI(TAG, "operation=sd_location result=adopted");
}

// ---- HTTP -------------------------------------------------------------------------

// 第三方接口的小响应 GET；失败时 error 为英文短语（静态字符串）
static bool HttpGetSmall(const char* url, size_t max_bytes, std::string& body, int& http_status, const char*& error) {
    http_status = 0;
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        error = "no network";
        return false;
    }
    auto http = network->CreateHttp(0);
    if (http == nullptr) {
        error = "http unavailable";
        return false;
    }
    http->SetTimeout(kHttpTimeoutMs);
    // 第三方接口：不带设备的公共请求头（里面有设备标识）
    if (!http->Open("GET", url)) {
        error = "connect failed";
        return false;
    }
    http_status = http->GetStatusCode();
    body = http->ReadAll();
    http->Close();
    if (http_status < 200 || http_status >= 300) {
        error = "http status";
        return false;
    }
    if (body.empty() || body.size() > max_bytes) {
        error = "bad body size";
        return false;
    }
    return true;
}

static bool FetchOpenMeteo(const WeatherLocation& location, OpenMeteoNow& now, int& http_status, const char*& error) {
    http_status = 0;
    char url[256];
    if (!OpenMeteoBuildUrl(location.latitude, location.longitude, url, sizeof(url))) {
        error = "bad location";
        return false;
    }
    std::string body;
    if (!HttpGetSmall(url, kResponseMaxBytes, body, http_status, error)) {
        return false;
    }
    if (!OpenMeteoParse(body.c_str(), body.size(), now)) {
        error = "parse failed";
        return false;
    }
    return true;
}

// ---- 对外接口 ---------------------------------------------------------------------

static bool NeedsWorkLocked(int64_t now_us) {
    if (!s_location_loaded || s_location_dirty || s_force.load()) {
        return true;
    }
    if (!s_location.valid) {
        return s_attempt_us == 0 || now_us - s_attempt_us >= kNoLocationRecheckUs;
    }
    if (s_fetched_us != 0 && now_us - s_fetched_us < kRefreshIntervalUs) {
        return false;
    }
    return s_attempt_us == 0 || now_us - s_attempt_us >= kRetryIntervalUs;
}

bool WeatherCacheIsToday() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return !NeedsWorkLocked(esp_timer_get_time());
}

bool WeatherLunarToday(char* out, size_t capacity) {
    if (out == nullptr || capacity == 0) {
        return false;
    }
    out[0] = '\0';
    const time_t now = time(nullptr);
    struct tm local = {};
    if (now < 1577836800 || localtime_r(&now, &local) == nullptr) {
        return false;
    }
    return LunarFormatDate(local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, out, capacity);
}

WeatherSnap WeatherCacheSnapshot() {
    WeatherSnap snap;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        snap = s_location.valid ? s_cache : WeatherSnap{};
    }
    const int64_t now = NowEpoch();
    if (snap.valid && snap.fetched_at != 0 && now != 0 && now - snap.fetched_at > kMaxAgeSeconds) {
        snap = WeatherSnap{};  // 太旧：不显示
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_override.on && esp_timer_get_time() >= s_override.from_us) {
            // 调试注入的假天气：只换温度与现象，其余（湿度、全天范围）沿用真实缓存
            snap.valid = true;
            snap.has_temp = true;
            snap.temp = s_override.temp;
            strlcpy(snap.icon_code, s_override.code, sizeof(snap.icon_code));
            const WeatherPhenom* phenom = WeatherFindPhenom(s_override.code);
            strlcpy(snap.text, phenom ? phenom->zh : "", sizeof(snap.text));
            snap.fetched_at = now;
        }
    }
    WeatherLunarToday(snap.lunar, sizeof(snap.lunar));
    return snap;
}

void WeatherDebugOverride(bool on, int temp, const char* code, int delay_s) {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_override = {};
    if (!on || code == nullptr) {
        return;
    }
    s_override.on = true;
    s_override.temp = temp;
    strlcpy(s_override.code, code, sizeof(s_override.code));
    s_override.from_us = esp_timer_get_time() + static_cast<int64_t>(delay_s > 0 ? delay_s : 0) * 1000000;
}

void WeatherEnsureCached() {
    std::lock_guard<std::mutex> request(s_fetch_mutex);
    const bool force = s_force.exchange(false);
    bool load = false;
    bool save = false;  // 内存里的位置（含清除）要落盘
    WeatherLocation dirty;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        load = !s_location_loaded;
        if (s_location_dirty) {
            dirty = s_location;
            save = true;
            s_location_dirty = false;
        }
    }
    if (load) {
        Settings settings(kNs, false);
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_location_loaded) {
            // 加载期间有人设了位置：以内存里的新值为准
            if (!save && !s_location_dirty) {
                LoadLocationLocked(settings);
            }
            if (s_location.valid && !s_cache.valid) {
                LoadSnapshotLocked(settings);
            }
            s_location_loaded = true;
        }
    }
    if (save) {
        SaveLocation(dirty, nullptr);
    }
    // 待机中（保持信号时也会在待机里按小时取天气）SD 已停放：不去读位置文件，退出待机后照常
    if (!SdAccessIsQuiescing()) {
        AdoptSdLocationFile();
    }

    WeatherLocation location;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        const int64_t now_us = esp_timer_get_time();
        if (!force && !NeedsWorkLocked(now_us)) {
            return;
        }
        location = s_location;
        s_attempt_us = now_us;
    }
    if (!location.valid) {
        ESP_LOGI(TAG, "operation=refresh result=no_location");
        return;
    }
    if (!Board::GetInstance().IsNetworkReady()) {
        std::lock_guard<std::mutex> lock(s_mutex);
        strlcpy(s_status.last_error, "network not ready", sizeof(s_status.last_error));
        s_attempt_us = 0;  // 没联网不算一次尝试：联网后的下一次调用立即取
        return;
    }
    OpenMeteoNow now;
    int http_status = 0;
    const char* error = nullptr;
    const int64_t started = esp_timer_get_time();
    bool ok = false;
    try {
        ok = FetchOpenMeteo(location, now, http_status, error);
    } catch (const std::bad_alloc&) {
        error = "no memory";
    }
    WeatherSnap snap;
    if (ok) {
        const char* code = OpenMeteoPhenomCode(now.code);
        if (code != nullptr) {
            strlcpy(snap.icon_code, code, sizeof(snap.icon_code));
            if (const WeatherPhenom* phenom = WeatherFindPhenom(code)) {
                strlcpy(snap.text, phenom->zh, sizeof(snap.text));
            }
        }
        snap.has_temp = true;
        snap.temp = now.temp;
        snap.humidity = now.humidity;
        snap.has_range = now.has_range;
        snap.temp_max = now.temp_max;
        snap.temp_min = now.temp_min;
        snap.fetched_at = NowEpoch();
        snap.valid = true;
    }
    bool still_current = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        ++s_status.attempts;
        s_status.last_attempt = NowEpoch();
        s_status.last_http = http_status;
        strlcpy(s_status.last_error, ok ? "" : (error ? error : "failed"), sizeof(s_status.last_error));
        // 取数据期间位置被改了：这次结果作废
        still_current = SameLocation(s_location, location.latitude, location.longitude);
        if (ok && still_current) {
            ++s_status.successes;
            s_cache = snap;
            s_fetched_us = esp_timer_get_time();
        }
    }
    ESP_LOGI(TAG, "operation=refresh source=open_meteo ok=%d http=%d wmo=%d temp=%d ms=%d%s%s", ok, http_status,
             now.code, now.temp, static_cast<int>((esp_timer_get_time() - started) / 1000), ok ? "" : " error=",
             ok ? "" : (error ? error : "failed"));
    if (ok && still_current) {
        SaveSnapshot(snap, location);
    }
}

void WeatherFormatCode(char* out, size_t out_len, int n) {
    if (out == nullptr || out_len == 0) {
        return;
    }
    const unsigned v = static_cast<unsigned>(n < 0 ? 0 : n) % 1000u;
    if (v >= 100u) {
        std::snprintf(out, out_len, "%u", v);
    } else {
        std::snprintf(out, out_len, "%02u", v);
    }
}

bool WeatherFormatToday(char* out, size_t out_len) {
    if (out == nullptr || out_len < 9) {
        return false;
    }
    time_t now = time(nullptr);
    struct tm tm_info = {};
    if (localtime_r(&now, &tm_info) == nullptr || tm_info.tm_year < (2020 - 1900)) {
        out[0] = '\0';
        return false;
    }
    const unsigned year = static_cast<unsigned>(tm_info.tm_year + 1900) % 10000u;
    const unsigned month = static_cast<unsigned>(tm_info.tm_mon + 1) % 100u;
    const unsigned day = static_cast<unsigned>(tm_info.tm_mday) % 100u;
    std::snprintf(out, out_len, "%04u%02u%02u", year, month, day);
    return true;
}

static void WeatherRefreshTask(void*) {
    do {
        s_again.store(false);
        try {
            WeatherEnsureCached();
        } catch (const std::bad_alloc&) {
            ESP_LOGW(TAG, "operation=weather_refresh stage=fetch result=no_memory");
        }
    } while (s_again.exchange(false));
    const auto completed = s_refresh_completed;
    s_task_running.store(false, std::memory_order_release);
    if (completed != nullptr) {
        completed();
    }
    vTaskDelete(nullptr);
}

static bool StartRefreshTask(void (*completed)()) {
    if (completed != nullptr) {
        s_refresh_completed = completed;
    }
    if (s_task_running.exchange(true, std::memory_order_acq_rel)) {
        s_again.store(true);  // 正在跑：跑完再来一轮
        return true;
    }
    // 内部 RAM 栈：要读写 NVS、做 TLS 握手
    if (FirmwareCreateTask(WeatherRefreshTask, "weather_refresh", 10 * 1024, nullptr, tskIDLE_PRIORITY + 2, nullptr, 0,
                           0) != pdPASS) {
        s_task_running.store(false, std::memory_order_release);
        ESP_LOGW(TAG, "operation=weather_refresh stage=create_task result=no_memory");
        return false;
    }
    return true;
}

bool WeatherRequestEnsure(void (*completed)()) {
    if (WeatherCacheIsToday()) {
        return true;
    }
    {
        // 位置已读出、网络没起来：不必起任务（联网后的下一次调用再取）
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_location_loaded && !s_location_dirty && !s_force.load() && s_location.valid &&
            !Board::GetInstance().IsNetworkReady()) {
            return true;
        }
    }
    return StartRefreshTask(completed);
}

bool WeatherRequestRefresh() {
    s_force.store(true);
    return StartRefreshTask(nullptr);
}

WeatherLocation WeatherGetLocation() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_location;
}

bool WeatherSetLocation(const char* city, double latitude, double longitude, WeatherSource source) {
    if (city == nullptr || !WeatherLocationValid(city, latitude, longitude) ||
        std::strlen(city) >= sizeof(WeatherLocation::city)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!SameLocation(s_location, latitude, longitude)) {
            s_cache = {};  // 旧位置的天气不再显示
            s_fetched_us = 0;
        }
        s_location.valid = true;
        strlcpy(s_location.city, city, sizeof(s_location.city));
        s_location.latitude = latitude;
        s_location.longitude = longitude;
        s_location.source = source;
        s_location_dirty = true;
        s_status.last_error[0] = '\0';  // 上一个位置的失败原因不再适用
        s_status.last_http = 0;
    }
    ESP_LOGI(TAG, "operation=set_location city_bytes=%u source=%d", static_cast<unsigned>(std::strlen(city)),
             static_cast<int>(source));
    WeatherRequestRefresh();
    return true;
}

void WeatherClearLocation() {
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_location = {};
        s_cache = {};
        s_fetched_us = 0;
        s_location_dirty = true;
        s_status.last_error[0] = '\0';
        s_status.last_http = 0;
    }
    ESP_LOGI(TAG, "operation=clear_location");
    StartRefreshTask(nullptr);  // 只为落盘；没有位置时不会联网
}

// ---- 按城市名搜索 -------------------------------------------------------------------

struct SearchRequest {
    uint32_t id = 0;
    std::string name;
    std::string language;
    WeatherSearchDone done = nullptr;
    void* context = nullptr;
};

static std::mutex s_search_mutex;           // 保护 s_search_pending 与 s_search_running
static SearchRequest s_search_pending;      // id == 0 表示没有待办
static bool s_search_running = false;
static std::atomic<uint32_t> s_search_seq{0};

static void RunSearch(const SearchRequest& request, WeatherSearchResult& result) {
    result.id = request.id;
    if (!Board::GetInstance().IsNetworkReady()) {
        result.status = WeatherSearchStatus::kNoNetwork;
        result.error = "network not ready";
        return;
    }
    char url[512];
    if (!OpenMeteoBuildGeocodeUrl(request.name.c_str(), request.language.c_str(), url, sizeof(url))) {
        result.error = "bad name";
        return;
    }
    std::string body;
    const char* error = nullptr;
    if (!HttpGetSmall(url, kGeocodeMaxBytes, body, result.http, error)) {
        result.error = error ? error : "failed";
        return;
    }
    if (!OpenMeteoParseGeocode(body.c_str(), body.size(), result.places)) {
        result.error = "parse failed";
        return;
    }
    result.status = result.places.empty() ? WeatherSearchStatus::kNoResults : WeatherSearchStatus::kOk;
}

static void WeatherSearchTask(void*) {
    for (;;) {
        SearchRequest request;
        {
            std::lock_guard<std::mutex> lock(s_search_mutex);
            if (s_search_pending.id == 0) {
                s_search_running = false;
                break;
            }
            request = std::move(s_search_pending);
            s_search_pending = {};
        }
        WeatherSearchResult result;
        const int64_t started = esp_timer_get_time();
        try {
            RunSearch(request, result);
        } catch (const std::bad_alloc&) {
            result.status = WeatherSearchStatus::kFailed;
            result.error = "no memory";
            result.places.clear();
        }
        ESP_LOGI(TAG, "operation=search id=%u status=%d http=%d places=%u ms=%d%s%s",
                 static_cast<unsigned>(result.id), static_cast<int>(result.status), result.http,
                 static_cast<unsigned>(result.places.size()),
                 static_cast<int>((esp_timer_get_time() - started) / 1000), result.error[0] ? " error=" : "",
                 result.error);
        if (request.done != nullptr) {
            request.done(result, request.context);
        }
    }
    vTaskDelete(nullptr);
}

uint32_t WeatherSearchCity(const char* name, const char* language, WeatherSearchDone done, void* context) {
    char probe[512];
    if (name == nullptr || !OpenMeteoBuildGeocodeUrl(name, language, probe, sizeof(probe))) {
        return 0;
    }
    uint32_t id = s_search_seq.fetch_add(1) + 1;
    if (id == 0) {
        id = s_search_seq.fetch_add(1) + 1;
    }
    bool start = false;
    try {
        std::lock_guard<std::mutex> lock(s_search_mutex);
        s_search_pending.id = id;
        s_search_pending.name = name;
        s_search_pending.language = language != nullptr ? language : "";
        s_search_pending.done = done;
        s_search_pending.context = context;
        start = !s_search_running;
        s_search_running = true;
    } catch (const std::bad_alloc&) {
        std::lock_guard<std::mutex> lock(s_search_mutex);
        s_search_pending = {};
        return 0;
    }
    if (!start) {
        return id;  // 正在跑：跑完当前这个再接着跑最新的
    }
    // 内部 RAM 栈：TLS 握手
    if (FirmwareCreateTask(WeatherSearchTask, "weather_search", 10 * 1024, nullptr, tskIDLE_PRIORITY + 2, nullptr, 0,
                           0) != pdPASS) {
        std::lock_guard<std::mutex> lock(s_search_mutex);
        s_search_pending = {};
        s_search_running = false;
        ESP_LOGW(TAG, "operation=search stage=create_task result=no_memory");
        return 0;
    }
    return id;
}

WeatherStatus WeatherGetStatus() {
    std::lock_guard<std::mutex> lock(s_mutex);
    WeatherStatus status = s_status;
    status.location = s_location;
    status.busy = s_task_running.load();
    return status;
}
