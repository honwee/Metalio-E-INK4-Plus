#include "ui/common/runtime/dev_bridge.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "sdkconfig.h"

#if CONFIG_DISPLAY_BACKEND_EPDIY

#include <cJSON.h>
#include <driver/usb_serial_jtag.h>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <mbedtls/base64.h>
#include <memory>
#include <freertos/FreeRTOS.h>
#include "lvgl.h"
#include "boards/common/board/board.h"
#include "boards/common/input/input.h"
#include "infra/network/http/api_http.h"
#include "infra/image/image_decode.h"
#include "sysmgmt/tasks/task_executor.h"
#include "ui/common/drawing/adapter/epdiy/lv_adapter_epdiy.h"
#include "ui/common/runtime/kiosk.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "business/diagnostics/panel_vcom.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/runtime/input/vk_key_handler.h"

static const char* TAG = "DevBridge";

// 合成触摸：按下到 until_us，随后上报一次抬起。
static std::atomic<int64_t> s_touch_until_us{0};
static std::atomic<int> s_touch_x{0};
static std::atomic<int> s_touch_y{0};
static std::atomic<bool> s_awake{false};

// 全屏看图：0 无，1 解码中，2 已显示，负数为失败（-1 显示失败，-(10+n) 解码错误 n）
static std::atomic<int> s_view_state{0};
static char s_view_path[200];
static bool s_view_full, s_view_darken;

// 从网络取图：-3 网络未就绪，-4 连接失败，-5 状态码非 2xx，-6 内容为空或过大，-7 内存不足
static char s_fetch_url[300];
static std::atomic<int> s_http_status{0};
static constexpr size_t kFetchMaxBytes = 1536 * 1024;

static void FetchJob() {
    PowerNeedHold network_hold(PowerNeed::ForegroundNetwork);
    auto& board = Board::GetInstance();
    if (!board.EnsureNetworkReady(20000)) {
        s_view_state.store(-3);
        return;
    }
    auto* network = board.GetNetwork();
    auto http = network ? network->CreateHttp(0) : nullptr;
    if (!http) {
        s_view_state.store(-3);
        return;
    }
    http->SetTimeout(15000);
    http->SetKeepAlive(false);
    ApiApplyCommonHeaders(http.get());
    if (!http->Open("GET", s_fetch_url)) {
        s_view_state.store(-4);
        return;
    }
    const int status = http->GetStatusCode();
    s_http_status.store(status);
    const size_t declared = http->GetBodyLength();
    if (status < 200 || status >= 300 || declared > kFetchMaxBytes) {
        http->Close();
        s_view_state.store(status < 200 || status >= 300 ? -5 : -6);
        return;
    }
    const size_t capacity = declared ? declared : kFetchMaxBytes;
    auto* data = static_cast<uint8_t*>(heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!data) {
        http->Close();
        s_view_state.store(-7);
        return;
    }
    size_t total = 0;
    while (total < capacity) {
        const int n = http->Read(reinterpret_cast<char*>(data) + total, capacity - total);
        if (n <= 0) {
            break;
        }
        total += static_cast<size_t>(n);
    }
    http->Close();
    RasterImage image;
    ImageDecodeError error = ImageDecodeError::kNone;
    const bool decoded = total >= 8 && DecodeImageToL8(data, total, 0, 0, image, nullptr, nullptr, &error);
    heap_caps_free(data);
    if (!decoded) {
        s_view_state.store(total < 8 ? -6 : -(10 + static_cast<int>(error)));
        return;
    }
    auto* display = LvAdapterEpdiy::Instance();
    s_view_state.store(display && display->ShowFullScreenImage(image, s_view_full, s_view_darken) ? 2 : -1);
}

// 串口上传：seq 从 0 起逐块追加写入 SD 文件
static bool PutChunk(const char* path, int seq, const char* b64) {
    static uint8_t chunk[1024];
    size_t length = 0;
    if (mbedtls_base64_decode(chunk, sizeof(chunk), &length, reinterpret_cast<const unsigned char*>(b64), strlen(b64)) != 0) {
        return false;
    }
    FILE* file = fopen(path, seq == 0 ? "wb" : "ab");
    if (!file) {
        return false;
    }
    const bool ok = fwrite(chunk, 1, length, file) == length;
    return fclose(file) == 0 && ok;
}

static void ViewJob() {
    RasterImage image;
    ImageDecodeError error = ImageDecodeError::kNone;
    if (!DecodeImageFileToL8(s_view_path, 0, 0, image, nullptr, nullptr, &error)) {
        s_view_state.store(-(10 + static_cast<int>(error)));
        return;
    }
    auto* display = LvAdapterEpdiy::Instance();
    s_view_state.store(display && display->ShowFullScreenImage(image, s_view_full, s_view_darken) ? 2 : -1);
}

// 处理函数只在串口读取任务里串行执行，暂存区放静态区，避免占用该任务的小栈。
static char s_line[1100];
static uint8_t s_stage[720];

static void WriteRaw(const char* data, size_t length) {
    // 与标准日志共用输出锁，保证一行不被日志打断。
    flockfile(stdout);
    usb_serial_jtag_write_bytes(data, length, pdMS_TO_TICKS(3000));
    funlockfile(stdout);
}

static void Reply(const char* json) {
    const int n = snprintf(s_line, sizeof(s_line), "\r\n@DEV %s\r\n", json);
    if (n > 0 && static_cast<size_t>(n) < sizeof(s_line)) {
        WriteRaw(s_line, static_cast<size_t>(n));
        usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(1000));
    }
}

static void ReplyStatus(const char* cmd, bool ok, const char* detail = "") {
    char json[256];
    const char* screen = VkKey_ActiveScreen();
    snprintf(json, sizeof(json), "{\"cmd\":\"%s\",\"ok\":%s,\"screen\":\"%s\",\"detail\":\"%s\"}", cmd, ok ? "true" : "false",
             screen ? screen : "", detail);
    Reply(json);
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
    char json[200];
    snprintf(json, sizeof(json),
             "{\"cmd\":\"shot\",\"ok\":true,\"w\":%d,\"h\":%d,\"bpp\":4,\"bytes\":%u,\"ui_w\":%d,\"ui_h\":%d,\"enc\":\"rle-b64\"}", width,
             height, static_cast<unsigned>(bytes), static_cast<int>(LV_HOR_RES), static_cast<int>(LV_VER_RES));
    Reply(json);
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
    snprintf(json, sizeof(json), "{\"cmd\":\"shot_end\",\"ok\":true,\"pairs\":%u,\"sum\":%u}", static_cast<unsigned>(pairs),
             static_cast<unsigned>(sum));
    Reply(json);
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

static bool HandleLine(const char* line) {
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
        char json[256];
        const char* screen = VkKey_ActiveScreen();
        char ip[20] = "";
        esp_netif_ip_info_t info{};
        if (auto* netif = esp_netif_get_default_netif(); netif && esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr) {
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
        }
        snprintf(json, sizeof(json),
                 "{\"cmd\":\"ping\",\"ok\":true,\"fw\":\"%s\",\"screen\":\"%s\",\"ui_w\":%d,\"ui_h\":%d,\"awake\":%s,\"view\":%d,"
                 "\"ip\":\"%s\",\"http\":%d}",
                 esp_app_get_description()->version, screen ? screen : "", static_cast<int>(LV_HOR_RES),
                 static_cast<int>(LV_VER_RES), s_awake.load() ? "true" : "false", s_view_state.load(), ip, s_http_status.load());
        Reply(json);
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
    } else if (!strcmp(name, "view")) {
        // {"cmd":"view","path":"/sdcard/...","full":true,"darken":false}：全屏显示 SD 上的一张图
        const auto* path = cJSON_GetObjectItemCaseSensitive(root, "path");
        if (!cJSON_IsString(path) || strlen(path->valuestring) >= sizeof(s_view_path)) {
            ReplyStatus("view", false, "need_path");
        } else if (s_view_state.load() == 1) {
            ReplyStatus("view", false, "busy");
        } else {
            snprintf(s_view_path, sizeof(s_view_path), "%s", path->valuestring);
            s_view_full = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(root, "full"));
            s_view_darken = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "darken"));
            s_view_state.store(1);
            if (TaskExecutor::Schedule(ViewJob, TaskDomain::Image)) {
                ReplyStatus("view", true, "loading");
            } else {
                s_view_state.store(-2);
                ReplyStatus("view", false, "queue_full");
            }
        }
    } else if (!strcmp(name, "fetch")) {
        // {"cmd":"fetch","url":"http://...","full":true,"darken":false}：从网络取一张图并全屏显示
        const auto* url = cJSON_GetObjectItemCaseSensitive(root, "url");
        if (!cJSON_IsString(url) || strlen(url->valuestring) >= sizeof(s_fetch_url)) {
            ReplyStatus("fetch", false, "need_url");
        } else if (s_view_state.load() == 1) {
            ReplyStatus("fetch", false, "busy");
        } else {
            snprintf(s_fetch_url, sizeof(s_fetch_url), "%s", url->valuestring);
            s_view_full = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(root, "full"));
            s_view_darken = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "darken"));
            s_http_status.store(0);
            s_view_state.store(1);
            if (TaskExecutor::Schedule(FetchJob, TaskDomain::NetworkIo)) {
                ReplyStatus("fetch", true, "loading");
            } else {
                s_view_state.store(-2);
                ReplyStatus("fetch", false, "queue_full");
            }
        }
    } else if (!strcmp(name, "put")) {
        const auto* path = cJSON_GetObjectItemCaseSensitive(root, "path");
        const auto* seq = cJSON_GetObjectItemCaseSensitive(root, "seq");
        const auto* b64 = cJSON_GetObjectItemCaseSensitive(root, "b64");
        const bool ok = cJSON_IsString(path) && cJSON_IsNumber(seq) && cJSON_IsString(b64) &&
                        !strncmp(path->valuestring, "/sdcard/", 8) && PutChunk(path->valuestring, seq->valueint, b64->valuestring);
        char json[96];
        snprintf(json, sizeof(json), "{\"cmd\":\"put\",\"ok\":%s,\"seq\":%d}", ok ? "true" : "false", cJSON_IsNumber(seq) ? seq->valueint : -1);
        Reply(json);
    } else if (!strcmp(name, "unview")) {
        const bool ok = ScreenLvAsync([](void*) {
            if (auto* display = LvAdapterEpdiy::Instance()) {
                display->HideFullScreenImage();
            }
            s_view_state.store(0);
        });
        ReplyStatus("unview", ok);
    } else if (!strcmp(name, "kiosk")) {
        // {"cmd":"kiosk","url":"http://host:8765/device/poll?k=..."} 启动；{"cmd":"kiosk","on":false} 退出；不带参数查询
        const auto* url = cJSON_GetObjectItemCaseSensitive(root, "url");
        if (cJSON_IsString(url)) {
            KioskStart(url->valuestring);
        } else if (cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(root, "on"))) {
            KioskStop();
        }
        char json[128];
        snprintf(json, sizeof(json), "{\"cmd\":\"kiosk\",\"ok\":true,\"active\":%s,\"frames\":%d,\"status\":%d}",
                 KioskActive() ? "true" : "false", KioskFrames(), KioskLastStatus());
        Reply(json);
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
    } else {
        ReplyStatus(name, false, "unknown_cmd");
    }
    cJSON_Delete(root);
    return true;
}

void DevBridgeInit() {
    PanelVcomSetLineExtension(HandleLine);
    KioskAutoStart();
    ESP_LOGI(TAG, "dev bridge registered");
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

#else  // 其他显示后端暂不提供调试通道

void DevBridgeInit() {}

bool DevBridgeTouchOverride(int*, int*, bool*) {
    return false;
}

#endif
