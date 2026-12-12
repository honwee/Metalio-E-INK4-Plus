#include "business/muse/muse_service.h"

#include <atomic>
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
#include "boards/common/board/board.h"
#include "business/muse/muse_inbox.h"
#include "business/muse/muse_store.h"
#include "infra/storage/settings.h"
#include "infra/tasks/task_create.h"
#include "muse_link.h"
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
    "A pocket e-ink reader that usually sits on the user's desk. Screen: 4.7-inch black-and-white "
    "e-paper, portrait, about 680x1212 px. It refreshes slowly, keeps showing the last page without "
    "power, and has no color, no animation and no images in pushed messages. The user reads it at a "
    "glance, like a paper note.\n"
    "\n"
    "## Commands\n"
    "- `ink.push`: put one message on the device. It goes into the device's Muse inbox (latest 30 kept) "
    "and is shown full-screen while the Muse page is open; otherwise it is counted as unread. Good for "
    "briefings, intelligence digests, daily summaries and reminders worth keeping on a desk display "
    "(简报、情报摘要、每日总结、提醒).\n"
    "- `ink.status`: battery, whether the Muse page is in the foreground, unread count. Call it when you "
    "need to know whether a push will be seen right now.\n"
    "\n"
    "## Writing for this screen\n"
    "- `text` is PLAIN TEXT. Do not use Markdown: no #, *, **, backticks, tables, links or HTML. They are "
    "shown literally. Use short paragraphs separated by a blank line; for lists start lines with "
    "\"1. \" or \"- \".\n"
    "- Keep the body within about 1500 Chinese characters (正文建议不超过约 1500 个汉字). The hard limit is "
    "8192 UTF-8 bytes; longer text is rejected. One screen holds roughly 400 Chinese characters and the "
    "user pages with keys, so put the conclusion first.\n"
    "- `title`: at most 20 Chinese characters (标题不超过 20 个汉字, about 40 Latin letters). Specific, no "
    "decoration.\n"
    "- `source`: a short column or origin name, for example \"晨间简报\" or \"AI 行业情报\".\n"
    "- Emoji and rare symbols may not render (the font covers CJK and Latin). Avoid them.\n"
    "- Write in the user's language, usually Simplified Chinese.\n"
    "\n"
    "## Etiquette\n"
    "- Do not push often (不要频繁推送). E-ink refresh is slow and the device may be asleep. About once an "
    "hour at most for scheduled digests; merge small updates into one push.\n"
    "- `urgent: true` shows a banner even when the user is in another app. Use it only for things that "
    "cannot wait. The default is false.\n"
    "- A push is not a chat reply: the user cannot answer on this link.\n"
    "- When the device is asleep or off the network it is offline and the call fails or times out. Do not "
    "retry in a tight loop; try again at the next scheduled time.\n"
    "\n"
    "## Results\n"
    "- `ink.push` returns {\"shown\":true,\"id\":N,\"foreground\":bool,\"unread\":N} once the message is "
    "stored. `foreground` tells whether the Muse page was open at that moment.\n"
    "- Errors: \"text is required\", \"text is too long (max 8192 bytes)\", \"params must be a JSON object "
    "with string fields\", \"out of memory\".\n";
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
    switch (MuseInboxAdd(cJSON_IsString(title) ? title->valuestring : nullptr,
                         cJSON_IsString(source) ? source->valuestring : nullptr, text->valuestring,
                         cJSON_IsTrue(urgent), id)) {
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

static const muse_link_command_t kCommands[] = {
    {
        "ink.push",
        "Show one plain-text message on the device's black-and-white e-ink screen and keep it in its Muse "
        "inbox. Best for briefings and digests. Returns {\"shown\":true,\"id\":N,\"foreground\":bool,"
        "\"unread\":N}. Read device.guide first for length and style limits.",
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

static void LinkState(muse_link_state_t, void*) {
    if (s_restart.load()) {
        muse_link_stop();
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
    ESP_LOGI(kTag, "operation=load_prefs keep_online=%d", s_keep_online.load());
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
        case MUSE_LINK_STATE_WAITING:
            status.state = MuseLinkState::Waiting;
            break;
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
    if (TaskHandle_t task = s_task.load()) {
        status.stack_free_bytes = static_cast<uint32_t>(uxTaskGetStackHighWaterMark(task) * sizeof(StackType_t));
    }
    return status;
}

bool MuseUnpair() {
    return TaskExecutor::Schedule(
        [] {
            if (MuseStoreClear()) {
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
