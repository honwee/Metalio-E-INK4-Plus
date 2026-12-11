#include "ui/common/runtime/kiosk.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include "sdkconfig.h"

#if CONFIG_DISPLAY_BACKEND_EPDIY

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <memory>
#include <zlib.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include "boards/common/board/board.h"
#include "boards/common/input/input.h"
#include "infra/image/image_decode.h"
#include "infra/network/http/api_http.h"
#include "infra/storage/key_bindings.h"
#include "infra/tasks/task_create.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/common/drawing/adapter/epdiy/lv_adapter_epdiy.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"

// 看板模式：设备全屏显示网关渲染的画面。循环向网关轮询（带上待发送的按键事件），
// 网关返回 200 + 整屏图表示要换画面，返回 204 表示不变。画面内容与按键含义都由网关决定。
static const char* TAG = "Kiosk";
static constexpr char kConfigPath[] = "/sdcard/metalio/e-ink/settings/mos_gateway.txt";
static constexpr size_t kMaxFrameBytes = 1536 * 1024;
static constexpr int kPollMs = 3000;

static std::atomic<bool> s_active{false};
static std::atomic<bool> s_task_started{false};
static std::atomic<bool> s_autostart{false};
static std::atomic<int> s_frames{0};
static std::atomic<int> s_last_status{0};
static char s_url[300];
static QueueHandle_t s_events;

struct KioskEvent {
    char text[24];
};
static constexpr int kMaxEventsPerPoll = 6;

static void Post(const char* text) {
    if (!s_events) {
        return;
    }
    KioskEvent event{};
    snprintf(event.text, sizeof(event.text), "%s", text);
    xQueueSend(s_events, &event, 0);
}

// 轮询连接长期保留并复用：每次重新做 TLS 握手要 2–3 秒，是按键响应慢的主因。
// 只有工作任务使用它；任何失败都丢弃重建。
static std::unique_ptr<Http> s_http;

static bool PollOnce(const char* event, bool reset, bool full_refresh) {
    const int64_t t0 = esp_timer_get_time();
    PowerNeedHold network_hold(PowerNeed::ForegroundNetwork);
    auto& board = Board::GetInstance();
    if (!board.EnsureNetworkReady(15000)) {
        s_last_status.store(-3);
        return false;
    }
    if (!s_http) {
        auto* network = board.GetNetwork();
        s_http = network ? network->CreateHttp(0) : nullptr;
        if (!s_http) {
            s_last_status.store(-3);
            return false;
        }
        s_http->SetTimeout(15000);
        s_http->SetKeepAlive(true);
        s_http->SetReceiveBufferSize(16384);
        // 不用 ApiApplyCommonHeaders：它带 Connection: close，会让连接无法复用
        s_http->SetHeader("Device-Id", ApiDeviceId());
        s_http->SetHeader("Accept", "*/*");
    }
    Http* http = s_http.get();
    char url[400];
    snprintf(url, sizeof(url), "%s%sid=%s&ev=%s&reset=%d", s_url, strchr(s_url, '?') ? "&" : "?", ApiDeviceId().c_str(), event,
             reset ? 1 : 0);
    if (!http->Open("GET", url)) {
        s_http.reset();
        s_last_status.store(-4);
        return false;
    }
    const int status = http->GetStatusCode();
    s_last_status.store(status);
    const size_t declared = http->GetBodyLength();
    const int open_ms = static_cast<int>((esp_timer_get_time() - t0) / 1000);
    if (status != 200 || declared < 8 || declared > kMaxFrameBytes) {
        if (status != 204) {
            s_http.reset();  // 204 无正文，连接可继续复用；其他情况重建
        }
        if (event[0] || open_ms > 1500) {
            ESP_LOGI(TAG, "poll status=%d open=%dms ev=%s", status, open_ms, event);
        }
        return status == 204;
    }
    auto* data = static_cast<uint8_t*>(heap_caps_malloc(declared, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    size_t total = 0;
    while (data && total < declared) {
        const int n = http->Read(reinterpret_cast<char*>(data) + total, declared - total);
        if (n <= 0) {
            break;
        }
        total += static_cast<size_t>(n);
    }
    if (!data || total != declared) {
        s_http.reset();
    }
    // 网关用 "MZ01" + 原始长度(u32 LE) + zlib 数据 压缩传输；纯文字画面能压到十分之一以下
    if (data && total == declared && total > 8 && !memcmp(data, "MZ01", 4)) {
        uint32_t raw_bytes = 0;
        memcpy(&raw_bytes, data + 4, 4);
        auto* raw = raw_bytes && raw_bytes <= kMaxFrameBytes
                        ? static_cast<uint8_t*>(heap_caps_malloc(raw_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
        uLongf out_bytes = raw_bytes;
        if (raw && uncompress(raw, &out_bytes, data + 8, total - 8) == Z_OK && out_bytes == raw_bytes) {
            heap_caps_free(data);
            data = raw;
            total = raw_bytes;
        } else {
            heap_caps_free(raw);
            total = 0;
        }
    }
    RasterImage image;
    const bool decoded = data && total >= 8 && DecodeImageToL8(data, total, 0, 0, image);
    heap_caps_free(data);
    auto* display = LvAdapterEpdiy::Instance();
    if (!decoded || !display || !s_active.load() || StandbyPresentation::IsActive()) {
        return false;
    }
    const int read_ms = static_cast<int>((esp_timer_get_time() - t0) / 1000);
    const bool shown = display->ShowFullScreenImage(image, full_refresh, false);
    ESP_LOGI(TAG, "frame bytes=%u open=%dms read=%dms shown=%dms ok=%d ev=%s", static_cast<unsigned>(declared), open_ms,
             read_ms - open_ms, static_cast<int>((esp_timer_get_time() - t0) / 1000) - read_ms, shown, event);
    if (shown) {
        s_frames.fetch_add(1);
        return true;
    }
    return false;
}

static void Worker(void*) {
    if (s_autostart.load()) {
        // 定时器已保证系统完成启动；再留一点余量后读配置
        vTaskDelay(pdMS_TO_TICKS(1500));
        FILE* file = s_active.load() ? nullptr : fopen(kConfigPath, "r");
        if (file) {
            char line[300] = "";
            if (fgets(line, sizeof(line), file)) {
                line[strcspn(line, "\r\n")] = 0;
            }
            fclose(file);
            if (line[0]) {
                KioskStart(line);
            }
        }
    }
    bool need_reset = true;
    int since_full = 0;
    for (;;) {
        if (!s_active.load()) {
            need_reset = true;
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }
        if (StandbyPresentation::IsActive()) {
            // 待机页由系统接管；唤醒后系统会重绘原界面，稍等再把看板画面盖回去
            need_reset = true;
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        KioskEvent event{};
        char events[kMaxEventsPerPoll * sizeof(event.text)] = "";
        if (need_reset) {
            vTaskDelay(pdMS_TO_TICKS(1500));
            xQueueReset(s_events);
        } else if (xQueueReceive(s_events, &event, pdMS_TO_TICKS(kPollMs)) == pdTRUE) {
            // 把积压的事件用分号拼在一起，一次上报
            size_t used = snprintf(events, sizeof(events), "%s", event.text);
            for (int i = 1; i < kMaxEventsPerPoll && xQueueReceive(s_events, &event, 0) == pdTRUE; ++i) {
                used += snprintf(events + used, sizeof(events) - used, ";%s", event.text);
            }
        }
        const int before = s_frames.load();
        const bool full = need_reset || since_full >= 12;
        if (PollOnce(events, need_reset, full)) {
            need_reset = false;
            if (s_frames.load() != before) {
                since_full = full ? 0 : since_full + 1;
            }
        } else if (!need_reset) {
            vTaskDelay(pdMS_TO_TICKS(2000));  // 网关不可达时放慢重试
        }
    }
}

static void EnsureTask() {
    if (s_task_started.exchange(true)) {
        return;
    }
    s_events = xQueueCreate(8, sizeof(KioskEvent));
    if (!s_events || FirmwareCreateTask(Worker, "kiosk", 8192, nullptr, 3, nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "task start failed");
        s_task_started.store(false);
    }
}

void KioskStart(const char* poll_url) {
    if (!poll_url || !*poll_url || strlen(poll_url) >= sizeof(s_url)) {
        return;
    }
    EnsureTask();
    if (!s_task_started.load()) {
        return;
    }
    const bool was_active = s_active.load();
    s_active.store(false);
    snprintf(s_url, sizeof(s_url), "%s", poll_url);
    if (!was_active) {
        PowerPolicy::GetInstance().Acquire(PowerNeed::StandbyInhibit);  // 看板常显：不因无操作进待机
        PowerPolicy::GetInstance().Acquire(PowerNeed::UiKeepNet);       // Wi-Fi 常连：否则空闲时被暂停，每次轮询都要重新唤起
    }
    s_active.store(true);
    ESP_LOGI(TAG, "started");
}

void KioskStop() {
    if (!s_active.exchange(false)) {
        return;
    }
    PowerPolicy::GetInstance().Release(PowerNeed::StandbyInhibit);
    PowerPolicy::GetInstance().Release(PowerNeed::UiKeepNet);
    ScreenLvAsync([](void*) {
        if (auto* display = LvAdapterEpdiy::Instance()) {
            display->HideFullScreenImage();
        }
    });
}

bool KioskActive() {
    return s_active.load();
}

int KioskFrames() {
    return s_frames.load();
}

int KioskLastStatus() {
    return s_last_status.load();
}

void KioskAutoStart() {
    // 网关轮询地址存在 SD 卡上的一行文本里（kConfigPath）；没有这个文件就保持官方界面。
    // 本函数在系统初始化早期被调用，此时 PSRAM 栈与 SD 都未就绪，不能在这里建任务；
    // 用一次性定时器推迟到开机 12 秒后再启动工作任务，由它读取配置。
    static esp_timer_handle_t timer;
    if (timer) {
        return;
    }
    const esp_timer_create_args_t args = {
        .callback = [](void*) {
            s_autostart.store(true);
            EnsureTask();
            ESP_LOGI(TAG, "autostart task %s", s_task_started.load() ? "created" : "failed");
        },
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "kiosk_boot",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&args, &timer) != ESP_OK || esp_timer_start_once(timer, 12 * 1000 * 1000) != ESP_OK) {
        ESP_LOGE(TAG, "autostart timer failed");
    }
}

bool KioskHandleKey(int key, int action) {
    if (!s_active.load() || StandbyPresentation::IsActive()) {
        return false;
    }
    const auto id = static_cast<BindingKey>(key);
    if (id == BindingKey::Power) {
        return false;  // 电源键仍归系统：短按待机，长按关机
    }
    static const char* const kNames[] = {"boot", "power", "volup", "voldown", "prev", "next", "home"};
    if (static_cast<unsigned>(key) < sizeof(kNames) / sizeof(kNames[0]) && (action == InputClick || action == InputLongPress)) {
        char text[24];
        snprintf(text, sizeof(text), "%s:%s", kNames[key], action == InputClick ? "click" : "long");
        Post(text);
        PowerPolicy::GetInstance().NotifyUserActivity();
    }
    return true;  // 看板模式下按键不再落到被盖住的官方界面
}

bool KioskHandleTouch(bool pressed, int x, int y) {
    static bool down = false;
    static int last_x = 0, last_y = 0;
    if (!s_active.load() || StandbyPresentation::IsActive()) {
        down = false;
        return false;
    }
    if (pressed) {
        if (!down) {  // 只记按下那一刻的位置（调用方传入的是本轮起点）
            last_x = x;
            last_y = y;
        }
        down = true;
    } else if (down) {
        down = false;
        char text[24];
        snprintf(text, sizeof(text), "tap:%d,%d", last_x, last_y);
        ESP_LOGI(TAG, "%s", text);
        Post(text);
    }
    return true;
}

#else

void KioskStart(const char*) {}
void KioskStop() {}
bool KioskActive() { return false; }
int KioskFrames() { return 0; }
int KioskLastStatus() { return 0; }
void KioskAutoStart() {}
bool KioskHandleKey(int, int) { return false; }
bool KioskHandleTouch(bool, int, int) { return false; }

#endif
