#include "ui/common/runtime/dev_bridge_remote.h"

#include "sdkconfig.h"

#if CONFIG_METALIO_DEV_BRIDGE && CONFIG_DISPLAY_BACKEND_EPDIY

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <cJSON.h>
#include "business/remote/remote_service.h"
#include "ui/common/runtime/input/input_dispatch.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"

// 处理函数在串口读取任务里串行执行：只读内存快照、投递请求

static const char* LinkStateName(RemoteLinkState state) {
    switch (state) {
        case RemoteLinkState::Off: return "off";
        case RemoteLinkState::Starting: return "starting";
        case RemoteLinkState::Advertising: return "advertising";
        case RemoteLinkState::Pairing: return "pairing";
        case RemoteLinkState::Connected: return "connected";
        case RemoteLinkState::Ready: return "ready";
        case RemoteLinkState::Suspended: return "suspended";
        case RemoteLinkState::Error: return "error";
    }
    return "?";
}

static const char* OrientName(RemotePresenterOrient orient) {
    switch (orient) {
        case RemotePresenterOrient::Portrait: return "portrait";
        case RemotePresenterOrient::Landscape: return "landscape";
        case RemotePresenterOrient::Auto:
        default: return "auto";
    }
}

// {"cmd":"remote_status"}
static void ReplyStatus(const char* cmd, bool ok, const char* detail, void (*reply)(const char*)) {
    const RemoteDebugInfo d = RemoteServiceGetDebugInfo();
    cJSON* obj = cJSON_CreateObject();
    if (obj == nullptr) {
        reply("{\"ok\":false,\"detail\":\"no_memory\"}");
        return;
    }
    cJSON_AddStringToObject(obj, "cmd", cmd);
    cJSON_AddBoolToObject(obj, "ok", ok);
    if (detail != nullptr && detail[0] != '\0') {
        cJSON_AddStringToObject(obj, "detail", detail);
    }
    cJSON_AddStringToObject(obj, "state", LinkStateName(d.state));
    cJSON_AddBoolToObject(obj, "connected", d.connected);
    cJSON_AddBoolToObject(obj, "encrypted", d.encrypted);
    cJSON_AddBoolToObject(obj, "kb_sub", d.kb_subscribed);
    cJSON_AddBoolToObject(obj, "mouse_sub", d.mouse_subscribed);
    cJSON_AddBoolToObject(obj, "companion", d.companion);
    cJSON_AddNumberToObject(obj, "bonded", d.bonded);
    cJSON_AddNumberToObject(obj, "mtu", d.mtu);
    cJSON_AddNumberToObject(obj, "conn_itvl_ms", d.conn_itvl_x100_ms / 100.0);
    cJSON_AddNumberToObject(obj, "conn_latency", d.conn_latency);
    cJSON_AddNumberToObject(obj, "conn_timeout_ms", d.conn_timeout_ms);
    cJSON_AddStringToObject(obj, "conn_mode", d.conn_mode);
    cJSON_AddNumberToObject(obj, "fast_profile", d.fast_profile);
    cJSON_AddNumberToObject(obj, "reports_1s", d.reports_1s);
    cJSON_AddNumberToObject(obj, "reports_total", d.reports_total);
    cJSON_AddNumberToObject(obj, "reports_failed", d.reports_failed);
    cJSON_AddNumberToObject(obj, "pad_hz", d.pad_samples_1s);
    cJSON_AddNumberToObject(obj, "pad_move_hz", d.pad_moves_1s);
    cJSON_AddBoolToObject(obj, "pad_raw", UiInputTouchRawSupported());
    cJSON_AddBoolToObject(obj, "pad_enabled", d.pad_enabled);
    cJSON_AddBoolToObject(obj, "pad_touching", d.pad_tracking);
    cJSON_AddBoolToObject(obj, "pad_dragging", d.pad_dragging);
    cJSON_AddNumberToObject(obj, "pad_speed", static_cast<int>(RemoteServiceGetPadSpeed()));
    cJSON_AddStringToObject(obj, "presenter_orient", OrientName(RemoteServiceGetPresenterOrient()));
    char id[16];
    std::snprintf(id, sizeof(id), "%04x:%04x", d.pnp_vid, d.pnp_pid);
    cJSON_AddStringToObject(obj, "pnp", id);
    char* text = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    reply(text != nullptr ? text : "{\"ok\":false,\"detail\":\"no_memory\"}");
    cJSON_free(text);
}

// 测试图案：仿一页幻灯片（边框、标题条、几行「正文」、右下角按页码数的小方块），1bpp 协议格式
static std::string SlideBitmap(int w, int h, int slide) {
    const int stride = (w + 7) / 8;
    std::string payload(4 + static_cast<size_t>(stride) * h, '\0');
    payload[0] = static_cast<char>(w & 0xFF);
    payload[1] = static_cast<char>(w >> 8);
    payload[2] = static_cast<char>(h & 0xFF);
    payload[3] = static_cast<char>(h >> 8);
    auto set = [&](int x, int y) {
        if (x >= 0 && x < w && y >= 0 && y < h) {
            payload[4 + static_cast<size_t>(y) * stride + x / 8] |= static_cast<char>(0x80 >> (x & 7));
        }
    };
    auto fill = [&](int x0, int y0, int x1, int y1) {
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                set(x, y);
            }
        }
    };
    const int border = std::max(2, w / 150);
    fill(0, 0, w, border);
    fill(0, h - border, w, h);
    fill(0, 0, border, h);
    fill(w - border, 0, w, h);
    // 标题条（长度随页码变化，便于区分当前页 / 下一页）
    fill(w / 12, h / 9, w / 12 + w * (4 + slide % 5) / 12, h / 9 + h / 10);
    // 正文行
    for (int i = 0; i < 4; ++i) {
        const int y = h * (35 + i * 13) / 100;
        fill(w / 12, y, w / 12 + h / 30, y + h / 30);  // 项目符号
        fill(w / 12 + h / 15, y, w * (7 + (i + slide) % 4) / 12, y + h / 30);
    }
    // 右下角：页码个数的小方块（最多 12 个）
    const int box = std::max(4, h / 24);
    for (int i = 0; i < std::min(slide, 12); ++i) {
        const int x = w - border - (i + 1) * (box + box / 2) - box / 2;
        fill(x, h - border - box * 2, x + box, h - border - box);
    }
    return payload;
}

static const char* StringOr(const cJSON* root, const char* key, const char* fallback) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(item) ? item->valuestring : fallback;
}

// {"cmd":"presenter_inject", 字段都可省：
//   "slide":3,"total":12,"title":"…","next_title":"…","notes":"…","script":"…"（"" = 无口播稿）,
//   "playing":true,"img":"pattern|none|keep"（缩略图：测试图案 / 无图 / 不动）,"orient":"auto|portrait|landscape",
//   "show":true（切到副屏视图）}
static void HandleInject(const cJSON* root, void (*reply)(const char*)) {
    const cJSON* slide_item = cJSON_GetObjectItemCaseSensitive(root, "slide");
    const cJSON* total_item = cJSON_GetObjectItemCaseSensitive(root, "total");
    const int slide = cJSON_IsNumber(slide_item) ? slide_item->valueint : 3;
    const int total = cJSON_IsNumber(total_item) ? total_item->valueint : 12;
    const cJSON* playing = cJSON_GetObjectItemCaseSensitive(root, "playing");

    cJSON* state = cJSON_CreateObject();
    if (state == nullptr) {
        ReplyStatus("presenter_inject", false, "no_memory", reply);
        return;
    }
    cJSON_AddStringToObject(state, "app", "other");
    cJSON_AddStringToObject(state, "source", "html");
    cJSON_AddBoolToObject(state, "playing", playing == nullptr || cJSON_IsTrue(playing));
    cJSON_AddNumberToObject(state, "slide", slide);
    cJSON_AddNumberToObject(state, "total", total);
    cJSON_AddStringToObject(state, "title", StringOr(root, "title", "季度复盘：增长与留存"));
    cJSON_AddStringToObject(state, "next_title", StringOr(root, "next_title", "下季度目标与资源"));
    cJSON_AddStringToObject(state, "notes", StringOr(root, "notes", "备注：强调留存提升 6 个百分点。"));
    cJSON_AddStringToObject(
        state, "script",
        StringOr(root, "script",
                 "各位好，这一页我们回顾本季度的增长。新用户比上季度多了三成，主要来自老用户推荐。\n\n"
                 "更重要的是留存：次月留存从 41% 提升到 47%，这得益于新手引导的改版。\n\n"
                 "接下来我会讲下季度的目标，以及我们需要的资源。"));
    char* json = cJSON_PrintUnformatted(state);
    cJSON_Delete(state);
    if (json == nullptr) {
        ReplyStatus("presenter_inject", false, "no_memory", reply);
        return;
    }
    bool ok = RemoteServiceInjectPresenter(remote::kTypeHello, "{\"ver\":1,\"name\":\"Inject\"}");  // HELLO：伴侣程序在线
    ok = RemoteServiceInjectPresenter(remote::kTypeState, json) && ok;                                // STATE
    cJSON_free(json);

    const char* img = StringOr(root, "img", "pattern");
    if (!std::strcmp(img, "pattern")) {
        ok = RemoteServiceInjectPresenter(remote::kTypeCurrImg, SlideBitmap(kRemoteThumbW, kRemoteThumbH, slide)) && ok;
        ok = RemoteServiceInjectPresenter(remote::kTypeNextImg, SlideBitmap(kRemoteNextW, kRemoteNextH, slide + 1)) && ok;
    } else if (!std::strcmp(img, "none")) {
        const std::string empty("\0\0\0\0", 4);  // w = h = 0：无图
        ok = RemoteServiceInjectPresenter(remote::kTypeCurrImg, empty) && ok;
        ok = RemoteServiceInjectPresenter(remote::kTypeNextImg, empty) && ok;
    }
    const char* orient = StringOr(root, "orient", nullptr);
    if (orient != nullptr) {
        // 方向会写 NVS：本任务是 PSRAM 栈，写闪存时会因缓存关闭触发断言，交给 LVGL 线程（内部 RAM 栈）去做
        const auto value = !std::strcmp(orient, "portrait")    ? RemotePresenterOrient::Portrait
                           : !std::strcmp(orient, "landscape") ? RemotePresenterOrient::Landscape
                                                                : RemotePresenterOrient::Auto;
        ScreenLvAsync([](void* arg) {
            RemoteServiceSetPresenterOrient(static_cast<RemotePresenterOrient>(reinterpret_cast<intptr_t>(arg)));
        }, reinterpret_cast<void*>(static_cast<intptr_t>(value)));
    }
    const cJSON* show = cJSON_GetObjectItemCaseSensitive(root, "show");
    if (show == nullptr || cJSON_IsTrue(show)) {
        RemoteServiceRequestPresenterView();
    }
    ReplyStatus("presenter_inject", ok, ok ? "" : "inject_failed", reply);
}

bool DevBridgeRemoteHandle(const char* name, const cJSON* root, void (*reply)(const char* json)) {
    if (!std::strcmp(name, "remote_status")) {
        ReplyStatus("remote_status", true, nullptr, reply);
    } else if (!std::strcmp(name, "presenter_inject")) {
        HandleInject(root, reply);
    } else {
        return false;
    }
    return true;
}

#else

bool DevBridgeRemoteHandle(const char*, const cJSON*, void (*)(const char*)) {
    return false;
}

#endif
