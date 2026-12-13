#include "ui/common/runtime/dev_bridge_vowifi.h"

#include "sdkconfig.h"

#if CONFIG_METALIO_DEV_BRIDGE && CONFIG_DISPLAY_BACKEND_EPDIY

#include <cmath>
#include <cstdio>
#include <cstring>
#include <cJSON.h>
#include <esp_timer.h>
#include "business/vowifi/vowifi_call.h"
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

// 毫秒保留一位小数（float 转 double 打印会拖出一长串尾数）
static double Tenth(float v) {
    return std::round(static_cast<double>(v) * 10) / 10;
}

static void AddQuad(cJSON* obj, const char* key, const float (&v)[4]) {
    cJSON* o = cJSON_AddObjectToObject(obj, key);
    if (o == nullptr) {
        return;
    }
    cJSON_AddNumberToObject(o, "p50", Tenth(v[0]));
    cJSON_AddNumberToObject(o, "p90", Tenth(v[1]));
    cJSON_AddNumberToObject(o, "p99", Tenth(v[2]));
    cJSON_AddNumberToObject(o, "max", Tenth(v[3]));
}

template <size_t N>
static void AddArray(cJSON* obj, const char* key, const uint32_t (&v)[N]) {
    cJSON* arr = cJSON_AddArrayToObject(obj, key);
    for (size_t i = 0; i < N && arr != nullptr; ++i) {
        cJSON_AddItemToArray(arr, cJSON_CreateNumber(v[i]));
    }
}

static void AddPlayout(cJSON* obj, const char* key, const vowifi::ProbeRecorder::PlayoutSim& p) {
    cJSON* o = cJSON_AddObjectToObject(obj, key);
    if (o == nullptr) {
        return;
    }
    cJSON_AddNumberToObject(o, "played", p.played);
    cJSON_AddNumberToObject(o, "gap_frames", p.gap_frames);
    cJSON_AddNumberToObject(o, "concealed", p.concealed);
    cJSON_AddNumberToObject(o, "underrun", p.underrun);
    cJSON_AddNumberToObject(o, "overflow", p.overflow);
    cJSON_AddNumberToObject(o, "dropped", p.dropped);
    cJSON_AddNumberToObject(o, "target_ms", p.target_ms);
    cJSON_AddNumberToObject(o, "avg_depth_ms", p.avg_depth_ms);
}

// 媒体探测结果：只有计数与毫秒（下行 = 设备侧统计，relay = 中继侧统计）
static void ReplyProbe(const char* cmd, bool ok, const char* reason, void (*reply)(const char*)) {
    const VowifiProbeResult r = VowifiProbeGet();
    cJSON* obj = cJSON_CreateObject();
    if (obj == nullptr) {
        reply("{\"ok\":false,\"detail\":\"no_memory\"}");
        return;
    }
    cJSON_AddStringToObject(obj, "cmd", cmd);
    cJSON_AddBoolToObject(obj, "ok", ok);
    if (reason != nullptr) {
        cJSON_AddStringToObject(obj, "detail", reason);
    }
    cJSON_AddStringToObject(obj, "state", VowifiProbeStateName(r.state));
    cJSON_AddStringToObject(obj, "reason", r.reason.c_str());
    cJSON_AddNumberToObject(obj, "secs", r.secs);
    cJSON_AddStringToObject(obj, "net", r.legacy_net ? "legacy" : "tuned");
    cJSON_AddNumberToObject(obj, "probe", r.probe);
    if (r.state == VowifiProbeResult::State::Done || r.state == VowifiProbeResult::State::Failed) {
        cJSON* down = cJSON_AddObjectToObject(obj, "down");
        if (down != nullptr) {
            cJSON_AddNumberToObject(down, "received", r.down.received);
            cJSON_AddNumberToObject(down, "missing", r.down.missing);
            cJSON_AddNumberToObject(down, "duplicates", r.down.duplicates);
            cJSON_AddNumberToObject(down, "echo_dropped", r.echo_dropped);
            AddQuad(down, "gap_ms", r.down.gap);
            AddQuad(down, "delay_ms", r.down.delay);
            AddArray(down, "burst", r.down.burst);
            AddPlayout(down, "legacy_buffer", r.down.legacy);
            AddPlayout(down, "adaptive_buffer", r.down.adaptive);
        }
        if (r.have_relay) {
            cJSON* relay = cJSON_AddObjectToObject(obj, "relay");
            if (relay != nullptr) {
                cJSON_AddNumberToObject(relay, "sent", r.relay.sent);
                cJSON_AddNumberToObject(relay, "echoed", r.relay.echoed);
                AddQuad(relay, "rtt_ms", r.relay.rtt);
                AddQuad(relay, "up_gap_ms", r.relay.up_gap);
                AddArray(relay, "up_burst", r.relay.up_burst);
                cJSON_AddNumberToObject(relay, "send_gap_max_ms", Tenth(r.relay.send_gap_max));
            }
        }
    }
    char* printed = cJSON_PrintUnformatted(obj);
    reply(printed ? printed : "{\"ok\":false,\"detail\":\"no_memory\"}");
    if (printed) {
        cJSON_free(printed);
    }
    cJSON_Delete(obj);
}

bool DevBridgeVowifiHandle(const char* name, const cJSON* req, void (*reply)(const char* json)) {
    if (!std::strcmp(name, "vowifi_media_probe")) {
        // {"secs":30,"legacy":false}：经现有会话请中继发探测帧；结果用 vowifi_media_probe_status 轮询
        const cJSON* secs = cJSON_GetObjectItemCaseSensitive(req, "secs");
        const cJSON* legacy = cJSON_GetObjectItemCaseSensitive(req, "legacy");
        const double n = cJSON_IsNumber(secs) ? secs->valuedouble : 0;
        const char* reason = nullptr;
        const bool ok = VowifiProbeStart(n >= 1 && n <= 60 ? static_cast<uint32_t>(n) : 0, cJSON_IsTrue(legacy), &reason);
        ReplyProbe("vowifi_media_probe", ok, reason, reply);
    } else if (!std::strcmp(name, "vowifi_media_probe_status")) {
        ReplyProbe("vowifi_media_probe_status", true, nullptr, reply);
    } else if (!std::strcmp(name, "vowifi_status")) {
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
