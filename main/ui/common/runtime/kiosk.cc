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
#include <mutex>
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

// 网关连接层：定时取数据（JSON）交给页面，并按页面要求全屏显示网关画好的一屏图。说明见 kiosk.h。
static const char* TAG = "Kiosk";
static constexpr char kConfigPath[] = "/sdcard/metalio/e-ink/settings/mos_gateway.txt";
static constexpr size_t kMaxFrameBytes = 1536 * 1024;
static constexpr int kFramePollMs = 3000;      // 图片视图：每 3 秒问一次有没有新画面
static constexpr int kDataPollMs = 5000;       // 原生页面在前台：每 5 秒取一次数据
static constexpr int kDataPollBehindMs = 30000;  // 图片视图盖着时数据取得慢一些

static std::atomic<bool> s_active{false};
static std::atomic<bool> s_image{false};
static std::atomic<bool> s_task_started{false};
static std::atomic<bool> s_autostart{false};
static std::atomic<int> s_frames{0};
static std::atomic<int> s_last_status{0};
static std::atomic<uint32_t> s_view_gen{0};
static std::mutex s_view_mutex;
static char s_view[200];
static char s_url[300];
static QueueHandle_t s_wake;
static void (*s_data_sink)(const char*, size_t);
static bool (*s_key_hook)(int, int);
static void (*s_tap_hook)(int, int);
static void (*s_on_ready)();

// 连接长期保留并复用：每次重新做 TLS 握手要 2–3 秒。只有工作任务使用它；任何失败都丢弃重建。
static std::unique_ptr<Http> s_http;

// 取一个地址。返回 HTTP 状态码或负的本地错误；200 时 *out 是 PSRAM 里的正文（末尾补 NUL，调用方释放）。
static int Fetch(const char* url, uint8_t** out, size_t* out_bytes) {
    *out = nullptr;
    *out_bytes = 0;
    PowerNeedHold network_hold(PowerNeed::ForegroundNetwork);
    auto& board = Board::GetInstance();
    if (!board.EnsureNetworkReady(15000)) {
        return -3;
    }
    if (!s_http) {
        auto* network = board.GetNetwork();
        s_http = network ? network->CreateHttp(0) : nullptr;
        if (!s_http) {
            return -3;
        }
        s_http->SetTimeout(15000);
        s_http->SetKeepAlive(true);
        s_http->SetReceiveBufferSize(16384);
        // 不用 ApiApplyCommonHeaders：它带 Connection: close，会让连接无法复用
        s_http->SetHeader("Device-Id", ApiDeviceId());
        s_http->SetHeader("Accept", "*/*");
    }
    if (!s_http->Open("GET", url)) {
        s_http.reset();
        return -4;
    }
    const int status = s_http->GetStatusCode();
    if (status != 200) {
        if (status != 204) {
            s_http.reset();  // 204 无正文，连接可继续复用；其他情况重建
        }
        return status;
    }
    const size_t declared = s_http->GetBodyLength();
    if (declared == 0 || declared > kMaxFrameBytes) {
        s_http.reset();
        return -5;
    }
    auto* data = static_cast<uint8_t*>(heap_caps_malloc(declared + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    size_t total = 0;
    while (data && total < declared) {
        const int n = s_http->Read(reinterpret_cast<char*>(data) + total, declared - total);
        if (n <= 0) {
            break;
        }
        total += static_cast<size_t>(n);
    }
    if (!data || total != declared) {
        heap_caps_free(data);
        s_http.reset();
        return -6;
    }
    data[total] = 0;
    *out = data;
    *out_bytes = total;
    return 200;
}

// 网关用 "MZ01" + 原始长度(u32 LE) + zlib 数据 压缩传输；纯文字画面能压到十分之一以下
static bool Inflate(uint8_t** data, size_t* bytes) {
    if (*bytes <= 8 || memcmp(*data, "MZ01", 4) != 0) {
        return true;
    }
    uint32_t raw_bytes = 0;
    memcpy(&raw_bytes, *data + 4, 4);
    auto* raw = raw_bytes && raw_bytes <= kMaxFrameBytes
                    ? static_cast<uint8_t*>(heap_caps_malloc(raw_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
    uLongf out_bytes = raw_bytes;
    if (!raw || uncompress(raw, &out_bytes, *data + 8, *bytes - 8) != Z_OK || out_bytes != raw_bytes) {
        heap_caps_free(raw);
        return false;
    }
    heap_caps_free(*data);
    *data = raw;
    *bytes = raw_bytes;
    return true;
}

static void HideImageAsync() {
    ScreenLvAsync([](void*) {
        if (!s_image.load()) {
            if (auto* display = LvAdapterEpdiy::Instance()) {
                display->HideFullScreenImage();
            }
        }
    });
}

static bool PollFrame(const char* view, uint32_t gen, bool reset, bool full_refresh) {
    const int64_t t0 = esp_timer_get_time();
    char url[560];
    snprintf(url, sizeof(url), "%s%sid=%s&reset=%d&%s", s_url, strchr(s_url, '?') ? "&" : "?", ApiDeviceId().c_str(), reset ? 1 : 0,
             view);
    uint8_t* data = nullptr;
    size_t total = 0;
    const int status = Fetch(url, &data, &total);
    s_last_status.store(status);
    const int open_ms = static_cast<int>((esp_timer_get_time() - t0) / 1000);
    if (status != 200) {
        if (status != 204 || open_ms > 1500) {
            ESP_LOGI(TAG, "frame status=%d %dms", status, open_ms);
        }
        return status == 204;
    }
    RasterImage image;
    const bool decoded = Inflate(&data, &total) && total >= 8 && DecodeImageToL8(data, total, 0, 0, image);
    heap_caps_free(data);
    auto* display = LvAdapterEpdiy::Instance();
    if (!decoded || !display || !s_active.load() || StandbyPresentation::IsActive() || s_view_gen.load() != gen) {
        return false;  // 画面取回来时页面已经换了视图：丢弃
    }
    const int read_ms = static_cast<int>((esp_timer_get_time() - t0) / 1000);
    const bool shown = display->ShowFullScreenImage(image, full_refresh, false);
    ESP_LOGI(TAG, "frame fetch=%dms shown=%dms ok=%d %s", read_ms, static_cast<int>((esp_timer_get_time() - t0) / 1000) - read_ms,
             shown, view);
    if (s_view_gen.load() != gen && !s_image.load()) {
        HideImageAsync();  // 显示期间页面收起了图片视图
    }
    if (shown) {
        s_frames.fetch_add(1);
    }
    return shown;
}

static void PollData(uint32_t* crc) {
    auto sink = s_data_sink;
    const char* marker = strstr(s_url, "/device/poll");
    if (!sink || !marker) {
        return;
    }
    const int64_t t0 = esp_timer_get_time();
    char url[420];
    snprintf(url, sizeof(url), "%.*s/device/data%s&id=%s&h=%08lx", static_cast<int>(marker - s_url), s_url, marker + 12,
             ApiDeviceId().c_str(), static_cast<unsigned long>(*crc));
    uint8_t* data = nullptr;
    size_t total = 0;
    const int status = Fetch(url, &data, &total);
    s_last_status.store(status);
    const int ms = static_cast<int>((esp_timer_get_time() - t0) / 1000);
    if (status == 200) {
        *crc = static_cast<uint32_t>(crc32(0L, data, total));
        ESP_LOGI(TAG, "data bytes=%u %dms", static_cast<unsigned>(total), ms);
        sink(reinterpret_cast<const char*>(data), total);
    } else if (status != 204 || ms > 1500) {
        ESP_LOGI(TAG, "data status=%d %dms", status, ms);
    }
    heap_caps_free(data);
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
    bool resumed = false;
    int since_full = 0;
    uint32_t shown_gen = 0;
    uint32_t data_crc = 0;
    int64_t last_data = 0;
    for (;;) {
        if (!s_active.load()) {
            need_reset = true;
            data_crc = 0;
            last_data = 0;
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }
        if (StandbyPresentation::IsActive()) {
            // 待机页由系统接管；唤醒后系统会重绘原界面，稍等再把图片盖回去
            need_reset = true;
            resumed = true;
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        char view[sizeof(s_view)];
        uint32_t gen;
        {
            std::lock_guard<std::mutex> lock(s_view_mutex);
            memcpy(view, s_view, sizeof(view));
            gen = s_view_gen.load();
        }
        if (view[0]) {
            if (resumed) {
                vTaskDelay(pdMS_TO_TICKS(1500));
            }
            const bool reset = need_reset || gen != shown_gen;
            const bool full = reset || since_full >= 12;
            const int before = s_frames.load();
            if (PollFrame(view, gen, reset, full)) {
                need_reset = false;
                shown_gen = gen;
                if (s_frames.load() != before) {
                    since_full = full ? 0 : since_full + 1;
                }
            }
        } else {
            need_reset = true;
        }
        resumed = false;
        const int64_t now = esp_timer_get_time();
        if (!last_data || now - last_data >= (view[0] ? kDataPollBehindMs : kDataPollMs) * 1000LL) {
            PollData(&data_crc);
            last_data = esp_timer_get_time();
        }
        uint8_t token;
        xQueueReceive(s_wake, &token, pdMS_TO_TICKS(view[0] ? kFramePollMs : 1000));
    }
}

static void EnsureTask() {
    if (s_task_started.exchange(true)) {
        return;
    }
    s_wake = xQueueCreate(1, sizeof(uint8_t));
    if (!s_wake || FirmwareCreateTask(Worker, "kiosk", 8192, nullptr, 3, nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "task start failed");
        s_task_started.store(false);
    }
}

void KioskKick() {
    if (s_wake) {
        const uint8_t token = 1;
        xQueueSend(s_wake, &token, 0);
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
        PowerPolicy::GetInstance().Acquire(PowerNeed::StandbyInhibit);  // 桌面常显：不因无操作进待机
        PowerPolicy::GetInstance().Acquire(PowerNeed::UiKeepNet);       // Wi-Fi 常连：否则空闲时被暂停，每次轮询都要重新唤起
    }
    s_active.store(true);
    ESP_LOGI(TAG, "started");
    if (!was_active) {
        ScreenLvAsync([](void*) {
            if (s_on_ready) {
                s_on_ready();
            }
        });
    }
}

void KioskStop() {
    if (!s_active.exchange(false)) {
        return;
    }
    PowerPolicy::GetInstance().Release(PowerNeed::StandbyInhibit);
    PowerPolicy::GetInstance().Release(PowerNeed::UiKeepNet);
    ScreenLvAsync([](void*) { KioskShowView(nullptr); });
}

bool KioskActive() {
    return s_active.load();
}

bool KioskImageShown() {
    return s_image.load();
}

int KioskFrames() {
    return s_frames.load();
}

int KioskLastStatus() {
    return s_last_status.load();
}

void KioskShowView(const char* query) {
    const bool on = query && *query && strlen(query) < sizeof(s_view);
    {
        std::lock_guard<std::mutex> lock(s_view_mutex);
        snprintf(s_view, sizeof(s_view), "%s", on ? query : "");
        s_view_gen.fetch_add(1);
    }
    if (s_image.exchange(on) && !on) {
        if (auto* display = LvAdapterEpdiy::Instance()) {
            display->HideFullScreenImage();
        }
    }
    KioskKick();
}

void KioskSetDataSink(void (*sink)(const char*, size_t)) {
    s_data_sink = sink;
}

void KioskSetInputHook(bool (*key)(int, int), void (*tap)(int, int)) {
    s_key_hook = key;
    s_tap_hook = tap;
}

void KioskSetOnReady(void (*on_ready)()) {
    s_on_ready = on_ready;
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
    if (!s_active.load() || !s_key_hook || StandbyPresentation::IsActive()) {
        return false;
    }
    if (static_cast<BindingKey>(key) == BindingKey::Power) {
        return false;  // 电源键仍归系统：短按待机，长按关机
    }
    const bool used = s_key_hook(key, action);
    if (used && (action == InputClick || action == InputLongPress)) {
        PowerPolicy::GetInstance().NotifyUserActivity();
    }
    return used;
}

bool KioskHandleTouch(bool pressed, int x, int y) {
    static bool down = false;
    static int last_x = 0, last_y = 0;
    if (!s_active.load() || !s_image.load() || StandbyPresentation::IsActive()) {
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
        const intptr_t packed = (static_cast<intptr_t>(last_x) << 16) | (last_y & 0xFFFF);
        ScreenLvAsync([](void* arg) {
            const auto value = reinterpret_cast<intptr_t>(arg);
            if (s_tap_hook && s_image.load()) {
                s_tap_hook(static_cast<int>(value >> 16), static_cast<int>(value & 0xFFFF));
            }
        }, reinterpret_cast<void*>(packed));
    }
    return true;  // 图片盖着时触摸不落到底下的原生页面
}

#else

void KioskStart(const char*) {}
void KioskStop() {}
bool KioskActive() { return false; }
int KioskFrames() { return 0; }
int KioskLastStatus() { return 0; }
void KioskAutoStart() {}
void KioskShowView(const char*) {}
bool KioskImageShown() { return false; }
void KioskKick() {}
void KioskSetDataSink(void (*)(const char*, size_t)) {}
void KioskSetInputHook(bool (*)(int, int), void (*)(int, int)) {}
void KioskSetOnReady(void (*)()) {}
bool KioskHandleKey(int, int) { return false; }
bool KioskHandleTouch(bool, int, int) { return false; }

#endif
