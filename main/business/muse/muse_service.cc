#include "business/muse/muse_service.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <cJSON.h>
#include <esp_app_desc.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mutex>
#include "boards/common/board/board.h"
#include "business/muse/muse_brief.h"
#include "business/muse/muse_briefs.h"
#include "business/muse/muse_inbox.h"
#include "business/muse/muse_store.h"
#include "business/weather/weather_cache.h"
#include "infra/storage/settings.h"
#include "infra/tasks/task_create.h"
#include "muse_link.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/power_lifecycle.h"
#include "sysmgmt/tasks/task_executor.h"

static constexpr const char* kTag = "MuseService";
static constexpr uint32_t kTaskStackBytes = 12 * 1024;  // 内部 RAM；TLS 握手、Noise 与 NVS 都在这个栈上
static constexpr const char* kModelId = "metalio-ink4-plus";
static constexpr const char* kModelName = "Metalio E-Ink4 Plus";
static constexpr const char* kDisplayName = "Metalio";
static constexpr const char* kPrefsNamespace = "muse";       // 与凭据同一个命名空间，键不同
static constexpr const char* kKeepOnlineKey = "keep_online";
static constexpr int64_t kNetworkKickMinIntervalUs = 15LL * 1000000;  // 联网事件触发重连的最小间隔

// device.guide：给 Muse 读的使用说明（Markdown，≤4096 字节）。
static const char kGuide[] =
    "# Metalio E-Ink4 Plus\n"
    "\n"
    "A 4.7-inch black-and-white e-ink screen standing on the user's desk, always on (it keeps the image "
    "without power). Its standby screen is a newspaper-style desk brief made from your latest ink.brief, "
    "turning to the next page every few minutes; the user reads it at a glance from across the desk. Slow "
    "refresh, no color, no images.\n"
    "\n"
    "## Commands\n"
    "- `ink.brief`: a structured briefing. USE THIS for every periodic digest (定时简报、聚合简报、日报、情报摘要). "
    "Latest 12 kept.\n"
    "- `ink.push`: one plain-text message (latest 30 kept), for notes and reminders, not digests.\n"
    "- `ink.status`: battery, whether the Muse page is open, unread count.\n"
    "- `ink.set_location`: the city for the weather shown on the screen. When the user tells you where "
    "they are (我在 XX), look up that city's latitude and longitude and call it once.\n"
    "\n"
    "## How the desk screen lays out a brief\n"
    "- Each page: one headline plus up to 4 smaller items, about 5 items per page.\n"
    "- The FIRST item of each section becomes a headline (big bold \"title，summary\", about 26 Chinese "
    "characters fit, then 2-4 lines of body). The other items follow in order as smaller items: title on "
    "one line (about 13 Chinese characters fit), then `detail` in two lines.\n"
    "\n"
    "## ink.brief fields\n"
    "- `title`: briefing name, at most 12 Chinese characters, no date. `issue` (optional): e.g. \"12-12 23:58\".\n"
    "- `sections`: 1-8, each {\"name\": 2-4 Chinese characters, \"items\": 1-12}; at most 40 items. Most "
    "important section first; put its strongest item first.\n"
    "- item `title` (required): a short phrase, at most 20 Chinese characters (hard limit 40), no trailing "
    "punctuation.\n"
    "- item `summary`: one short clause completing the headline, at most 24 Chinese characters (hard limit "
    "60). Do not repeat the title.\n"
    "- item `detail`: shown under a smaller item. 30-50 Chinese characters (hard limit 60), one or two "
    "sentences, must carry the key fact (number, name, what changed), must not repeat the title. Always "
    "fill it.\n"
    "- item `body`: full text, shown when the user opens the item. Paragraphs separated by \"\\n\".\n"
    "- 1st item of a section = lead, half the desk: its `body` shows there, write 120-200 chars with key facts.\n"
    "- item `sources`: short tags like [\"X\",\"LD\"]. Do not write [X] in the text. `note`: one closing line.\n"
    "- Whole params at most 24576 bytes. A rejected call names the field over its limit: shorten it and "
    "resend.\n"
    "\n"
    "`detail` for the title \"联发科路由器认证绕过漏洞\":\n"
    "- Good: \"联发科方案的 Wi-Fi 路由器可绕过登录认证直接进后台，有这类设备的尽快查固件更新。\"\n"
    "- Bad: \"联发科路由器出现认证绕过漏洞，值得关注。\" (repeats the title, no fact)\n"
    "\n"
    "Every item must say what it is, what it is for, and how it matters to the user. Introduce a new tool or "
    "project by its purpose in one sentence first.\n"
    "\n"
    "Example item: {\"title\":\"OpenAI 营收吃紧\",\"summary\":\"GPT-6.3 Astra 被推出来救场\",\"detail\":"
    "\"WSJ 转述：11 月企业营收比目标低 42%，大客户在上一代的花费少了约 95%。\",\"body\":\"转述《华尔街日报》"
    "称……\",\"sources\":[\"X\"]}\n"
    "\n"
    "## Writing for this screen\n"
    "- PLAIN TEXT only (纯文本): no Markdown, no #, *, backticks, tables, links or HTML.\n"
    "- Emoji and rare symbols may not render. Write in the user's language, usually Simplified Chinese.\n"
    "- `ink.push`: `text` at most about 1500 Chinese characters (hard limit 8192 bytes), `title` at most 20.\n"
    "\n"
    "## Etiquette\n"
    "- Push at most about once an hour (不要频繁推送); merge small updates. `urgent: true` only for things "
    "that cannot wait.\n"
    "- The user cannot reply on this link. When the device is asleep or offline the call fails: try again "
    "at the next scheduled time, not in a loop.\n"
    "\n"
    "## Results\n"
    "- `ink.brief`: {\"shown\":true,\"id\":N,\"sections\":N,\"items\":N,\"foreground\":bool,\"unread\":N}. "
    "`ink.set_location`: {\"ok\":true,\"city\":\"...\"}.\n"
    "- Errors are plain sentences, e.g. \"sections[0].items[2].detail is too long (max 60 characters...)\".\n";
static_assert(sizeof(kGuide) - 1 <= MUSE_LINK_GUIDE_MAX, "device.guide 超过 4096 字节");

static std::atomic<bool> s_started{false};
static std::atomic<bool> s_restart{false};
static std::atomic<bool> s_foreground{false};
static std::atomic<bool> s_config_error{false};
static std::atomic<bool> s_dev_override{false};
static std::atomic<int> s_last_error{0};
static std::atomic<uint32_t> s_pushes{0};
static std::atomic<TaskHandle_t> s_task{nullptr};
static uint32_t s_loaded_generation = 0;  // 只在会话任务里读写
static std::atomic<bool> s_keep_online{true};          // 「保持在线」开关的内存值
static std::atomic<bool> s_keep_online_touched{false}; // 用户已在本次开机改过：开机读盘不再覆盖
static std::atomic<int> s_keep_online_pending{-1};     // 待落盘的值；-1 = 没有
static std::atomic<int64_t> s_last_network_kick_us{0};

// 整数偏好（与「保持在线」同一个命名空间）：内存里立即生效，落盘在存储任务里做
// 待机方向沿用旧的单一「简报方向」键 brief_orient：老用户升级后待机方向继承旧值；
// 应用内方向是新键 app_orient，没设过一律竖屏（旧值不迁移过来）。
enum IntPref : uint8_t { kPrefStandbyBrief, kPrefStandbyOrient, kPrefCarousel, kPrefAppOrient, kPrefCount };
static constexpr const char* const kIntPrefKeys[kPrefCount] = {"standby_brief", "brief_orient", "brief_carousel",
                                                               "app_orient"};
// 待机简报：未设置；待机方向：自动；待机轮播：每 5 分钟；应用内方向：竖屏
static constexpr int kIntPrefDefaults[kPrefCount] = {-1, kMuseBriefOrientAuto, kMuseCarouselDefaultMinutes,
                                                     kMuseBriefOrientPortrait};
static constexpr int kNoPending = INT32_MIN;
static std::atomic<int> s_int_pref[kPrefCount] = {
    {-1}, {kMuseBriefOrientAuto}, {kMuseCarouselDefaultMinutes}, {kMuseBriefOrientPortrait}};
static std::atomic<bool> s_int_pref_touched[kPrefCount] = {};
static std::atomic<int> s_int_pref_pending[kPrefCount] = {{kNoPending}, {kNoPending}, {kNoPending}, {kNoPending}};
static std::atomic<int> s_brief_last_orient{0};  // 自动方向最近一次确认的方向（只在内存里）

// Muse 的名字（GET /identity 的 name）：注册成功后取一次，缓存到 NVS 供离线显示
static constexpr const char* kNameKey = "vm_name";
static constexpr size_t kIdentityRespBytes = 4096;
static std::mutex s_name_mutex;
static std::string s_muse_name;                       // 受 s_name_mutex 保护
static std::atomic<bool> s_identity_running{false};
static std::atomic<uint32_t> s_identity_session{UINT32_MAX};  // 已为第几个会话取过名字

// 页面在前台而网络没起来时主动拉网（见 MuseServiceEnsureNetwork）
static constexpr int kEnsureNetworkTimeoutMs = 3000;
static constexpr int64_t kEnsureNetworkIntervalUs = 15LL * 1000000;
static std::atomic<bool> s_ensure_running{false};
static std::atomic<int64_t> s_last_ensure_us{0};

MusePushResult MusePushFromJson(const char* params_json, uint32_t* id) {
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(params_json ? params_json : "{}"), cJSON_Delete);
    if (!cJSON_IsObject(root.get())) {
        return MusePushResult::BadParams;
    }
    const cJSON* text = cJSON_GetObjectItemCaseSensitive(root.get(), "text");
    const cJSON* title = cJSON_GetObjectItemCaseSensitive(root.get(), "title");
    const cJSON* source = cJSON_GetObjectItemCaseSensitive(root.get(), "source");
    const cJSON* urgent = cJSON_GetObjectItemCaseSensitive(root.get(), "urgent");
    if (text == nullptr || cJSON_IsNull(text)) {
        return MusePushResult::MissingText;
    }
    if (!cJSON_IsString(text) || (title && !cJSON_IsNull(title) && !cJSON_IsString(title)) ||
        (source && !cJSON_IsNull(source) && !cJSON_IsString(source)) ||
        (urgent && !cJSON_IsNull(urgent) && !cJSON_IsBool(urgent))) {
        return MusePushResult::BadParams;
    }
    const char* title_text = cJSON_IsString(title) ? title->valuestring : nullptr;
    const char* source_text = cJSON_IsString(source) ? source->valuestring : nullptr;
    // 纯文本回退：正文是「【分栏】+ "- " 条目」的形态时，同时存成一期简报，界面用看板显示；
    // 收件箱里仍保留原文（简报被清理后照常按纯文本阅读）。解析不出来就只是一条普通消息。
    uint32_t brief_id = 0;
    try {
        MuseBrief brief;
        if (std::strlen(text->valuestring) <= kMuseTextMaxBytes && MuseBriefFromText(title_text, text->valuestring, brief)) {
            brief.urgent = cJSON_IsTrue(urgent);
            brief_id = MuseBriefsAdd(std::move(brief));
        }
    } catch (const std::bad_alloc&) {
        brief_id = 0;  // 内存不足：退回普通消息
    }
    switch (MuseInboxAdd(title_text, source_text, text->valuestring, cJSON_IsTrue(urgent), id, brief_id)) {
        case MuseInboxAddResult::Ok:
            return MusePushResult::Ok;
        case MuseInboxAddResult::EmptyText:
            return MusePushResult::MissingText;
        case MuseInboxAddResult::TextTooLong:
            return MusePushResult::TextTooLong;
        case MuseInboxAddResult::NoMemory:
        default:
            return MusePushResult::NoMemory;
    }
}

bool MuseBriefPushFromJson(const char* params_json, std::string& error, MuseBriefPushInfo* info) try {
    MuseBrief brief;
    const char* json = params_json ? params_json : "{}";
    if (!MuseBriefFromJson(json, std::strlen(json), true, brief, error)) {
        return false;
    }
    MuseBriefPushInfo result;
    result.sections = static_cast<uint32_t>(brief.sections.size());
    result.items = static_cast<uint32_t>(brief.ItemCount());
    const bool urgent = brief.urgent;
    const std::string title = brief.title;
    const std::string issue = brief.issue;
    // 收件箱里的那条记录：正文是简报的纯文本形式，简报被清理（只留 12 期）后仍可阅读
    const std::string text = MuseBriefToText(brief, kMuseTextMaxBytes);
    result.brief_id = MuseBriefsAdd(std::move(brief));
    if (MuseInboxAdd(title.c_str(), issue.c_str(), text.c_str(), urgent, &result.id, result.brief_id) !=
        MuseInboxAddResult::Ok) {
        // 简报本身已入库（概览与待机页照常显示），只是历史里少一条记录
        ESP_LOGW(kTag, "operation=brief stage=inbox result=failed brief=%u", static_cast<unsigned>(result.brief_id));
    }
    if (info) {
        *info = result;
    }
    return true;
} catch (const std::bad_alloc&) {
    error = "out of memory";
    return false;
}

// ---- 命令 handler（会话任务里执行，必须很快返回） ----------------------------------

static void HandleInkPush(const char* params_json, muse_link_reply_t* reply, void*) {
    uint32_t id = 0;
    switch (MusePushFromJson(params_json, &id)) {
        case MusePushResult::Ok: {
            s_pushes.fetch_add(1);
            char payload[96];
            std::snprintf(payload, sizeof(payload), "{\"shown\":true,\"id\":%u,\"foreground\":%s,\"unread\":%u}",
                          static_cast<unsigned>(id), s_foreground.load() ? "true" : "false",
                          static_cast<unsigned>(MuseInboxUnreadCount()));
            muse_link_reply_ok(reply, payload);
            break;
        }
        case MusePushResult::MissingText:
            muse_link_reply_error(reply, "text is required");
            break;
        case MusePushResult::TextTooLong:
            muse_link_reply_error(reply, "text is too long (max 8192 bytes)");
            break;
        case MusePushResult::BadParams:
            muse_link_reply_error(reply, "params must be a JSON object with string fields");
            break;
        case MusePushResult::NoMemory:
        default:
            muse_link_reply_error(reply, "out of memory");
            break;
    }
}

static void HandleInkBrief(const char* params_json, muse_link_reply_t* reply, void*) {
    std::string error;
    MuseBriefPushInfo info;
    if (!MuseBriefPushFromJson(params_json, error, &info)) {
        muse_link_reply_error(reply, error.c_str());
        return;
    }
    s_pushes.fetch_add(1);
    char payload[160];
    std::snprintf(payload, sizeof(payload),
                  "{\"shown\":true,\"id\":%u,\"sections\":%u,\"items\":%u,\"foreground\":%s,\"unread\":%u}",
                  static_cast<unsigned>(info.brief_id), static_cast<unsigned>(info.sections),
                  static_cast<unsigned>(info.items), s_foreground.load() ? "true" : "false",
                  static_cast<unsigned>(MuseInboxUnreadCount()));
    muse_link_reply_ok(reply, payload);
}

// ink.set_location {city, latitude, longitude}：只改内存，落盘与取天气在天气的后台任务里做
static void HandleInkSetLocation(const char* params_json, muse_link_reply_t* reply, void*) {
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(params_json ? params_json : "{}"), cJSON_Delete);
    const cJSON* city = cJSON_GetObjectItemCaseSensitive(root.get(), "city");
    const cJSON* latitude = cJSON_GetObjectItemCaseSensitive(root.get(), "latitude");
    const cJSON* longitude = cJSON_GetObjectItemCaseSensitive(root.get(), "longitude");
    if (!cJSON_IsString(city) || !cJSON_IsNumber(latitude) || !cJSON_IsNumber(longitude)) {
        muse_link_reply_error(reply, "city (string), latitude and longitude (numbers) are required");
        return;
    }
    std::string name = city->valuestring;
    while (!name.empty() && name.back() == ' ') {
        name.pop_back();
    }
    while (!name.empty() && name.front() == ' ') {
        name.erase(0, 1);
    }
    if (!WeatherSetLocation(name.c_str(), latitude->valuedouble, longitude->valuedouble, WeatherSource::kMuse)) {
        muse_link_reply_error(reply,
                              "invalid location: city must be 1-24 characters without quotes, latitude -90..90, "
                              "longitude -180..180");
        return;
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> result(cJSON_CreateObject(), cJSON_Delete);
    std::unique_ptr<char, decltype(&cJSON_free)> payload(
        result && cJSON_AddBoolToObject(result.get(), "ok", true) &&
                cJSON_AddStringToObject(result.get(), "city", name.c_str())
            ? cJSON_PrintUnformatted(result.get())
            : nullptr,
        cJSON_free);
    muse_link_reply_ok(reply, payload ? payload.get() : "{\"ok\":true}");
}

static void HandleInkStatus(const char*, muse_link_reply_t* reply, void*) {
    int level = 0;
    bool charging = false;
    bool discharging = false;
    const bool battery_known = Board::GetInstance().GetBatteryLevel(level, charging, discharging);
    char battery[16] = "null";
    if (battery_known) {
        std::snprintf(battery, sizeof(battery), "%d", level);
    }
    char payload[192];
    std::snprintf(payload, sizeof(payload),
                  "{\"battery\":%s,\"charging\":%s,\"muse_page_foreground\":%s,\"unread\":%u,\"standby\":%s}", battery,
                  battery_known && charging ? "true" : "false", s_foreground.load() ? "true" : "false",
                  static_cast<unsigned>(MuseInboxUnreadCount()), PowerLifecycleIsStandby() ? "true" : "false");
    muse_link_reply_ok(reply, payload);
}

// 注册包（link.register）含全部命令的说明，上限 8KB：说明写精炼，细节放在 device.guide 里。
static const muse_link_command_t kCommands[] = {
    {
        "ink.brief",
        "Show a structured briefing on the e-ink screen: the latest one is also the desk brief on its "
        "standby screen (first item of each section as a headline). Use this, not ink.push, for every "
        "periodic digest. Limits: 8 sections, 12 items per section, 40 items, 24576 bytes. Returns "
        "{\"shown\":true,\"id\":N,\"sections\":N,\"items\":N,\"foreground\":bool,\"unread\":N}. Read "
        "device.guide first.",
        "{\"title\":{\"type\":\"string\",\"description\":\"Briefing name, at most 12 Chinese characters.\"},"
        "\"sections\":{\"type\":\"array\",\"description\":\"[{name, items:[{title, summary?, detail?, body?, "
        "sources?}]}]. title: at most 20 Chinese characters. summary: one clause, at most 24 Chinese "
        "characters. detail: 30-50 Chinese characters with the key fact, not repeating the title (max 60). "
        "body: full plain text. sources: short tags like [\\\"X\\\"]. Plain text only, no Markdown.\"}}",
        "{\"issue\":{\"type\":\"string\",\"description\":\"Issue or time label, e.g. 12-12 23:58.\"},"
        "\"note\":{\"type\":\"string\",\"description\":\"One closing line.\"},"
        "\"urgent\":{\"type\":\"boolean\",\"description\":\"Default false; use sparingly.\"}}",
        10000,
        HandleInkBrief,
        nullptr,
    },
    {
        "ink.push",
        "Show one plain-text message on the device's black-and-white e-ink screen and keep it in its Muse "
        "inbox. For ordinary notes and reminders; use ink.brief for digests. Returns {\"shown\":true,\"id\":N,"
        "\"foreground\":bool,\"unread\":N}. Read device.guide first for length and style limits.",
        "{\"text\":{\"type\":\"string\",\"description\":\"Message body in PLAIN TEXT (no Markdown). Paragraphs "
        "separated by a blank line. About 1500 Chinese characters at most; hard limit 8192 UTF-8 bytes.\"}}",
        "{\"title\":{\"type\":\"string\",\"description\":\"Headline, at most 20 Chinese characters.\"},"
        "\"source\":{\"type\":\"string\",\"description\":\"Short origin or column name, e.g. a briefing name.\"},"
        "\"urgent\":{\"type\":\"boolean\",\"description\":\"true = also show a banner when the user is in another "
        "app. Default false; use sparingly.\"}}",
        10000,
        HandleInkPush,
        nullptr,
    },
    {
        "ink.set_location",
        "Set the city whose weather the screen shows (Open-Meteo). Call when the user tells you where they "
        "are; look up the coordinates yourself. Do not use IP geolocation. Returns {\"ok\":true,\"city\":\"...\"}.",
        "{\"city\":{\"type\":\"string\",\"description\":\"City name as the user says it, at most 24 characters.\"},"
        "\"latitude\":{\"type\":\"number\",\"description\":\"-90 to 90.\"},"
        "\"longitude\":{\"type\":\"number\",\"description\":\"-180 to 180.\"}}",
        nullptr,
        5000,
        HandleInkSetLocation,
        nullptr,
    },
    {
        "ink.status",
        "Device status for deciding whether to push now. Returns {\"battery\":0-100 or null,\"charging\":bool,"
        "\"muse_page_foreground\":bool,\"unread\":N,\"standby\":bool}.",
        nullptr,
        nullptr,
        5000,
        HandleInkStatus,
        nullptr,
    },
};

// ---- 凭据回调（会话任务里执行，内部 RAM 栈，可以做 NVS） ----------------------------

static void CopyField(char* out, size_t capacity, const std::string& value) {
    const size_t n = value.size() < capacity - 1 ? value.size() : capacity - 1;
    std::memcpy(out, value.data(), n);
    out[n] = '\0';
}

static bool LinkLoad(muse_link_tokens_t* out, void*) {
    // muse_link_run() 开头会清掉停止标志：重启请求若恰好落在两次运行之间，在这里补上。
    if (s_restart.load()) {
        muse_link_stop();
    }
    s_loaded_generation = MuseStoreGeneration();
    MuseCredentials credentials;
    if (!MuseStoreLoad(credentials)) {
        return false;
    }
    CopyField(out->access_token, sizeof(out->access_token), credentials.access_token);
    CopyField(out->refresh_token, sizeof(out->refresh_token), credentials.refresh_token);
    CopyField(out->preferred_vm_id, sizeof(out->preferred_vm_id), credentials.preferred_vm_id);
    out->access_token_saved_at = credentials.access_token_saved_at;
    return true;
}

static bool LinkSave(const muse_link_tokens_t* tokens, void*) {
    return MuseStoreUpdateTokens(tokens->access_token, tokens->refresh_token, tokens->access_token_saved_at,
                                 s_loaded_generation);
}

static void LinkClear(void*) {
    MuseStoreClear(s_loaded_generation);
}

static void FetchIdentity();

static void LinkState(muse_link_state_t state, void*) {
    if (s_restart.load()) {
        muse_link_stop();
    }
    if (state == MUSE_LINK_STATE_REGISTERED && !s_identity_running.exchange(true)) {
        // 会话任务里不能发请求：交给网络作业任务（PSRAM 栈，不碰 NVS）
        if (!TaskExecutor::Schedule(FetchIdentity, TaskDomain::NetworkIo)) {
            s_identity_running.store(false);
        }
    }
}

// ---- 服务任务 ---------------------------------------------------------------------

// 网络从无到有（Wi-Fi 拿到 IP、蜂窝数据网卡拿到 IP）：会话正在退避等待时立即重连。
// 在系统事件任务里执行，只读写原子量。已注册或正在连接的会话不打断（kick 会放弃当前会话）。
static void OnGotIp(void*, esp_event_base_t, int32_t, void*) {
    if (muse_link_get_state() != MUSE_LINK_STATE_WAITING) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    const int64_t last = s_last_network_kick_us.load();
    // kick 会清掉退避（含 token 被拒后的下限）：限个频，免得网络反复通断时连着去撞服务器
    if (last != 0 && now - last < kNetworkKickMinIntervalUs) {
        return;
    }
    s_last_network_kick_us.store(now);
    ESP_LOGI(kTag, "operation=network_ready action=kick");
    muse_link_kick();
}

// 会话任务（内部 RAM 栈）里读一次开关
static void LoadPrefs() {
    Settings settings(kPrefsNamespace, false);
    const bool enabled = settings.GetBool(kKeepOnlineKey, true);
    if (!s_keep_online_touched.load()) {
        s_keep_online.store(enabled);
    }
    for (int i = 0; i < kPrefCount; ++i) {
        const int value = settings.GetInt(kIntPrefKeys[i], kIntPrefDefaults[i]);
        if (!s_int_pref_touched[i].load()) {
            s_int_pref[i].store(value);
        }
    }
    std::string name = settings.GetString(kNameKey, "");
    {
        std::lock_guard<std::mutex> lock(s_name_mutex);
        if (s_muse_name.empty()) {
            s_muse_name = std::move(name);
        }
    }
    ESP_LOGI(kTag, "operation=load_prefs keep_online=%d standby_brief=%d standby_orient=%d app_orient=%d carousel=%d",
             s_keep_online.load(), s_int_pref[kPrefStandbyBrief].load(), s_int_pref[kPrefStandbyOrient].load(),
             s_int_pref[kPrefAppOrient].load(), s_int_pref[kPrefCarousel].load());
}

// ---- Muse 的名字 ------------------------------------------------------------------

// 存储任务里把名字写进 NVS（空串 = 清除）
static void SaveMuseName() {
    std::string name;
    {
        std::lock_guard<std::mutex> lock(s_name_mutex);
        name = s_muse_name;
    }
    Settings settings(kPrefsNamespace, true);
    const bool ok = name.empty() ? settings.EraseKey(kNameKey) : settings.SetString(kNameKey, name);
    if (!ok || !settings.Commit()) {
        ESP_LOGW(kTag, "operation=save_name result=failed");
    }
}

// 网络作业任务里执行：GET /identity，取 result.name。失败不重试（下个会话再取），界面只显示「已连接」。
static void FetchIdentity() {
    struct Done {
        ~Done() { s_identity_running.store(false); }
    } done;
    muse_link_status_t link{};
    muse_link_get_status(&link);
    if (link.state != MUSE_LINK_STATE_REGISTERED || s_identity_session.load() == link.sessions) {
        return;
    }
    std::unique_ptr<char[]> resp(new (std::nothrow) char[kIdentityRespBytes]);
    if (!resp) {
        return;
    }
    int status = 0;
    size_t length = 0;
    int error = 0;
    // 状态回调可能早于会话可以发请求的那一刻：没连上就稍等再试两次
    for (int attempt = 0; attempt < 3; ++attempt) {
        error = MuseServiceRequest("GET", "/identity", nullptr, 15000, &status, resp.get(), kIdentityRespBytes, &length);
        if (error != static_cast<int>(MUSE_LINK_ERR_NOT_CONNECTED)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    if (error != 0 || status != 200) {
        ESP_LOGW(kTag, "operation=identity err=%d status=%d", error, status);
        return;
    }
    s_identity_session.store(link.sessions);
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_ParseWithLength(resp.get(), length), cJSON_Delete);
    const cJSON* result = cJSON_GetObjectItemCaseSensitive(root.get(), "result");
    const cJSON* name = cJSON_GetObjectItemCaseSensitive(cJSON_IsObject(result) ? result : root.get(), "name");
    if (!cJSON_IsString(name)) {
        ESP_LOGW(kTag, "operation=identity result=no_name bytes=%u", static_cast<unsigned>(length));
        return;
    }
    try {
        // 单行、去控制字符、限长（界面刊头只有一小格）
        std::string cleaned;
        for (const char* p = name->valuestring; *p; ++p) {
            const unsigned char c = static_cast<unsigned char>(*p);
            if (c >= 0x20 && c != 0x7f) {
                cleaned.push_back(static_cast<char>(c));
            }
        }
        if (cleaned.size() > 60) {
            cleaned.resize(MuseUtf8Prefix(cleaned, 60));
        }
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(s_name_mutex);
            changed = s_muse_name != cleaned;
            if (changed) {
                s_muse_name = cleaned;
            }
        }
        ESP_LOGI(kTag, "operation=identity result=ok name_bytes=%u changed=%d", static_cast<unsigned>(cleaned.size()),
                 changed);
        if (changed && !TaskExecutor::Schedule(SaveMuseName, TaskDomain::Storage)) {
            ESP_LOGW(kTag, "operation=save_name stage=schedule result=unavailable");
        }
    } catch (const std::bad_alloc&) {
        ESP_LOGE(kTag, "operation=identity result=no_memory");
    }
}

static void MuseTask(void*) {
    static std::string api_url, noise_host, node_id, sdk_token, firmware;
    firmware = esp_app_get_description()->version;
    LoadPrefs();
    for (;;) {
        s_restart.store(false);
        MuseStoreRefreshSdConfig();
        const MuseSdConfig sd = MuseStoreGetSdConfig();
        MuseCredentials credentials;
        const bool paired = MuseStoreLoad(credentials);
        node_id = paired ? credentials.node_id : MuseStoreDefaultNodeId();
        const bool dev = !sd.dev_api_url.empty() && !sd.dev_noise_host.empty();
        // 开发配置存在时优先于配对时保存的地址
        api_url = dev ? sd.dev_api_url : credentials.api_url;
        noise_host = dev ? sd.dev_noise_host : credentials.noise_host;
        sdk_token = sd.sdk_token;
        s_dev_override.store(dev);
        credentials = {};

        muse_link_config_t config = {};
        config.api_url = api_url.empty() ? nullptr : api_url.c_str();
        config.noise_host = noise_host.empty() ? nullptr : noise_host.c_str();
        config.node_id = node_id.c_str();
        config.display_name = kDisplayName;
        config.model_id = kModelId;
        config.model_name = kModelName;
        config.firmware_version = firmware.c_str();
        config.guide = kGuide;
        config.sdk_token = sdk_token.empty() ? nullptr : sdk_token.c_str();
        config.store = {LinkLoad, LinkSave, LinkClear, nullptr};
        config.commands = kCommands;
        config.command_count = sizeof(kCommands) / sizeof(kCommands[0]);
        config.on_state = LinkState;
        ESP_LOGI(kTag, "operation=run node=%s paired=%d dev_override=%d sdk_token=%d", node_id.c_str(), paired, dev,
                 !sdk_token.empty());
        const muse_link_err_t result = muse_link_run(&config);
        s_last_error.store(static_cast<int>(result));
        ESP_LOGI(kTag, "operation=run result=%d stack_free=%u", static_cast<int>(result),
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)));
        if (result != MUSE_LINK_OK) {
            // 配置不被接受（地址格式、注册包超限等）：等到有人改了配置再试
            s_config_error.store(true);
            while (!s_restart.load()) {
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            s_config_error.store(false);
        } else if (!s_restart.load()) {
            vTaskDelay(pdMS_TO_TICKS(1000));  // 不是我们要求的停止：稍后重跑
        }
    }
}

void MuseServiceStart() {
    if (s_started.exchange(true)) {
        return;
    }
    MuseInboxInit();
    MuseBriefsInit();
    TaskHandle_t handle = nullptr;
    if (FirmwareCreateTask(MuseTask, "muse_link", kTaskStackBytes, nullptr, tskIDLE_PRIORITY + 3, &handle,
                           tskNO_AFFINITY, 0) != pdPASS) {
        s_started.store(false);
        ESP_LOGE(kTag, "operation=start stage=create_task result=no_memory");
        return;
    }
    s_task.store(handle);
    // Wi-Fi 与蜂窝（UART 以太网卡）拿到 IP 的事件；注册失败只是少了「立即重连」，退避到点仍会重连
    const esp_err_t wifi = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, OnGotIp, nullptr, nullptr);
    const esp_err_t cell = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, OnGotIp, nullptr, nullptr);
    if (wifi != ESP_OK || cell != ESP_OK) {
        ESP_LOGW(kTag, "operation=start stage=ip_events wifi=0x%x cell=0x%x", static_cast<unsigned>(wifi),
                 static_cast<unsigned>(cell));
    }
}

void MuseServiceReload() {
    s_restart.store(true);
    muse_link_stop();
    muse_link_kick();  // 正在退避等待时立即醒来
}

const char* MuseLinkStateName(MuseLinkState state) {
    switch (state) {
        case MuseLinkState::NotStarted:
            return "not_started";
        case MuseLinkState::Unpaired:
            return "unpaired";
        case MuseLinkState::Connecting:
            return "connecting";
        case MuseLinkState::Connected:
            return "connected";
        case MuseLinkState::Waiting:
            return "waiting";
        case MuseLinkState::AuthFailed:
            return "auth_failed";
        case MuseLinkState::Removed:
            return "removed";
        case MuseLinkState::ConfigError:
            return "config_error";
    }
    return "?";
}

MuseServiceStatus MuseServiceGetStatus() {
    MuseServiceStatus status;
    muse_link_status_t link{};
    muse_link_get_status(&link);
    switch (link.state) {
        case MUSE_LINK_STATE_UNPAIRED:
            status.state = MuseLinkState::Unpaired;
            break;
        case MUSE_LINK_STATE_CONNECTING:
            status.state = MuseLinkState::Connecting;
            break;
        case MUSE_LINK_STATE_REGISTERED:
            status.state = MuseLinkState::Connected;
            break;
        case MUSE_LINK_STATE_WAITING: {
            status.state = MuseLinkState::Waiting;
            muse_link_disconnect_t last{};
            if (muse_link_get_disconnects(&last, 1) == 1 && last.reason == MUSE_LINK_DISC_UPGRADE_REFUSED &&
                last.http_status >= 500) {
                status.server_unavailable = true;
            }
            break;
        }
        case MUSE_LINK_STATE_AUTH_FAILED:
            status.state = MuseLinkState::AuthFailed;
            break;
        case MUSE_LINK_STATE_REMOVED:
            status.state = MuseLinkState::Removed;
            break;
        case MUSE_LINK_STATE_STOPPED:
        default:
            // 两次运行之间的短暂停顿按「连接中」显示，免得界面闪一下「未启动」
            status.state = !s_started.load() ? MuseLinkState::NotStarted
                           : s_config_error.load() ? MuseLinkState::ConfigError
                           : MuseStoreGetInfo().paired ? MuseLinkState::Connecting
                                                       : MuseLinkState::Unpaired;
            break;
    }
    status.dev_override = s_dev_override.load();
    status.sdk_token_present = !MuseStoreGetSdConfig().sdk_token.empty();
    status.retry_in_s = link.retry_in_s;
    status.registered_for_s = link.registered_for_s;
    status.sessions = link.sessions;
    status.invokes = link.invokes;
    status.pushes = s_pushes.load();
    status.last_run_error = s_last_error.load();
    std::memcpy(status.vm_name, link.vm_name, sizeof(status.vm_name));
    status.vm_name[sizeof(status.vm_name) - 1] = '\0';
    {
        std::lock_guard<std::mutex> lock(s_name_mutex);
        const size_t n = std::min(s_muse_name.size(), sizeof(status.muse_name) - 1);
        std::memcpy(status.muse_name, s_muse_name.data(), n);
        status.muse_name[n] = '\0';
    }
    if (TaskHandle_t task = s_task.load()) {
        status.stack_free_bytes = static_cast<uint32_t>(uxTaskGetStackHighWaterMark(task) * sizeof(StackType_t));
    }
    return status;
}

bool MuseUnpair() {
    return TaskExecutor::Schedule(
        [] {
            if (MuseStoreClear()) {
                {
                    std::lock_guard<std::mutex> lock(s_name_mutex);
                    s_muse_name.clear();
                }
                s_identity_session.store(UINT32_MAX);
                SaveMuseName();  // 已在存储任务里
                MuseServiceReload();
            }
        },
        TaskDomain::Storage);
}

#if CONFIG_MUSE_LINK_DEV_INSECURE
bool MuseDevInjectCredentials(const char* access_token, const char* refresh_token) try {
    if (!access_token || !refresh_token || !access_token[0] || !refresh_token[0]) {
        return false;
    }
    auto credentials = std::make_shared<MuseCredentials>();
    credentials->access_token = access_token;
    credentials->refresh_token = refresh_token;
    credentials->node_id = MuseStoreDefaultNodeId();
    ESP_LOGW(kTag, "operation=dev_inject_credentials (development build only)");
    return TaskExecutor::Schedule(
        [credentials] {
            if (MuseStoreSave(*credentials)) {
                MuseServiceReload();
            }
        },
        TaskDomain::Storage);
} catch (const std::bad_alloc&) {
    return false;
}
#endif

bool MuseKeepOnlineEnabled() {
    return s_keep_online.load();
}

void MuseSetKeepOnline(bool enabled) {
    s_keep_online_touched.store(true);
    s_keep_online.store(enabled);
    s_keep_online_pending.store(enabled ? 1 : 0);
    // NVS 只能在内部 RAM 栈的任务里写；连点几次时各次任务都取「最新待写值」，最后落盘的一定是最新的
    if (!TaskExecutor::Schedule(
            [] {
                const int value = s_keep_online_pending.exchange(-1);
                if (value < 0) {
                    return;
                }
                Settings settings(kPrefsNamespace, true);
                if (!settings.SetBool(kKeepOnlineKey, value != 0) || !settings.Commit()) {
                    ESP_LOGE(kTag, "operation=save_prefs result=failed");
                }
            },
            TaskDomain::Storage)) {
        ESP_LOGW(kTag, "operation=save_prefs stage=schedule result=unavailable");
    }
}

int MuseServiceRequest(const char* method, const char* path, const char* body, uint32_t timeout_ms, int* status_out,
                       char* resp, size_t resp_cap, size_t* resp_len) {
    muse_link_request_t request = {};
    request.method = method;
    request.path = path;
    request.body = body;
    request.body_len = body ? std::strlen(body) : 0;
    request.gadget_api = false;  // daemon 服务
    request.timeout_ms = timeout_ms;
    return static_cast<int>(muse_link_request(&request, status_out, resp, resp_cap, resp_len));
}

void MuseSetPageForeground(bool foreground) {
    s_foreground.store(foreground);
}

bool MuseIsPageForeground() {
    return s_foreground.load();
}

// ---- 整数偏好 ---------------------------------------------------------------------

static void SetIntPref(IntPref pref, int value) {
    s_int_pref_touched[pref].store(true);
    s_int_pref[pref].store(value);
    s_int_pref_pending[pref].store(value);
    // 与「保持在线」同样的做法：各次任务都取「最新待写值」，最后落盘的一定是最新的
    if (!TaskExecutor::Schedule(
            [] {
                Settings settings(kPrefsNamespace, true);
                bool wrote = false;
                for (int i = 0; i < kPrefCount; ++i) {
                    const int pending = s_int_pref_pending[i].exchange(kNoPending);
                    if (pending == kNoPending) {
                        continue;
                    }
                    wrote = true;
                    if (!settings.SetInt(kIntPrefKeys[i], pending)) {
                        ESP_LOGE(kTag, "operation=save_prefs key=%s result=failed", kIntPrefKeys[i]);
                    }
                }
                if (wrote && !settings.Commit()) {
                    ESP_LOGE(kTag, "operation=save_prefs result=commit_failed");
                }
            },
            TaskDomain::Storage)) {
        ESP_LOGW(kTag, "operation=save_prefs stage=schedule result=unavailable");
    }
}

int MuseStandbyBriefPref() {
    return s_int_pref[kPrefStandbyBrief].load();
}

void MuseSetStandbyBriefPref(bool enabled) {
    SetIntPref(kPrefStandbyBrief, enabled ? 1 : 0);
}

static bool OrientValid(int orient) {
    return orient >= kMuseBriefOrientAuto && orient <= kMuseBriefOrientLandRight;
}

int MuseStandbyOrientPref() {
    const int value = s_int_pref[kPrefStandbyOrient].load();
    return OrientValid(value) ? value : kMuseBriefOrientAuto;
}

void MuseSetStandbyOrientPref(int orient) {
    SetIntPref(kPrefStandbyOrient, OrientValid(orient) ? orient : kMuseBriefOrientAuto);
}

int MuseAppBriefOrientPref() {
    const int value = s_int_pref[kPrefAppOrient].load();
    return OrientValid(value) ? value : kMuseBriefOrientPortrait;
}

void MuseSetAppBriefOrientPref(int orient) {
    SetIntPref(kPrefAppOrient, OrientValid(orient) ? orient : kMuseBriefOrientPortrait);
}

static bool CarouselMinutesValid(int minutes) {
    for (const int option : kMuseCarouselOptions) {
        if (option == minutes) {
            return true;
        }
    }
    return false;
}

int MuseCarouselMinutes() {
    const int value = s_int_pref[kPrefCarousel].load();
    return CarouselMinutesValid(value) ? value : kMuseCarouselDefaultMinutes;
}

void MuseSetCarouselMinutes(int minutes) {
    SetIntPref(kPrefCarousel, CarouselMinutesValid(minutes) ? minutes : kMuseCarouselDefaultMinutes);
}

int MuseBriefLastOrient() {
    return s_brief_last_orient.load();
}

void MuseSetBriefLastOrient(int orient) {
    s_brief_last_orient.store(orient);
}

// ---- 前台拉网 ---------------------------------------------------------------------

void MuseServiceEnsureNetwork() {
    if (!s_started.load() || PowerLifecycleIsStandby()) {
        return;
    }
    const muse_link_state_t state = muse_link_get_state();
    if (state != MUSE_LINK_STATE_WAITING && state != MUSE_LINK_STATE_CONNECTING) {
        return;
    }
    auto& board = Board::GetInstance();
    // 网络已就绪、正在配网、或用户关掉了网络开关：都不该由这里去拉
    if (board.IsNetworkReady() || board.IsWifiConfigMode() || board.GetNetworkErrorText(nullptr) != nullptr) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    const int64_t last = s_last_ensure_us.load();
    if ((last != 0 && now - last < kEnsureNetworkIntervalUs) || s_ensure_running.exchange(true)) {
        return;
    }
    s_last_ensure_us.store(now);
    if (!TaskExecutor::Schedule(
            [] {
                const int64_t started = esp_timer_get_time();
                auto& board = Board::GetInstance();
                const NetworkStatus before = board.GetNetworkStatus();
                // 与百问等网同一个入口：蜂窝在模组没起来或上次初始化失败时会重新拉起模组，
                // Wi-Fi 会把射频拉起并等连接。
                const bool ready = board.EnsureNetworkReady(kEnsureNetworkTimeoutMs);
                // 蜂窝还有一种卡死：策略恢复网络时模组电源还没就绪，恢复被跳过而「策略暂停」标记留着，
                // 此后上面的入口一律直接返回 false。页面持有联网需求、策略也没有待执行的动作时，
                // 走一遍策略自己用的恢复入口（会清掉该标记；网络已就绪或恢复任务在跑时它是空操作）。
                bool resumed = false;
                if (!ready && before.kind == NetworkKind::Cellular && !PowerLifecycleIsStandby() &&
                    PowerPolicy::GetInstance().HasForegroundNetworkWork() &&
                    !PowerPolicy::GetInstance().HasPendingHardwareWork()) {
                    PowerLifecycleResumeCellular();
                    resumed = true;
                }
                ESP_LOGI(kTag, "operation=ensure_network kind=%d phase_before=%d ready=%d resume_cellular=%d ms=%d link=%s",
                         static_cast<int>(before.kind), static_cast<int>(before.phase), ready, resumed,
                         static_cast<int>((esp_timer_get_time() - started) / 1000),
                         muse_link_state_name(muse_link_get_state()));
                s_last_ensure_us.store(esp_timer_get_time());
                s_ensure_running.store(false);
            },
            TaskDomain::Network)) {
        s_ensure_running.store(false);
    }
}
