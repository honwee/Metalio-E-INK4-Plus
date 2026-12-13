#include "ui/common/runtime/dev_bridge_vowifi.h"

#include "sdkconfig.h"

#if CONFIG_METALIO_DEV_BRIDGE && CONFIG_DISPLAY_BACKEND_EPDIY

#include <cstdio>
#include <cstring>
#include <cJSON.h>
#include <esp_timer.h>
#include "business/vowifi/vowifi_service.h"

// 处理函数在串口读取任务里串行执行：只读内存快照、投递请求，不做网络与 SD

static void ReplyStatus(const char* cmd, void (*reply)(const char*)) {
    const VowifiSnapshot s = VowifiGetSnapshot();
    cJSON* obj = cJSON_CreateObject();
    if (obj == nullptr) {
        reply("{\"ok\":false,\"detail\":\"no_memory\"}");
        return;
    }
    cJSON_AddStringToObject(obj, "cmd", cmd);
    cJSON_AddBoolToObject(obj, "ok", true);
    cJSON_AddBoolToObject(obj, "enabled", s.enabled);
    cJSON_AddStringToObject(obj, "config", VowifiConfigName(s.config));
    cJSON_AddStringToObject(obj, "link", VowifiLinkName(s.link));
    cJSON_AddBoolToObject(obj, "handshake_ok", s.handshake_ok);
    cJSON_AddStringToObject(obj, "last_end", vowifi::SessionEndName(s.last_end));
    cJSON_AddNumberToObject(obj, "connects", s.connects);
    cJSON_AddNumberToObject(obj, "auth_failures", s.auth_failures);
    const int64_t now = esp_timer_get_time();
    cJSON_AddNumberToObject(obj, "connected_s",
                            s.connected_us > 0 ? static_cast<double>((now - s.connected_us) / 1000000) : 0);
    cJSON_AddNumberToObject(obj, "backoff_s", s.backoff_s);
    cJSON_AddNumberToObject(obj, "retry_in_s",
                            s.next_attempt_us > now ? static_cast<double>((s.next_attempt_us - now) / 1000000) : 0);
    cJSON_AddBoolToObject(obj, "keep_in_standby", VowifiKeepsInStandby());
    cJSON_AddStringToObject(obj, "server_state", s.server_state.c_str());
    cJSON_AddNumberToObject(obj, "open_channels", s.open_channels);
    cJSON_AddBoolToObject(obj, "auth_pending", s.auth_pending);
    cJSON_AddNumberToObject(obj, "auth_count", s.auth_count);
    cJSON_AddNumberToObject(obj, "requests", s.requests);
    cJSON_AddNumberToObject(obj, "stack_free", s.stack_free);
    cJSON* last = cJSON_AddObjectToObject(obj, "last_auth");
    if (last != nullptr) {
        cJSON_AddStringToObject(last, "result", s.last_auth.valid ? vowifi::AuthResultName(s.last_auth.result) : "none");
        char sw[8];
        std::snprintf(sw, sizeof(sw), "%04X", s.last_auth.sw);
        cJSON_AddStringToObject(last, "sw", s.last_auth.sw != 0 ? sw : "");
        cJSON_AddNumberToObject(last, "ms", s.last_auth.ms);
        cJSON_AddNumberToObject(last, "at", static_cast<double>(s.last_auth_epoch));
    }
    cJSON* recent = cJSON_AddArrayToObject(obj, "recent");
    for (int i = 0; i < s.recent_count && recent != nullptr; ++i) {
        const VowifiRecent& r = s.recent[i];
        cJSON* item = cJSON_CreateObject();
        if (item == nullptr) {
            break;
        }
        cJSON_AddStringToObject(item, "class", vowifi::ClassName(r.cls));
        cJSON_AddBoolToObject(item, "ok", r.ok);
        char sw[8];
        std::snprintf(sw, sizeof(sw), "%04X", r.sw);
        cJSON_AddStringToObject(item, "sw", r.has_sw ? sw : "");
        cJSON_AddNumberToObject(item, "ms", r.ms);
        cJSON_AddStringToObject(item, "err", r.err ? r.err : "");
        cJSON_AddItemToArray(recent, item);
    }
    char* printed = cJSON_PrintUnformatted(obj);
    reply(printed ? printed : "{\"ok\":false,\"detail\":\"no_memory\"}");
    if (printed) {
        cJSON_free(printed);
    }
    cJSON_Delete(obj);
}

bool DevBridgeVowifiHandle(const char* name, const cJSON*, void (*reply)(const char* json)) {
    if (!std::strcmp(name, "vowifi_status")) {
        ReplyStatus("vowifi_status", reply);
    } else if (!std::strcmp(name, "vowifi_reconnect")) {
        // 断开当前连接、清零退避、重读 vowifi.txt 后立即重连（结果稍后用 vowifi_status 看）
        VowifiReconnect();
        ReplyStatus("vowifi_reconnect", reply);
    } else {
        return false;
    }
    return true;
}

#else

bool DevBridgeVowifiHandle(const char*, const cJSON*, void (*)(const char*)) {
    return false;
}

#endif
