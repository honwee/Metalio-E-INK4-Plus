#include "ui/common/runtime/dev_bridge.h"

#include "sdkconfig.h"

#if CONFIG_METALIO_DEV_BRIDGE && CONFIG_DISPLAY_BACKEND_EPDIY

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>
#include <cJSON.h>
#include <driver/usb_serial_jtag.h>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <mbedtls/base64.h>
#include <freertos/FreeRTOS.h>
#include "lvgl.h"
#include "boards/common/input/input.h"
#include "boards/common/sensor/sc7a20h/accelerometer.h"
#include "boards/common/storage/sd_access.h"
#include "business/diagnostics/panel_vcom.h"
#include "business/muse/muse_briefs.h"
#include "business/muse/muse_chat.h"
#include "business/muse/muse_inbox.h"
#include "business/muse/muse_pairing.h"
#include "business/muse/muse_service.h"
#include "business/muse/muse_store.h"
#include "business/network/hotspot_service.h"
#include "business/weather/weather_cache.h"
#include "muse_link.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/font/muse_fonts.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/widgets/weather_scene.h"
#include "ui/common/widgets/muse_desk.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/dev_bridge_minutes.h"
#include "ui/common/runtime/dev_bridge_sms.h"
#include "ui/common/runtime/dev_bridge_esim.h"
#include "ui/common/runtime/dev_bridge_remote.h"
#include "ui/common/runtime/dev_bridge_vowifi.h"

static const char* TAG = "DevBridge";

// 合成触摸：按下到 until_us，随后上报一次抬起。
static std::atomic<int64_t> s_touch_until_us{0};
static std::atomic<int> s_touch_x{0};
static std::atomic<int> s_touch_y{0};
static std::atomic<bool> s_awake{false};

// 处理函数只在串口读取任务（PSRAM 栈）里串行执行：暂存区放静态区，不占该任务的小栈；
// 这里不能直接碰 NVS / Flash，要落盘的操作都转交业务层的后台任务。
static char s_line[3200];  // muse_status 带上断线记录后约 2KB
static char s_json[900];
static uint8_t s_stage[720];
static constexpr size_t kPushMaxBytes = 16 * 1024;  // 分块注入推送时的累积上限（超过正文上限，便于测拒绝路径）
static constexpr size_t kBriefMaxBytes = 32 * 1024; // 分块注入简报时的累积上限（超过 24KB 的整包上限，便于测拒绝路径）

static void WriteRaw(const char* data, size_t length) {
    // 与标准日志共用输出锁，保证一行不被日志打断。
    flockfile(stdout);
    usb_serial_jtag_write_bytes(data, length, pdMS_TO_TICKS(3000));
    funlockfile(stdout);
}

static void WriteLine(const char* text) {
    const int n = snprintf(s_line, sizeof(s_line), "\r\n%s\r\n", text);
    if (n > 0 && static_cast<size_t>(n) < sizeof(s_line)) {
        WriteRaw(s_line, static_cast<size_t>(n));
        usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(1000));
    }
}

static void Reply(const char* json) {
    const int n = snprintf(s_line, sizeof(s_line), "\r\n@DEV %s\r\n", json);
    if (n > 0 && static_cast<size_t>(n) < sizeof(s_line)) {
        WriteRaw(s_line, static_cast<size_t>(n));
        usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(1000));
    }
}

static void ReplyStatus(const char* cmd, bool ok, const char* detail = "") {
    const char* screen = VkKey_ActiveScreen();
    snprintf(s_json, sizeof(s_json), "{\"cmd\":\"%s\",\"ok\":%s,\"screen\":\"%s\",\"detail\":\"%s\"}", cmd,
             ok ? "true" : "false", screen ? screen : "", detail);
    Reply(s_json);
}

// 串口上传：seq 从 0 起逐块追加写入 SD 文件
static bool PutChunk(const char* path, int seq, const char* b64) {
    static uint8_t chunk[1024];
    size_t length = 0;
    if (mbedtls_base64_decode(chunk, sizeof(chunk), &length, reinterpret_cast<const unsigned char*>(b64),
                              strlen(b64)) != 0) {
        return false;
    }
    SdAccessTransaction access;
    if (!access) {
        return false;
    }
    FILE* file = fopen(path, seq == 0 ? "wb" : "ab");
    if (!file) {
        return false;
    }
    const bool ok = fwrite(chunk, 1, length, file) == length;
    return fclose(file) == 0 && ok;
}

static void FlushStage(size_t length) {
    static const char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t out = 0;
    memcpy(s_line, "@DEVS ", 6);
    out = 6;
    for (size_t i = 0; i < length; i += 3) {
        const uint32_t a = s_stage[i];
        const uint32_t b = i + 1 < length ? s_stage[i + 1] : 0;
        const uint32_t c = i + 2 < length ? s_stage[i + 2] : 0;
        const uint32_t v = (a << 16) | (b << 8) | c;
        s_line[out++] = kTable[(v >> 18) & 63];
        s_line[out++] = kTable[(v >> 12) & 63];
        s_line[out++] = i + 1 < length ? kTable[(v >> 6) & 63] : '=';
        s_line[out++] = i + 2 < length ? kTable[v & 63] : '=';
    }
    s_line[out++] = '\r';
    s_line[out++] = '\n';
    WriteRaw(s_line, out);
}

// 读回当前显示帧：面板原生 4bpp，按 (重复次数, 字节值) 做行程压缩后 base64 分行输出。
static void Screenshot() {
    int width = 0, height = 0;
    const size_t bytes = EpdDebugCopyDisplayed(nullptr, 0, &width, &height);
    auto* frame = bytes ? static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
    if (!frame || EpdDebugCopyDisplayed(frame, bytes, &width, &height) != bytes) {
        heap_caps_free(frame);
        ReplyStatus("shot", false, "no_frame");
        return;
    }
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"shot\",\"ok\":true,\"w\":%d,\"h\":%d,\"bpp\":4,\"bytes\":%u,\"ui_w\":%d,\"ui_h\":%d,"
             "\"enc\":\"rle-b64\"}",
             width, height, static_cast<unsigned>(bytes), static_cast<int>(LV_HOR_RES), static_cast<int>(LV_VER_RES));
    Reply(s_json);
    size_t staged = 0, pairs = 0;
    uint32_t sum = 0;
    for (size_t i = 0; i < bytes;) {
        const uint8_t value = frame[i];
        size_t run = 1;
        while (i + run < bytes && run < 255 && frame[i + run] == value) {
            ++run;
        }
        s_stage[staged++] = static_cast<uint8_t>(run);
        s_stage[staged++] = value;
        sum = sum * 31 + static_cast<uint32_t>(run) * 257 + value;
        ++pairs;
        i += run;
        if (staged == sizeof(s_stage)) {
            FlushStage(staged);
            staged = 0;
        }
    }
    if (staged) {
        FlushStage(staged);
    }
    heap_caps_free(frame);
    snprintf(s_json, sizeof(s_json), "{\"cmd\":\"shot_end\",\"ok\":true,\"pairs\":%u,\"sum\":%u}",
             static_cast<unsigned>(pairs), static_cast<unsigned>(sum));
    Reply(s_json);
}

static bool SideKey(const char* key, const char* act) {
    InputKey id;
    if (!strcmp(key, "boot")) {
        id = InputKeyBoot;
    } else if (!strcmp(key, "power")) {
        id = InputKeyPower;
    } else if (!strcmp(key, "volup")) {
        id = InputKeyVolumeUp;
    } else if (!strcmp(key, "voldown")) {
        id = InputKeyVolumeDown;
    } else {
        return false;
    }
    if (!strcmp(act, "click")) {
        return InputPostEvent(id, InputPressDown) && InputPostEvent(id, InputPressUp) && InputPostEvent(id, InputClick);
    }
    if (!strcmp(act, "long")) {
        return InputPostEvent(id, InputPressDown) && InputPostEvent(id, InputLongPress) && InputPostEvent(id, InputPressUp);
    }
    if (!strcmp(act, "down")) {
        return InputPostEvent(id, InputPressDown);
    }
    if (!strcmp(act, "hold")) {
        return InputPostEvent(id, InputLongPress);
    }
    if (!strcmp(act, "up")) {
        return InputPostEvent(id, InputPressUp);
    }
    return false;
}

static bool CoverKey(const char* key, const char* act) {
    // VkKey_PostTouch 保存指针，必须传静态字符串。
    const char* name = !strcmp(key, "home") ? "vk_home" : !strcmp(key, "prev") ? "vk_prev" : !strcmp(key, "next") ? "vk_next" : nullptr;
    if (!name) {
        return false;
    }
    if (!strcmp(act, "click")) {
        VkKey_PostTouch(VkTouchPhase::kDown, name);
        VkKey_PostTouch(VkTouchPhase::kUp, name);
        return true;
    }
    if (!strcmp(act, "long")) {
        VkKey_PostTouch(VkTouchPhase::kDown, name);
        VkKey_PostTouch(VkTouchPhase::kLong, name);
        VkKey_PostTouch(VkTouchPhase::kUp, name);
        return true;
    }
    return false;
}

// ---- Muse ---------------------------------------------------------------------------

static void ReplyJson(cJSON* obj);

// muse_status 附带最近的断线记录（新 → 旧）：原因、关闭码、底层错误码、注册后多久断的、当时在发多大的请求
static void AddDisconnects(cJSON* obj) {
    static muse_link_disconnect_t disc[MUSE_LINK_DISCONNECT_LOG];  // 约 1KB：不放调试通道任务的栈上
    const size_t n = muse_link_get_disconnects(disc, MUSE_LINK_DISCONNECT_LOG);
    cJSON* list = cJSON_AddArrayToObject(obj, "disconnects");
    for (size_t i = 0; list && i < n; ++i) {
        const muse_link_disconnect_t& d = disc[i];
        cJSON* item = cJSON_CreateObject();
        if (!item) {
            break;
        }
        cJSON_AddNumberToObject(item, "at_s", d.at_s);
        if (d.unix_time) {
            cJSON_AddNumberToObject(item, "unix", static_cast<double>(d.unix_time));
        }
        cJSON_AddStringToObject(item, "why", muse_link_disc_reason_name(d.reason));
        if (d.close_code) {
            cJSON_AddNumberToObject(item, "close", d.close_code);
        }
        if (d.close_reason[0]) {
            cJSON_AddStringToObject(item, "close_text", d.close_reason);
        }
        if (d.http_status) {
            cJSON_AddNumberToObject(item, "http", d.http_status);
        }
        if (d.io_error || d.sys_errno) {
            cJSON_AddNumberToObject(item, "rc", d.io_error);
            cJSON_AddNumberToObject(item, "errno", d.sys_errno);
        }
        cJSON_AddNumberToObject(item, "reg_ms", d.registered_ms);
        cJSON_AddNumberToObject(item, "sending", d.sending_bytes);
        cJSON_AddNumberToObject(item, "last_req", d.last_req_bytes);
        cJSON_AddNumberToObject(item, "last_req_ago_ms", d.last_req_ago_ms);
        cJSON_AddStringToObject(item, "last_path", d.last_path);
        cJSON_AddNumberToObject(item, "max_tx", d.max_tx_frame);
        if (d.repeats > 1) {
            cJSON_AddNumberToObject(item, "repeats", d.repeats);
        }
        cJSON_AddItemToArray(list, item);
    }
}

static void ReplyMuseStatus(const char* cmd, bool ok, const char* detail) {
    const MuseServiceStatus link = MuseServiceGetStatus();
    const MusePairSnapshot pair = MusePairGetSnapshot();
    const MuseStoreInfo store = MuseStoreGetInfo();
    const MuseSdConfig sd = MuseStoreGetSdConfig();
    // vm_name 来自服务器，这里只放可打印 ASCII，免得破坏这一行 JSON
    char vm[sizeof(link.vm_name)];
    size_t n = 0;
    for (const char* p = link.vm_name; *p && n + 1 < sizeof(vm); ++p) {
        vm[n++] = (*p >= 0x20 && *p < 0x7f && *p != '"' && *p != '\\') ? *p : '?';
    }
    vm[n] = '\0';
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"%s\",\"ok\":%s,\"detail\":\"%s\",\"link\":\"%s\",\"paired\":%s,\"node_id\":\"%s\",\"vm\":\"%s\","
             "\"retry_in_s\":%u,\"registered_for_s\":%u,\"sessions\":%u,\"invokes\":%u,\"pushes\":%u,\"run_error\":%d,"
             "\"dev_override\":%s,\"sdk_token\":%s,\"sd_read_ok\":%s,\"link_stack_free\":%u,"
             "\"pair\":\"%s\",\"pair_error\":\"%s\",\"pair_running\":%s,\"pair_name\":\"%s\",\"pair_stack_free\":%u,"
             "\"unread\":%u,\"inbox\":%u,\"briefs\":%u,\"name_bytes\":%u,\"foreground\":%s,\"cred_bytes\":%u,"
             "\"nvs_free_entries\":%u,\"bench\":%s}",
             cmd, ok ? "true" : "false", detail, MuseLinkStateName(link.state), store.paired ? "true" : "false",
             store.paired ? store.node_id : MuseStoreDefaultNodeId().c_str(), vm, static_cast<unsigned>(link.retry_in_s),
             static_cast<unsigned>(link.registered_for_s), static_cast<unsigned>(link.sessions),
             static_cast<unsigned>(link.invokes), static_cast<unsigned>(link.pushes), link.last_run_error,
             link.dev_override ? "true" : "false", sd.sdk_token.empty() ? "false" : "true",
             sd.read_ok ? "true" : "false", static_cast<unsigned>(link.stack_free_bytes), MusePairPhaseName(pair.phase),
             MusePairErrorName(pair.error), pair.running ? "true" : "false", pair.device_name,
             static_cast<unsigned>(pair.stack_free_bytes), static_cast<unsigned>(MuseInboxUnreadCount()),
             static_cast<unsigned>(MuseInboxGet()->size()), static_cast<unsigned>(MuseBriefsGet()->size()),
             static_cast<unsigned>(strlen(link.muse_name)), MuseIsPageForeground() ? "true" : "false",
             static_cast<unsigned>(store.blob_bytes), static_cast<unsigned>(store.nvs_free_entries),
#if CONFIG_MUSE_PAIR_BENCH
             "true"
#else
             "false"
#endif
    );
    if (strcmp(cmd, "muse_status") == 0) {
        cJSON* obj = cJSON_Parse(s_json);
        if (obj) {
            AddDisconnects(obj);
            ReplyJson(obj);
            return;
        }
    }
    Reply(s_json);
}

static bool SimulatedPress() {
#if CONFIG_MUSE_PAIR_BENCH
    return MusePairSimulatedPress();
#else
    return false;
#endif
}

// {"cmd":"muse_push","text":"…","title":"…","source":"…","urgent":true}
// 正文较长时分多行发：前面的行带 "more":true 只累积 text，最后一行不带 more 才真正注入。
static void HandleMusePush(const cJSON* root) try {
    static std::string pending;
    const cJSON* text = cJSON_GetObjectItemCaseSensitive(root, "text");
    if (cJSON_IsString(text)) {
        if (pending.size() + strlen(text->valuestring) > kPushMaxBytes) {
            pending.clear();
            ReplyStatus("muse_push", false, "too_long");
            return;
        }
        pending.append(text->valuestring);
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "more"))) {
        snprintf(s_json, sizeof(s_json), "{\"cmd\":\"muse_push\",\"ok\":true,\"detail\":\"more\",\"bytes\":%u}",
                 static_cast<unsigned>(pending.size()));
        Reply(s_json);
        return;
    }
    // 组成与 ink.push 相同的参数对象，走同一条业务路径
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> params(cJSON_CreateObject(), cJSON_Delete);
    const cJSON* title = cJSON_GetObjectItemCaseSensitive(root, "title");
    const cJSON* source = cJSON_GetObjectItemCaseSensitive(root, "source");
    bool built = params && (pending.empty() || cJSON_AddStringToObject(params.get(), "text", pending.c_str()));
    pending.clear();
    built = built && (!cJSON_IsString(title) || cJSON_AddStringToObject(params.get(), "title", title->valuestring)) &&
            (!cJSON_IsString(source) || cJSON_AddStringToObject(params.get(), "source", source->valuestring)) &&
            cJSON_AddBoolToObject(params.get(), "urgent", cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "urgent")));
    std::unique_ptr<char, decltype(&cJSON_free)> encoded(built ? cJSON_PrintUnformatted(params.get()) : nullptr,
                                                         cJSON_free);
    if (!encoded) {
        ReplyStatus("muse_push", false, "no_memory");
        return;
    }
    uint32_t id = 0;
    const MusePushResult result = MusePushFromJson(encoded.get(), &id);
    static const char* const kNames[] = {"ok", "missing_text", "text_too_long", "bad_params", "no_memory"};
    snprintf(s_json, sizeof(s_json), "{\"cmd\":\"muse_push\",\"ok\":%s,\"detail\":\"%s\",\"id\":%u,\"unread\":%u}",
             result == MusePushResult::Ok ? "true" : "false", kNames[static_cast<int>(result)], static_cast<unsigned>(id),
             static_cast<unsigned>(MuseInboxUnreadCount()));
    Reply(s_json);
} catch (const std::bad_alloc&) {
    ReplyStatus("muse_push", false, "no_memory");
}

// {"cmd":"muse_brief","json":"…"}：json 是 ink.brief 参数对象的 JSON 文本（作为字符串传）。
// 和 muse_push 一样分多行发：前面的行带 "more":true 只累积，最后一行不带 more 才真正注入，
// 走与 ink.brief 相同的业务路径（同样的校验与上限）。
static void HandleMuseBrief(const cJSON* root) try {
    static std::string pending;
    const cJSON* json = cJSON_GetObjectItemCaseSensitive(root, "json");
    if (cJSON_IsString(json)) {
        if (pending.size() + strlen(json->valuestring) > kBriefMaxBytes) {
            pending.clear();
            ReplyStatus("muse_brief", false, "too_long");
            return;
        }
        pending.append(json->valuestring);
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "more"))) {
        snprintf(s_json, sizeof(s_json), "{\"cmd\":\"muse_brief\",\"ok\":true,\"detail\":\"more\",\"bytes\":%u}",
                 static_cast<unsigned>(pending.size()));
        Reply(s_json);
        return;
    }
    std::string error;
    MuseBriefPushInfo info;
    const size_t bytes = pending.size();
    const bool ok = MuseBriefPushFromJson(pending.c_str(), error, &info);
    pending.clear();
    // 错误原因是给 Muse 看的英文句子：去掉会破坏这一行 JSON 的字符后原样回显
    for (char& c : error) {
        if (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20) {
            c = '\'';
        }
    }
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"muse_brief\",\"ok\":%s,\"detail\":\"%.200s\",\"bytes\":%u,\"id\":%u,\"brief\":%u,"
             "\"sections\":%u,\"items\":%u,\"unread\":%u,\"briefs\":%u}",
             ok ? "true" : "false", ok ? "ok" : error.c_str(), static_cast<unsigned>(bytes),
             static_cast<unsigned>(info.id), static_cast<unsigned>(info.brief_id), static_cast<unsigned>(info.sections),
             static_cast<unsigned>(info.items), static_cast<unsigned>(MuseInboxUnreadCount()),
             static_cast<unsigned>(MuseBriefsGet()->size()));
    Reply(s_json);
} catch (const std::bad_alloc&) {
    ReplyStatus("muse_brief", false, "no_memory");
}

// {"cmd":"muse_pref","standby_brief":0|1,"orient":-1..2,"app_orient":-1..2,"carousel":N}：查看或修改
// 「待机显示简报」「待机方向」（orient，沿用旧字段名）「应用内简报方向」（app_orient）「待机轮播」。
// 只改内存并把落盘交给存储任务（这里是 PSRAM 栈，不能碰 NVS）。
static void HandleMusePref(const cJSON* root) {
    const cJSON* standby = cJSON_GetObjectItemCaseSensitive(root, "standby_brief");
    const cJSON* orient = cJSON_GetObjectItemCaseSensitive(root, "orient");
    const cJSON* carousel = cJSON_GetObjectItemCaseSensitive(root, "carousel");
    if (cJSON_IsNumber(carousel)) {
        MuseSetCarouselMinutes(carousel->valueint);
    }
    if (cJSON_IsNumber(standby)) {
        MuseSetStandbyBriefPref(standby->valueint != 0);
    }
    if (cJSON_IsNumber(orient)) {
        MuseSetStandbyOrientPref(orient->valueint);
    }
    const cJSON* app_orient = cJSON_GetObjectItemCaseSensitive(root, "app_orient");
    if (cJSON_IsNumber(app_orient)) {
        MuseSetAppBriefOrientPref(app_orient->valueint);
    }
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"muse_pref\",\"ok\":true,\"standby_brief\":%d,\"orient\":%d,\"app_orient\":%d,"
             "\"last_orient\":%d,\"keep_online\":%s,\"carousel\":%d}",
             MuseStandbyBriefPref(), MuseStandbyOrientPref(), MuseAppBriefOrientPref(), MuseBriefLastOrient(),
             MuseKeepOnlineEnabled() ? "true" : "false", MuseCarouselMinutes());
    Reply(s_json);
}

// {"cmd":"muse_standby_preview","page":0,"orient":-1|0|1|2} 或 {"cmd":"muse_standby_preview","off":true}
// 不进待机，把待机桌搭简报的某一页画到屏上（与待机同一套版式与预渲染压缩），方便截屏比对原型。
// 在 LVGL 线程里构建并上屏，这里等它做完再回复（最多 20 秒）。点屏幕或 off 关闭。
static std::atomic<uint32_t> s_preview_seq{0};
static std::atomic<uint32_t> s_preview_done{0};
static StandbyPresentation::MusePreviewInfo s_preview_info;  // 由 LVGL 线程写，s_preview_done 发布
static int s_preview_page = 0;
static int s_preview_orient = -1;
static bool s_preview_off = false;

static void HandleMuseStandbyPreview(const cJSON* root) {
    const cJSON* page = cJSON_GetObjectItemCaseSensitive(root, "page");
    const cJSON* orient = cJSON_GetObjectItemCaseSensitive(root, "orient");
    s_preview_page = cJSON_IsNumber(page) ? page->valueint : 0;
    s_preview_orient = cJSON_IsNumber(orient) ? orient->valueint : -1;
    s_preview_off = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "off"));
    const uint32_t seq = s_preview_seq.fetch_add(1) + 1;
    const bool queued = ScreenLvAsync(
        [](void* arg) {
            const uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
            if (s_preview_off) {
                StandbyPresentation::MusePreviewClose();
                s_preview_info = {};
                s_preview_info.ok = true;
            } else {
                s_preview_info = StandbyPresentation::MusePreview(s_preview_page, s_preview_orient);
            }
            s_preview_done.store(id);
        },
        reinterpret_cast<void*>(static_cast<uintptr_t>(seq)));
    if (!queued) {
        ReplyStatus("muse_standby_preview", false, "queue_full");
        return;
    }
    const int64_t until = esp_timer_get_time() + 20000000;
    while (s_preview_done.load() != seq && esp_timer_get_time() < until) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_preview_done.load() != seq) {
        ReplyStatus("muse_standby_preview", false, "timeout");
        return;
    }
    const StandbyPresentation::MusePreviewInfo info = s_preview_info;
    const MuseFontsStatus fonts = MuseFontsGetStatus();
    const MuseDeskPrepareStatus prepare = MuseDeskGetPrepareStatus();
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"muse_standby_preview\",\"ok\":%s,\"off\":%s,\"page\":%d,\"pages\":%d,\"orient\":%d,"
             "\"ttf\":%s,\"frame_bytes\":%u,\"roundtrip\":%s,\"render_ms\":%u,\"fonts_opened\":%u,"
             "\"bold_missing\":%s,\"serif_missing\":%s,\"regular_missing\":%s,\"prewarm_brief\":%u,"
             "\"prewarm_glyphs\":%u,\"prewarm_ok\":%s,\"prewarm_ms\":%u,\"psram_free\":%u}",
             info.ok ? "true" : "false", s_preview_off ? "true" : "false", info.page, info.pages, info.orient,
             info.ttf ? "true" : "false", info.frame_bytes, info.roundtrip ? "true" : "false", info.render_ms,
             fonts.opened, fonts.bold_missing ? "true" : "false", fonts.serif_missing ? "true" : "false",
             fonts.regular_missing ? "true" : "false", static_cast<unsigned>(prepare.brief), prepare.glyphs,
             prepare.ok ? "true" : "false", prepare.ms,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    Reply(s_json);
}

// {"cmd":"standby_orient_sim","orient":0|1|2|3}
// 在 muse_standby_preview 打开的预览里模拟重力方向变成 orient（0 竖 / 1 横 / 2 横反 / 3 倒置竖）：
// 目标方向族已有这一页的位图时走待机转向的同一条路径（解压、同族反向时整体旋转 180°、上墨）。
static std::atomic<uint32_t> s_orient_sim_seq{0};
static std::atomic<uint32_t> s_orient_sim_done{0};
static StandbyPresentation::MuseOrientSimInfo s_orient_sim_info;
static int s_orient_sim_target = 0;

static void HandleStandbyOrientSim(const cJSON* root) {
    const cJSON* orient = cJSON_GetObjectItemCaseSensitive(root, "orient");
    if (!cJSON_IsNumber(orient) || orient->valueint < 0 || orient->valueint > 3) {
        ReplyStatus("standby_orient_sim", false, "need_orient_0_3");
        return;
    }
    s_orient_sim_target = orient->valueint;
    const uint32_t seq = s_orient_sim_seq.fetch_add(1) + 1;
    const bool queued = ScreenLvAsync(
        [](void* arg) {
            s_orient_sim_info = StandbyPresentation::MuseOrientSim(s_orient_sim_target);
            s_orient_sim_done.store(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg)));
        },
        reinterpret_cast<void*>(static_cast<uintptr_t>(seq)));
    if (!queued) {
        ReplyStatus("standby_orient_sim", false, "queue_full");
        return;
    }
    const int64_t until = esp_timer_get_time() + 20000000;
    while (s_orient_sim_done.load() != seq && esp_timer_get_time() < until) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_orient_sim_done.load() != seq) {
        ReplyStatus("standby_orient_sim", false, "timeout");
        return;
    }
    const StandbyPresentation::MuseOrientSimInfo info = s_orient_sim_info;
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"standby_orient_sim\",\"ok\":%s,\"path\":\"%s\",\"from\":%d,\"orient\":%d,\"shown\":%d,"
             "\"page\":%d,\"ms\":%u,\"frame_bytes_total\":%u,\"psram_free\":%u}",
             info.ok ? "true" : "false", info.path, info.from, info.orient, info.shown, info.page + 1, info.ms,
             info.bytes, static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    Reply(s_json);
}

// {"cmd":"standby_weather_test","temp":9,"code":"01","delay_s":0,"builtin":true} 或 {"cmd":"standby_weather_test","off":true}
// 注入假天气（只换温度与现象码，不改缓存、不落盘），并让下一次刊头检查忽略 30 分钟间隔：
// - 预览（muse_standby_preview）开着且 delay_s=0：立即走待机刊头更新的同一条路径（离屏重画日期与天气、改写位图、
//   局部刷新），builtin=true（默认）时刊头强制用内置字体，模拟待机里 SD 字体不可用；
// - 否则只布置好，delay_s 秒后假天气生效：期间按电源键进待机，待机循环下一次醒来（≤60 秒）就会更新刊头。
static std::atomic<uint32_t> s_header_test_seq{0};
static std::atomic<uint32_t> s_header_test_done{0};
static StandbyPresentation::MuseHeaderInfo s_header_test_info;
static bool s_header_test_builtin = true;

static void HandleStandbyWeatherTest(const cJSON* root) {
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "off"))) {
        WeatherDebugOverride(false, 0, nullptr, 0);
        ReplyStatus("standby_weather_test", true, "override_off");
        return;
    }
    const cJSON* temp = cJSON_GetObjectItemCaseSensitive(root, "temp");
    const cJSON* code = cJSON_GetObjectItemCaseSensitive(root, "code");
    const cJSON* delay = cJSON_GetObjectItemCaseSensitive(root, "delay_s");
    const cJSON* builtin = cJSON_GetObjectItemCaseSensitive(root, "builtin");
    if (!cJSON_IsNumber(temp) || !cJSON_IsString(code) || !WeatherCodeKnown(code->valuestring)) {
        ReplyStatus("standby_weather_test", false, "need_temp_and_known_code");
        return;
    }
    const int delay_s = cJSON_IsNumber(delay) && delay->valueint > 0 ? delay->valueint : 0;
    s_header_test_builtin = !cJSON_IsFalse(builtin);
    WeatherDebugOverride(true, temp->valueint, code->valuestring, delay_s);
    StandbyPresentation::MuseHeaderForceNext();
    if (delay_s > 0) {
        snprintf(s_json, sizeof(s_json),
                 "{\"cmd\":\"standby_weather_test\",\"ok\":true,\"path\":\"armed\",\"temp\":%d,\"code\":\"%s\","
                 "\"delay_s\":%d}",
                 temp->valueint, code->valuestring, delay_s);
        Reply(s_json);
        return;
    }
    const uint32_t seq = s_header_test_seq.fetch_add(1) + 1;
    const bool queued = ScreenLvAsync(
        [](void* arg) {
            s_header_test_info = StandbyPresentation::MuseHeaderTest(s_header_test_builtin);
            s_header_test_done.store(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg)));
        },
        reinterpret_cast<void*>(static_cast<uintptr_t>(seq)));
    if (!queued) {
        ReplyStatus("standby_weather_test", false, "queue_full");
        return;
    }
    const int64_t until = esp_timer_get_time() + 20000000;
    while (s_header_test_done.load() != seq && esp_timer_get_time() < until) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_header_test_done.load() != seq) {
        ReplyStatus("standby_weather_test", false, "timeout");
        return;
    }
    const StandbyPresentation::MuseHeaderInfo info = s_header_test_info;
    // no_preview：没开预览，假天气已生效（首页天气行也会显示它），待机里下一次醒来更新刊头
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"standby_weather_test\",\"ok\":%s,\"path\":\"%s\",\"frames\":%d,\"painted\":%s,"
             "\"builtin\":%s,\"ms\":%u,\"updates\":%u,\"weather\":\"%s\",\"date\":\"%s\",\"psram_free\":%u}",
             info.ok ? "true" : "false", info.path, info.frames, info.painted ? "true" : "false",
             info.builtin ? "true" : "false", info.ms, static_cast<unsigned>(info.updates), info.weather, info.date,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    Reply(s_json);
}

// {"cmd":"home_scene","name":"sun|partly|overcast|rain|thunder|snow|fog|night|night_cloudy|auto"}
// 强制首页右上插画显示某个天气变体（auto 恢复按天气与昼夜），只换插画图源；首页不在前台时进入首页后生效
static void HandleHomeScene(const cJSON* root) {
    const cJSON* name = cJSON_GetObjectItemCaseSensitive(root, "name");
    const WeatherScene scene = WeatherSceneFromName(cJSON_IsString(name) ? name->valuestring : nullptr);
    if (scene == kWeatherSceneCount) {
        ReplyStatus("home_scene", false, "need_name_sun_partly_overcast_rain_thunder_snow_fog_night_night_cloudy_auto");
        return;
    }
    // 首页时钟定时器每秒检查一次，1 秒内换图
    WeatherSceneSetOverride(scene);
    ReplyStatus("home_scene", true, WeatherSceneName(scene));
}

// {"cmd":"accel"}：读一次加速度原始值（mg）与按待机转向同一套阈值判定的方向
static void HandleAccel() {
    int x = 0, y = 0, z = 0;
    const bool ok = Accelerometer_ReadNow(&x, &y, &z);
    static const char* const kNames[] = {"portrait", "landscape", "landscape_rev", "portrait_rev"};
    const AccelerometerOrientation orient = ok ? Accelerometer_ClassifyOrientation(x, y, true)
                                               : AccelerometerOrientationUnknown;
    const char* name = orient >= 0 && orient <= 3 ? kNames[orient] : "unknown";
    // 上一次换方向各阶段耗时（相对「判定出新方向」的毫秒数，-1 = 没到这一步）；待机里的那次唤醒后也能读
    AccelerometerOrientTrace trace{};
    Accelerometer_OrientTraceGet(&trace);
    int ms[AccelOrientStageCount];
    const int64_t base = trace.at_us[AccelOrientStageDetect];
    for (int i = 0; i < AccelOrientStageCount; ++i) {
        ms[i] = trace.seq != 0 && trace.at_us[i] != 0 ? static_cast<int>((trace.at_us[i] - base) / 1000) : -1;
    }
    const int64_t now = esp_timer_get_time();
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"accel\",\"ok\":%s,\"x\":%d,\"y\":%d,\"z\":%d,\"orient\":\"%s\",\"orient_code\":%d,"
             "\"portrait_up_sign_x\":%d,\"standby_orient\":%s,\"standby_wake_int\":%s,"
             "\"last_turn\":{\"seq\":%u,\"path\":\"%s\",\"from\":%d,\"to\":%d,\"active\":%s,\"ok\":%s,"
             "\"ago_s\":%d,\"wake_int\":%s,\"wake_to_detect_ms\":%d,\"confirm_ms\":%d,\"rails_ms\":%d,"
             "\"render_ms\":%d,\"paint_start_ms\":%d,\"paint_done_ms\":%d}}",
             ok ? "true" : "false", x, y, z, name, static_cast<int>(orient), Accelerometer_PortraitUpSignX(),
             Accelerometer_StandbyOrientActive() ? "true" : "false",
             Accelerometer_StandbyOrientWakeArmed() ? "true" : "false", static_cast<unsigned>(trace.seq),
             trace.seq == 0 ? "" : trace.path == 1 ? "standby" : "app", trace.from, trace.to,
             trace.active ? "true" : "false", trace.ok ? "true" : "false",
             trace.seq != 0 ? static_cast<int>((now - base) / 1000000) : -1, trace.wake_int ? "true" : "false",
             trace.wake_us != 0 ? static_cast<int>((base - trace.wake_us) / 1000) : -1, ms[AccelOrientStageConfirm],
             ms[AccelOrientStageRails], ms[AccelOrientStageRender], ms[AccelOrientStagePaint],
             ms[AccelOrientStageDone]);
    Reply(s_json);
}

// ---- 天气 ---------------------------------------------------------------------------

static void ReplyWeather(const char* cmd, bool ok, const char* detail) {
    const WeatherStatus status = WeatherGetStatus();
    const WeatherSnap snap = WeatherCacheSnapshot();
    // 城市名可能是中文：去掉会破坏这一行 JSON 的字符后原样回显
    char city[sizeof(status.location.city)];
    size_t n = 0;
    for (const char* p = status.location.city; *p && n + 1 < sizeof(city); ++p) {
        city[n++] = (*p == '"' || *p == '\\' || static_cast<unsigned char>(*p) < 0x20) ? '?' : *p;
    }
    city[n] = '\0';
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"%s\",\"ok\":%s,\"detail\":\"%s\",\"location\":%s,\"city\":\"%s\",\"lat\":%.4f,"
             "\"lon\":%.4f,\"busy\":%s,\"attempts\":%u,\"successes\":%u,\"last_http\":%d,\"last_error\":\"%s\","
             "\"last_attempt\":%lld,\"valid\":%s,\"temp\":%d,\"code\":\"%s\",\"text\":\"%s\",\"humidity\":%d,"
             "\"tmin\":%d,\"tmax\":%d,\"fetched_at\":%lld,\"lunar\":\"%s\",\"source\":%d}",
             cmd, ok ? "true" : "false", detail, status.location.valid ? "true" : "false", city,
             status.location.latitude, status.location.longitude, status.busy ? "true" : "false",
             static_cast<unsigned>(status.attempts), static_cast<unsigned>(status.successes), status.last_http,
             status.last_error, static_cast<long long>(status.last_attempt), snap.valid ? "true" : "false", snap.temp,
             snap.icon_code, snap.text, snap.humidity, snap.temp_min, snap.temp_max,
             static_cast<long long>(snap.fetched_at), snap.lunar, static_cast<int>(status.location.source));
    Reply(s_json);
}

// {"cmd":"weather_set","city":"上海","lat":31.23,"lon":121.47}
static void HandleWeatherSet(const cJSON* root) {
    const cJSON* city = cJSON_GetObjectItemCaseSensitive(root, "city");
    const cJSON* lat = cJSON_GetObjectItemCaseSensitive(root, "lat");
    const cJSON* lon = cJSON_GetObjectItemCaseSensitive(root, "lon");
    const bool ok = cJSON_IsString(city) && cJSON_IsNumber(lat) && cJSON_IsNumber(lon) &&
                    WeatherSetLocation(city->valuestring, lat->valuedouble, lon->valuedouble, WeatherSource::kDebug);
    ReplyWeather("weather_set", ok, ok ? "queued" : "bad_args");
}

// {"cmd":"weather_search","name":"成都","lang":"zh"}：与设置页同一条地理编码路径，等结果（最多 25 秒）。
// 先回一行 weather_search（状态与条数），每个候选一行 weather_search_item，最后 weather_search_end。
static std::atomic<uint32_t> s_search_done{0};
static WeatherSearchResult s_search_result;  // 搜索任务写，s_search_done 发布

static void HandleWeatherSearch(const cJSON* root) {
    const cJSON* name = cJSON_GetObjectItemCaseSensitive(root, "name");
    const cJSON* lang = cJSON_GetObjectItemCaseSensitive(root, "lang");
    const uint32_t id =
        cJSON_IsString(name)
            ? WeatherSearchCity(name->valuestring, cJSON_IsString(lang) ? lang->valuestring : "zh",
                                [](const WeatherSearchResult& result, void*) {
                                    try {
                                        s_search_result = result;
                                    } catch (const std::bad_alloc&) {
                                        s_search_result = {};
                                        s_search_result.id = result.id;
                                        s_search_result.error = "no memory";
                                    }
                                    s_search_done.store(result.id);
                                },
                                nullptr)
            : 0;
    if (id == 0) {
        ReplyStatus("weather_search", false, "bad_name_or_task_unavailable");
        Reply("{\"cmd\":\"weather_search_end\",\"ok\":false}");
        return;
    }
    const int64_t started = esp_timer_get_time();
    const int64_t until = started + 25000000;
    while (s_search_done.load() != id && esp_timer_get_time() < until) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (s_search_done.load() != id) {
        ReplyStatus("weather_search", false, "timeout");
        Reply("{\"cmd\":\"weather_search_end\",\"ok\":false}");
        return;
    }
    static const char* const kStatus[] = {"ok", "no_results", "no_network", "failed"};
    const WeatherSearchResult& result = s_search_result;
    const int status = static_cast<int>(result.status);
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"weather_search\",\"ok\":%s,\"status\":\"%s\",\"http\":%d,\"error\":\"%s\",\"count\":%u,"
             "\"ms\":%u}",
             result.status == WeatherSearchStatus::kOk || result.status == WeatherSearchStatus::kNoResults ? "true"
                                                                                                         : "false",
             status >= 0 && status < 4 ? kStatus[status] : "?", result.http, result.error,
             static_cast<unsigned>(result.places.size()),
             static_cast<unsigned>((esp_timer_get_time() - started) / 1000));
    Reply(s_json);
    for (size_t i = 0; i < result.places.size(); ++i) {
        const OpenMeteoPlace& place = result.places[i];
        cJSON* item = cJSON_CreateObject();
        char* printed = nullptr;
        if (item && cJSON_AddStringToObject(item, "cmd", "weather_search_item") &&
            cJSON_AddNumberToObject(item, "i", static_cast<double>(i)) &&
            cJSON_AddStringToObject(item, "name", place.name.c_str()) &&
            cJSON_AddStringToObject(item, "city", WeatherCityName(place.name).c_str()) &&
            cJSON_AddStringToObject(item, "admin1", place.admin1.c_str()) &&
            cJSON_AddStringToObject(item, "admin2", place.admin2.c_str()) &&
            cJSON_AddStringToObject(item, "country", place.country.c_str()) &&
            cJSON_AddNumberToObject(item, "lat", place.latitude) &&
            cJSON_AddNumberToObject(item, "lon", place.longitude)) {
            printed = cJSON_PrintUnformatted(item);
        }
        Reply(printed ? printed : "{\"cmd\":\"weather_search_item\",\"ok\":false,\"detail\":\"no_memory\"}");
        if (printed) {
            cJSON_free(printed);
        }
        cJSON_Delete(item);
    }
    Reply("{\"cmd\":\"weather_search_end\",\"ok\":true}");
}

static void HandleMusePair(const cJSON* root) {
    const cJSON* act = cJSON_GetObjectItemCaseSensitive(root, "act");
    const char* action = cJSON_IsString(act) ? act->valuestring : "status";
    bool ok = true;
    const char* detail = action;
    if (!strcmp(action, "begin")) {
        ok = MusePairBegin();
    } else if (!strcmp(action, "cancel")) {
        MusePairCancel();
    } else if (!strcmp(action, "confirm")) {
        // 模拟屏幕上的确认按钮：仅台架构建可用
        ok = SimulatedPress();
#if !CONFIG_MUSE_PAIR_BENCH
        detail = "bench_disabled";
#endif
    } else if (strcmp(action, "status")) {
        ok = false;
        detail = "bad_act";
    }
    ReplyMuseStatus("muse_pair", ok, detail);
}

// {"cmd":"muse_req","method":"GET","path":"/chat/history?limit=1","body":"…","timeout_ms":20000}
// 探测用：在当前 Muse 会话上向 VM 的 daemon 发一个请求，回显状态码与正文前 1500 字节。
// 正文是任意 UTF-8 / JSON，按 base64 分行（@DEVS）输出，最后一行 muse_req_end。
// 在串口读取任务里同步等待（不是会话任务），等待期间调试通道不处理别的命令。
static void HandleMuseRequest(const cJSON* root) {
    static constexpr size_t kRespCap = 128 * 1024;  // 接收上限：超过则会话层报 too_large
    static constexpr size_t kEchoMax = 1500;
    const cJSON* method = cJSON_GetObjectItemCaseSensitive(root, "method");
    const cJSON* path = cJSON_GetObjectItemCaseSensitive(root, "path");
    const cJSON* body = cJSON_GetObjectItemCaseSensitive(root, "body");
    const cJSON* timeout = cJSON_GetObjectItemCaseSensitive(root, "timeout_ms");
    if (!cJSON_IsString(method) || !cJSON_IsString(path) || path->valuestring[0] != '/') {
        ReplyStatus("muse_req", false, "need_method_and_path");
        return;
    }
    auto* resp = static_cast<char*>(heap_caps_malloc(kRespCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!resp) {
        ReplyStatus("muse_req", false, "no_memory");
        return;
    }
    const uint32_t timeout_ms =
        cJSON_IsNumber(timeout) && timeout->valueint >= 1000 && timeout->valueint <= 60000 ? timeout->valueint : 20000;
    int status = 0;
    size_t length = 0;
    const int64_t started = esp_timer_get_time();
    const int error = MuseServiceRequest(method->valuestring, path->valuestring,
                                         cJSON_IsString(body) ? body->valuestring : nullptr, timeout_ms, &status, resp,
                                         kRespCap, &length);
    static const char* const kErrors[] = {"ok",        "invalid_config", "register_too_large", "busy",  "no_memory",
                                          "not_connected", "timeout",    "too_large",          "failed"};
    const char* detail = error >= 0 && error < static_cast<int>(sizeof(kErrors) / sizeof(kErrors[0])) ? kErrors[error] : "?";
    const size_t shown = length < kEchoMax ? length : kEchoMax;
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"muse_req\",\"ok\":%s,\"detail\":\"%s\",\"err\":%d,\"status\":%d,\"len\":%u,\"shown\":%u,"
             "\"ms\":%u,\"enc\":\"b64\"}",
             error == 0 ? "true" : "false", detail, error, status, static_cast<unsigned>(length),
             static_cast<unsigned>(shown), static_cast<unsigned>((esp_timer_get_time() - started) / 1000));
    Reply(s_json);
    for (size_t offset = 0; offset < shown;) {
        const size_t part = shown - offset < sizeof(s_stage) ? shown - offset : sizeof(s_stage);
        memcpy(s_stage, resp + offset, part);
        FlushStage(part);
        offset += part;
    }
    heap_caps_free(resp);
    Reply("{\"cmd\":\"muse_req_end\",\"ok\":true}");
}

// ---- Muse 对话（muse_chat.h）：只回显状态、长度与计数；消息正文不回显 -------------------------

static void ReplyJson(cJSON* obj) {
    char* printed = obj ? cJSON_PrintUnformatted(obj) : nullptr;
    if (printed) {
        Reply(printed);
        cJSON_free(printed);
    } else {
        Reply("{\"ok\":false,\"detail\":\"no_memory\"}");
    }
    cJSON_Delete(obj);
}

static std::string ChatSessionArg(const cJSON* value) {
    const char* text = cJSON_IsString(value) ? value->valuestring : "";
    return strcmp(text, "main") == 0 ? std::string() : std::string(text);
}

// {"cmd":"muse_say","text":"…","chat":"<session_id>|main"}：走与屏幕输入相同的文字发送
static void HandleMuseSay(const cJSON* root) try {
    const cJSON* text = cJSON_GetObjectItemCaseSensitive(root, "text");
    const cJSON* chat = cJSON_GetObjectItemCaseSensitive(root, "chat");
    if (!cJSON_IsString(text)) {
        ReplyStatus("muse_say", false, "need_text");
        return;
    }
    if (cJSON_IsString(chat)) {
        if (!MuseChatOpenSession(ChatSessionArg(chat))) {
            ReplyStatus("muse_say", false, "busy");
            return;
        }
        MuseChatPostUiRequest(MuseChatUiRequest::ShowConversation);
    }
    const MuseChatError error = MuseChatSendText(text->valuestring);
    snprintf(s_json, sizeof(s_json), "{\"cmd\":\"muse_say\",\"ok\":%s,\"detail\":\"%s\",\"bytes\":%u}",
             error == MuseChatError::None ? "true" : "false", MuseChatErrorName(error),
             static_cast<unsigned>(strlen(text->valuestring)));
    Reply(s_json);
} catch (const std::bad_alloc&) {
    ReplyStatus("muse_say", false, "no_memory");
}

// {"cmd":"muse_chat_status","tts":0|1}：订阅、最近一轮的事件计数、录音状态等；带 tts 时顺便改「朗读回复」
static void HandleMuseChatStatus(const cJSON* root) {
    const cJSON* tts = cJSON_GetObjectItemCaseSensitive(root, "tts");
    if (cJSON_IsNumber(tts)) {
        MuseChatSetTtsEnabled(tts->valueint != 0);
    }
    const MuseChatStatus st = MuseChatGetStatus();
    uint32_t reply_bytes = 0;
    bool reply_done = false;
    bool have_reply = false;
    uint32_t user_bytes = 0;
    for (const auto& entry : MuseChatGetEntries()) {
        if (entry.role == MuseChatRole::Assistant) {
            reply_bytes = static_cast<uint32_t>(entry.text.size());
            reply_done = entry.done;
            have_reply = true;
        } else {
            user_bytes = static_cast<uint32_t>(entry.text.size());
        }
    }
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", "muse_chat_status");
    cJSON_AddBoolToObject(obj, "ok", true);
    cJSON_AddStringToObject(obj, "session", st.session.empty() ? "main" : st.session.c_str());
    cJSON_AddNumberToObject(obj, "title_bytes", static_cast<double>(st.title.size()));
    cJSON_AddStringToObject(obj, "sub", MuseChatSubStateName(st.sub));
    cJSON_AddNumberToObject(obj, "watch", st.watch_state);
    cJSON_AddStringToObject(obj, "phase", MuseChatPhaseName(st.phase));
    cJSON_AddStringToObject(obj, "rec", MuseChatRecStateName(st.rec));
    cJSON_AddNumberToObject(obj, "record_ms", st.record_ms);
    cJSON_AddNumberToObject(obj, "level", st.level);
    cJSON_AddStringToObject(obj, "error", MuseChatErrorName(st.error));
    cJSON_AddBoolToObject(obj, "agent_busy", st.agent_busy);
    cJSON_AddNumberToObject(obj, "activity_bytes", static_cast<double>(st.activity_text.size()));
    cJSON_AddBoolToObject(obj, "voice_mode", st.voice_mode);
    cJSON_AddBoolToObject(obj, "tts_enabled", st.tts_enabled);
    cJSON_AddBoolToObject(obj, "tts_active", st.tts_active);
    cJSON_AddNumberToObject(obj, "subscribes", st.subscribes);
    cJSON_AddNumberToObject(obj, "events", st.events);
    cJSON_AddNumberToObject(obj, "turn_events", st.turn_events);
    cJSON_AddNumberToObject(obj, "turn_deltas", st.turn_deltas);
    cJSON_AddNumberToObject(obj, "dropped_lines", st.dropped_lines);
    cJSON_AddNumberToObject(obj, "rx_bytes", st.rx_bytes);
    cJSON_AddNumberToObject(obj, "sends", st.sends);
    cJSON_AddNumberToObject(obj, "send_failures", st.send_failures);
    cJSON_AddNumberToObject(obj, "last_http", st.last_http_status);
    cJSON_AddNumberToObject(obj, "last_voice_bytes", st.last_voice_bytes);
    cJSON_AddNumberToObject(obj, "entries", st.entries);
    cJSON_AddNumberToObject(obj, "last_user_bytes", user_bytes);
    if (have_reply) {
        cJSON_AddNumberToObject(obj, "last_reply_bytes", reply_bytes);
        cJSON_AddBoolToObject(obj, "last_reply_done", reply_done);
    }
    cJSON_AddNumberToObject(obj, "sessions", st.sessions);
    cJSON_AddNumberToObject(obj, "main_unseen", st.main_unseen);
    cJSON_AddBoolToObject(obj, "history_loading", st.history_loading);
    ReplyJson(obj);
}

// {"cmd":"muse_rec","act":"start|stop|cancel"}：模拟按住说话（松开即发送；cancel 丢弃）
static void HandleMuseRec(const cJSON* root) {
    const cJSON* act = cJSON_GetObjectItemCaseSensitive(root, "act");
    const char* action = cJSON_IsString(act) ? act->valuestring : "";
    const char* detail = "ok";
    bool ok = true;
    if (!strcmp(action, "start")) {
        const MuseChatError error = MuseChatRecordStart();
        ok = error == MuseChatError::None;
        detail = MuseChatErrorName(error);
    } else if (!strcmp(action, "stop") || !strcmp(action, "cancel")) {
        MuseChatRecordStop(!strcmp(action, "stop"));
    } else {
        ok = false;
        detail = "bad_act";
    }
    snprintf(s_json, sizeof(s_json), "{\"cmd\":\"muse_rec\",\"ok\":%s,\"detail\":\"%s\",\"rec\":\"%s\"}",
             ok ? "true" : "false", detail, MuseChatRecStateName(MuseChatGetStatus().rec));
    Reply(s_json);
}

// {"cmd":"muse_chats"}：刷新并列出会话（等刷新最多 25 秒，每个会话一行 muse_chats_item，最后 muse_chats_end）
static void HandleMuseChats() {
    MuseChatRefreshSessions();
    const int64_t deadline = esp_timer_get_time() + 25LL * 1000000;
    vTaskDelay(pdMS_TO_TICKS(300));
    while (MuseChatGetStatus().sessions_loading && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    const std::vector<MuseChatSession> sessions = MuseChatGetSessions();
    int index = 0;
    for (const auto& session : sessions) {
        cJSON* obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "cmd", "muse_chats_item");
        cJSON_AddNumberToObject(obj, "i", index++);
        cJSON_AddStringToObject(obj, "id", session.main ? "main" : session.id.c_str());
        cJSON_AddBoolToObject(obj, "main", session.main);
        cJSON_AddBoolToObject(obj, "local", session.local);
        cJSON_AddNumberToObject(obj, "messages", session.messages);
        cJSON_AddStringToObject(obj, "title", session.title.substr(0, 60).c_str());
        cJSON_AddNumberToObject(obj, "preview_bytes", static_cast<double>(session.preview.size()));
        cJSON_AddStringToObject(obj, "when", session.when.c_str());
        cJSON_AddStringToObject(obj, "channel", session.channel.c_str());
        ReplyJson(obj);
    }
    const MuseChatHideCounts hidden = MuseChatGetHideCounts();
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"muse_chats_end\",\"ok\":true,\"count\":%d,\"loading\":%s,\"hidden\":%u,\"cleared\":%u,"
             "\"hidden_messages\":%u,\"hide_loaded\":%s,\"hide_save_failures\":%u}",
             index, MuseChatGetStatus().sessions_loading ? "true" : "false", static_cast<unsigned>(hidden.removed),
             static_cast<unsigned>(hidden.cleared), static_cast<unsigned>(hidden.messages),
             hidden.loaded ? "true" : "false", static_cast<unsigned>(hidden.save_failures));
    Reply(s_json);
}

// {"cmd":"muse_hide","chat":"<session_id>"}：从列表移除一个旁聊（只影响本机显示）；
// 带 "clear":true 时改为清空本机记录（chat 可为 main）
static void HandleMuseHide(const cJSON* root) {
    const cJSON* chat = cJSON_GetObjectItemCaseSensitive(root, "chat");
    if (!cJSON_IsString(chat) || !chat->valuestring[0]) {
        ReplyStatus("muse_hide", false, "need_chat");
        return;
    }
    const bool clear = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "clear"));
    const std::string id = ChatSessionArg(chat);
    const MuseChatHideResult result = clear ? MuseChatClearSession(id) : MuseChatRemoveSession(id);
    if (result == MuseChatHideResult::Ok && !clear) {
        MuseChatPostUiRequest(MuseChatUiRequest::ShowSessions);
    }
    const MuseChatHideCounts counts = MuseChatGetHideCounts();
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"muse_hide\",\"ok\":%s,\"detail\":\"%s\",\"action\":\"%s\",\"hidden\":%u,\"cleared\":%u}",
             result == MuseChatHideResult::Ok ? "true" : "false", MuseChatHideResultName(result), clear ? "clear" : "remove",
             static_cast<unsigned>(counts.removed), static_cast<unsigned>(counts.cleared));
    Reply(s_json);
}

// {"cmd":"muse_unhide","chat":"<session_id>|main|all"}：恢复（撤销移除、清空点与隐藏的消息）
static void HandleMuseUnhide(const cJSON* root) {
    const cJSON* chat = cJSON_GetObjectItemCaseSensitive(root, "chat");
    if (!cJSON_IsString(chat) || !chat->valuestring[0]) {
        ReplyStatus("muse_unhide", false, "need_chat");
        return;
    }
    size_t restored = 0;
    bool ok = false;
    if (strcmp(chat->valuestring, "all") == 0) {
        restored = MuseChatRestoreAll();
        ok = true;
    } else {
        ok = MuseChatRestoreSession(ChatSessionArg(chat));
    }
    const MuseChatHideCounts counts = MuseChatGetHideCounts();
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"muse_unhide\",\"ok\":%s,\"detail\":\"%s\",\"restored\":%u,\"hidden\":%u,\"cleared\":%u,"
             "\"hidden_messages\":%u}",
             ok ? "true" : "false", ok ? "restored" : "not_hidden", static_cast<unsigned>(restored),
             static_cast<unsigned>(counts.removed), static_cast<unsigned>(counts.cleared),
             static_cast<unsigned>(counts.messages));
    Reply(s_json);
}

// {"cmd":"muse_open","chat":"<session_id>|main"}
static void HandleMuseOpen(const cJSON* root) {
    const cJSON* chat = cJSON_GetObjectItemCaseSensitive(root, "chat");
    if (!cJSON_IsString(chat)) {
        ReplyStatus("muse_open", false, "need_chat");
        return;
    }
    const bool ok = MuseChatOpenSession(ChatSessionArg(chat));
    if (ok) {
        MuseChatPostUiRequest(MuseChatUiRequest::ShowConversation);
    }
    ReplyStatus("muse_open", ok, ok ? "opened" : "busy");
}

// {"cmd":"muse_new_chat","title":"…"}
static void HandleMuseNewChat(const cJSON* root) {
    const cJSON* title = cJSON_GetObjectItemCaseSensitive(root, "title");
    const std::string id = MuseChatNewSideChat(cJSON_IsString(title) ? title->valuestring : "");
    if (!id.empty()) {
        MuseChatPostUiRequest(MuseChatUiRequest::ShowConversation);
    }
    snprintf(s_json, sizeof(s_json), "{\"cmd\":\"muse_new_chat\",\"ok\":%s,\"id\":\"%s\"}", id.empty() ? "false" : "true",
             id.c_str());
    Reply(s_json);
}

// {"cmd":"muse_voice","act":"enter|exit"}：Muse 页面不在前台时，请求留到页面打开
static void HandleMuseVoice(const cJSON* root) {
    const cJSON* act = cJSON_GetObjectItemCaseSensitive(root, "act");
    const char* action = cJSON_IsString(act) ? act->valuestring : "";
    const bool enter = !strcmp(action, "enter");
    if (!enter && strcmp(action, "exit")) {
        ReplyStatus("muse_voice", false, "bad_act");
        return;
    }
    MuseChatPostUiRequest(enter ? MuseChatUiRequest::VoiceEnter : MuseChatUiRequest::VoiceExit);
    ReplyStatus("muse_voice", true, enter ? "enter_requested" : "exit_requested");
}

static const char* HotspotStateName(HotspotState state) {
    switch (state) {
        case HotspotState::Starting: return "starting";
        case HotspotState::On: return "on";
        case HotspotState::Stopping: return "stopping";
        default: return "off";
    }
}

static const char* HotspotResultName(HotspotResult result) {
    switch (result) {
        case HotspotResult::Ok: return "ok";
        case HotspotResult::Unsupported: return "unsupported";
        case HotspotResult::NotCellularMode: return "not_4g_mode";
        case HotspotResult::CellularOff: return "cellular_off";
        case HotspotResult::NoUplink: return "no_uplink";
        case HotspotResult::Busy: return "busy";
        case HotspotResult::StartFailed: return "start_failed";
        case HotspotResult::NatFailed: return "nat_failed";
        case HotspotResult::InvalidSsid: return "invalid_ssid";
        case HotspotResult::InvalidPassword: return "invalid_password";
        case HotspotResult::SaveFailed: return "save_failed";
    }
    return "?";
}

// {"cmd":"hotspot_status"}：不输出密码（只报告是否已生成），网络名只给长度
static void ReplyHotspotStatus(const char* cmd, HotspotResult result) {
    const HotspotSnapshot snap = HotspotGetSnapshot();
    snprintf(s_json, sizeof(s_json),
             "{\"cmd\":\"%s\",\"ok\":%s,\"result\":\"%s\",\"supported\":%s,\"uplink\":\"%s\",\"state\":\"%s\","
             "\"ssid_len\":%u,\"password_set\":%s,\"channel\":%u,\"clients\":%d,\"max_clients\":%d,"
             "\"up_bytes\":%llu,\"down_bytes\":%llu,\"auto_off_min\":%d,\"idle_off_s\":%d,\"auto_closed\":%s,"
             "\"last_error\":\"%s\"}",
             cmd, result == HotspotResult::Ok ? "true" : "false", HotspotResultName(result),
             HotspotSupported() ? "true" : "false", HotspotResultName(HotspotCheckUplink()), HotspotStateName(snap.state),
             static_cast<unsigned>(snap.ssid.size()), snap.password.empty() ? "false" : "true",
             static_cast<unsigned>(snap.channel), snap.clients, kHotspotMaxClients,
             static_cast<unsigned long long>(snap.uplink_bytes), static_cast<unsigned long long>(snap.downlink_bytes),
             snap.auto_off_minutes, snap.idle_off_seconds, snap.auto_closed ? "true" : "false",
             HotspotResultName(snap.last_error));
    Reply(s_json);
}

// {"cmd":"hotspot","act":"on|off"}（也接受 "hotspot_on" / "hotspot_off"）：异步执行，之后用 hotspot_status 查结果
static void HandleHotspot(const char* name, const cJSON* root) {
    bool on = !strcmp(name, "hotspot_on");
    if (!strcmp(name, "hotspot")) {
        const cJSON* act = cJSON_GetObjectItemCaseSensitive(root, "act");
        const char* action = cJSON_IsString(act) ? act->valuestring : "";
        if (strcmp(action, "on") && strcmp(action, "off")) {
            ReplyStatus("hotspot", false, "need_act_on_off");
            return;
        }
        on = !strcmp(action, "on");
    }
    ReplyHotspotStatus("hotspot", HotspotSetEnabled(on));
}

static bool HandleLine(const char* line) {
    // 兼容 Muse SDK 主机工具的确认指令
    if (!strcmp(line, ">pair.confirm")) {
        WriteLine(SimulatedPress() ? "@pair.confirm confirmed" : "@pair.confirm none");
        return true;
    }
    if (strncmp(line, "@DEV ", 5)) {
        return false;
    }
    cJSON* root = cJSON_Parse(line + 5);
    const auto* cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    if (!cJSON_IsString(cmd)) {
        cJSON_Delete(root);
        ReplyStatus("?", false, "bad_json");
        return true;
    }
    const char* name = cmd->valuestring;
    if (!strcmp(name, "ping")) {
        const char* screen = VkKey_ActiveScreen();
        char ip[20] = "";
        esp_netif_ip_info_t info{};
        if (auto* netif = esp_netif_get_default_netif(); netif && esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr) {
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
        }
        // view / http 两项是旧版看图命令的状态，本固件不含该功能，保留字段以兼容主机脚本
        snprintf(s_json, sizeof(s_json),
                 "{\"cmd\":\"ping\",\"ok\":true,\"fw\":\"%s\",\"screen\":\"%s\",\"ui_w\":%d,\"ui_h\":%d,\"awake\":%s,\"view\":0,"
                 "\"ip\":\"%s\",\"http\":0}",
                 esp_app_get_description()->version, screen ? screen : "", static_cast<int>(LV_HOR_RES),
                 static_cast<int>(LV_VER_RES), s_awake.load() ? "true" : "false", ip);
        Reply(s_json);
    } else if (!strcmp(name, "shot")) {
        Screenshot();
    } else if (!strcmp(name, "key")) {
        const auto* key = cJSON_GetObjectItemCaseSensitive(root, "key");
        const auto* act = cJSON_GetObjectItemCaseSensitive(root, "act");
        const char* action = cJSON_IsString(act) ? act->valuestring : "click";
        const bool ok = cJSON_IsString(key) && (SideKey(key->valuestring, action) || CoverKey(key->valuestring, action));
        ReplyStatus("key", ok, ok ? "" : "bad_key_or_queue_full");
    } else if (!strcmp(name, "tap")) {
        const auto* x = cJSON_GetObjectItemCaseSensitive(root, "x");
        const auto* y = cJSON_GetObjectItemCaseSensitive(root, "y");
        const auto* ms = cJSON_GetObjectItemCaseSensitive(root, "ms");
        if (cJSON_IsNumber(x) && cJSON_IsNumber(y)) {
            const int hold = cJSON_IsNumber(ms) && ms->valueint > 0 && ms->valueint <= 5000 ? ms->valueint : 150;
            s_touch_x.store(x->valueint);
            s_touch_y.store(y->valueint);
            s_touch_until_us.store(esp_timer_get_time() + static_cast<int64_t>(hold) * 1000);
            ReplyStatus("tap", true);
        } else {
            ReplyStatus("tap", false, "need_x_y");
        }
    } else if (!strcmp(name, "put")) {
        const auto* path = cJSON_GetObjectItemCaseSensitive(root, "path");
        const auto* seq = cJSON_GetObjectItemCaseSensitive(root, "seq");
        const auto* b64 = cJSON_GetObjectItemCaseSensitive(root, "b64");
        const bool ok = cJSON_IsString(path) && cJSON_IsNumber(seq) && cJSON_IsString(b64) &&
                        !strncmp(path->valuestring, "/sdcard/", 8) && PutChunk(path->valuestring, seq->valueint, b64->valuestring);
        snprintf(s_json, sizeof(s_json), "{\"cmd\":\"put\",\"ok\":%s,\"seq\":%d}", ok ? "true" : "false",
                 cJSON_IsNumber(seq) ? seq->valueint : -1);
        Reply(s_json);
    } else if (!strcmp(name, "awake")) {
        const bool on = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "on"));
        if (on != s_awake.exchange(on)) {
            if (on) {
                PowerPolicy::GetInstance().Acquire(PowerNeed::StandbyInhibit);
            } else {
                PowerPolicy::GetInstance().Release(PowerNeed::StandbyInhibit);
            }
        }
        ReplyStatus("awake", true, on ? "on" : "off");
    } else if (!strcmp(name, "muse_status")) {
        ReplyMuseStatus("muse_status", true, "");
    } else if (!strcmp(name, "muse_pair")) {
        HandleMusePair(root);
    } else if (!strcmp(name, "muse_push")) {
        HandleMusePush(root);
    } else if (!strcmp(name, "muse_brief")) {
        HandleMuseBrief(root);
    } else if (!strcmp(name, "muse_pref")) {
        HandleMusePref(root);
    } else if (!strcmp(name, "muse_req")) {
        HandleMuseRequest(root);
    } else if (!strcmp(name, "muse_unpair")) {
        // 清凭据在存储任务里做（这里是 PSRAM 栈，不能碰 NVS）
        const bool ok = MuseUnpair();
        ReplyMuseStatus("muse_unpair", ok, ok ? "queued" : "queue_full");
#if CONFIG_MUSE_LINK_DEV_INSECURE
    } else if (!strcmp(name, "muse_creds")) {
        // 仅开发构建：写入假 VM 的凭据，代替蓝牙配对。token 不回显、不进日志。
        const auto* access = cJSON_GetObjectItemCaseSensitive(root, "access");
        const auto* refresh = cJSON_GetObjectItemCaseSensitive(root, "refresh");
        const bool ok = cJSON_IsString(access) && cJSON_IsString(refresh) &&
                        MuseDevInjectCredentials(access->valuestring, refresh->valuestring);
        ReplyMuseStatus("muse_creds", ok, ok ? "queued" : "bad_args_or_queue_full");
#endif
    } else if (!strcmp(name, "muse_standby_preview")) {
        HandleMuseStandbyPreview(root);
    } else if (!strcmp(name, "standby_orient_sim")) {
        HandleStandbyOrientSim(root);
    } else if (!strcmp(name, "standby_weather_test")) {
        HandleStandbyWeatherTest(root);
    } else if (!strcmp(name, "home_scene")) {
        HandleHomeScene(root);
    } else if (!strcmp(name, "accel")) {
        HandleAccel();
    } else if (!strcmp(name, "weather_set")) {
        HandleWeatherSet(root);
    } else if (!strcmp(name, "weather_refresh")) {
        const bool ok = WeatherRequestRefresh();
        ReplyWeather("weather_refresh", ok, ok ? "queued" : "task_unavailable");
    } else if (!strcmp(name, "weather_search")) {
        HandleWeatherSearch(root);
    } else if (!strcmp(name, "weather_status")) {
        ReplyWeather("weather_status", true, "");
    } else if (!strcmp(name, "muse_say")) {
        HandleMuseSay(root);
    } else if (!strcmp(name, "muse_chat_status")) {
        HandleMuseChatStatus(root);
    } else if (!strcmp(name, "muse_rec")) {
        HandleMuseRec(root);
    } else if (!strcmp(name, "muse_chats")) {
        HandleMuseChats();
    } else if (!strcmp(name, "muse_open")) {
        HandleMuseOpen(root);
    } else if (!strcmp(name, "muse_hide")) {
        HandleMuseHide(root);
    } else if (!strcmp(name, "muse_unhide")) {
        HandleMuseUnhide(root);
    } else if (!strcmp(name, "muse_new_chat")) {
        HandleMuseNewChat(root);
    } else if (!strcmp(name, "muse_voice")) {
        HandleMuseVoice(root);
    } else if (!strcmp(name, "muse_reload")) {
        // 改了 SD 上的 muse_dev.txt / muse_sdk_token.txt 之后让会话层重读
        MuseServiceReload();
        ReplyMuseStatus("muse_reload", true, "requested");
    } else if (!strcmp(name, "hotspot_status")) {
        ReplyHotspotStatus("hotspot_status", HotspotResult::Ok);
    } else if (!strcmp(name, "hotspot") || !strcmp(name, "hotspot_on") || !strcmp(name, "hotspot_off")) {
        HandleHotspot(name, root);
    } else if (DevBridgeMinutesHandle(name, root, Reply)) {
        // 听记：minutes_list / minutes_open / minutes_refresh，见 dev_bridge_minutes.cc
    } else if (DevBridgeSmsHandle(name, root, Reply)) {
        // 蜂窝 AT 透传与短信调试命令，见 dev_bridge_sms.cc
    } else if (DevBridgeEsimHandle(name, root, Reply)) {
        // eSIM 配置调试命令，见 dev_bridge_esim.cc
    } else if (DevBridgeRemoteHandle(name, root, Reply)) {
        // Mac 遥控器：remote_status / presenter_inject，见 dev_bridge_remote.cc
    } else if (DevBridgeVowifiHandle(name, root, Reply)) {
        // VoWiFi 远程 SIM：vowifi_status / vowifi_reconnect / vowifi_media_probe(_status)，见 dev_bridge_vowifi.cc
    } else {
        ReplyStatus(name, false, "unknown_cmd");
    }
    cJSON_Delete(root);
    return true;
}

void DevBridgeInit() {
    PanelVcomSetLineExtension(HandleLine);
    // 配对进入等待确认时通知主机工具（回调在配对任务里，只写一行串口）
    MusePairSetPendingHook([] {
        static const char kPending[] = "\r\n@pair.pending\r\n";
        WriteRaw(kPending, sizeof(kPending) - 1);
    });
    ESP_LOGW(TAG, "dev bridge enabled (development build)");
}

bool DevBridgeTouchOverride(int* x, int* y, bool* pressed) {
    const int64_t until = s_touch_until_us.load();
    if (!until) {
        return false;
    }
    *x = s_touch_x.load();
    *y = s_touch_y.load();
    if (esp_timer_get_time() < until) {
        *pressed = true;
        return true;
    }
    s_touch_until_us.store(0);
    *pressed = false;
    return true;
}

#else  // 未打开调试通道，或显示后端不支持

void DevBridgeInit() {}

bool DevBridgeTouchOverride(int*, int*, bool*) {
    return false;
}

#endif
