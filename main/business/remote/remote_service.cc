// 「Mac 遥控器」蓝牙服务：NimBLE 上的 HID over GATT 外设 + Metalio Presenter 副屏服务。说明见 remote_service.h。
//
// 线程模型：
//   - 工作任务 remote_ble（本文件创建，页面打开期间存在）：启停 NimBLE、处理收齐的副屏消息（JSON 解析、
//     位图解码、回 HELLO_ACK）、读写 NVS、定时更新电量与配对窗口。页面关闭且协议栈释放后任务自行退出。
//   - NimBLE 主机任务：GAP 事件与 GATT 读写回调，只做短操作（记状态、拼分片），收齐的消息交给工作任务。
//   - UI 任务：发键。发送路径持 s_tx_mutex，工作任务停协议栈前也要拿这把锁，避免向正在
//     释放的协议栈发通知。
//   - 触摸采样任务（touch_feed，约 100 Hz）：触控板原始采样直接在这里算位移并发指针报告（见「触控板」一节），
//     只 try_lock 发送锁，不阻塞采样。
#include "business/remote/remote_service.h"
#include "business/remote/remote_touchpad.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "boards/common/board/board.h"
#include "boards/common/haptics/vibration.h"
#include "business/haptics/haptic_preferences.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "infra/storage/settings.h"
#include "infra/tasks/task_create.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/bas/ble_svc_bas.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

extern "C" void ble_store_config_init(void);

static constexpr const char* kTag = "RemoteHid";
static constexpr const char* kNvsNs = "remote";
static constexpr const char* kDeviceName = "Metalio 遥控器";
static constexpr uint16_t kAppearanceHid = 0x03C0;  // Generic HID
static constexpr uint32_t kTaskStackBytes = 6 * 1024;
static constexpr int64_t kPairingWindowUs = 180LL * 1000 * 1000;
static constexpr int32_t kFastAdvMs = 30 * 1000;  // 先快速广播 30 秒，之后降到慢速（Apple 配件设计指南的做法）
static constexpr size_t kRxWriteMax = 512;
static constexpr size_t kMaxQueuedMessages = 8;

// 任务通知位
static constexpr uint32_t kEvtWake = 1u << 0;     // 重新判断要不要开协议栈
static constexpr uint32_t kEvtMessage = 1u << 1;  // 有收齐的副屏消息
static constexpr uint32_t kEvtSecured = 1u << 2;  // 链路加密完成：读主机名
static constexpr uint32_t kEvtAdvert = 1u << 3;   // 需要按新模式重新广播
static constexpr uint32_t kEvtForget = 1u << 4;   // 删除全部绑定
static constexpr uint32_t kEvtConnParams = 1u << 5;  // 重新判断连接参数（触控板开始活动 / 上次请求被拒）

// ---- 共享状态 ---------------------------------------------------------------------

static std::mutex s_mutex;  // 保护 s_task、s_status、s_presenter、s_messages、偏好
static TaskHandle_t s_task = nullptr;
static RemoteStatus s_status;
static RemotePresenterSnapshot s_presenter;
static std::deque<remote::Message> s_messages;
static bool s_prefs_loaded = false;
static remote::Preset s_preset = remote::Preset::Keynote;
static int s_countdown_pref = 0;
static RemotePresenterOrient s_orient_pref = RemotePresenterOrient::Auto;
static remote::TouchpadSpeed s_pad_speed = remote::TouchpadSpeed::Medium;
static uint32_t s_view_request = 0;  // dev_bridge 请求页面切到副屏（序号，0 = 没有）

static std::atomic<bool> s_active{false};     // 页面要求开着
static std::atomic<bool> s_suspended{false};  // 让给 Muse 配对
static std::atomic<bool> s_running{false};    // NimBLE 已启动（start 成功到 stop 完成之间）
static std::atomic<bool> s_stopping{false};
static std::mutex s_stack_mutex;  // 工作任务「判断要不要开 + 启停协议栈」整段持有；SuspendForMuse 借它等启停结束
static std::atomic<int64_t> s_pairing_until_us{0};
static std::atomic<bool> s_adv_slow{false};

// 连接状态（主机任务写，其他任务读）
static std::mutex s_tx_mutex;  // 发送与停协议栈互斥
static std::atomic<uint16_t> s_conn{BLE_HS_CONN_HANDLE_NONE};
static std::atomic<bool> s_encrypted{false};
static std::atomic<bool> s_kb_subscribed{false};
static std::atomic<bool> s_mouse_subscribed{false};
static std::atomic<bool> s_consumer_subscribed{false};
static std::atomic<bool> s_tx_subscribed{false};
static std::atomic<uint16_t> s_mtu{23};
static std::atomic<uint16_t> s_conn_itvl{0};     // 当前连接间隔（1.25 ms 单位），0 = 未知
static std::atomic<uint16_t> s_conn_latency{0};
static std::atomic<uint16_t> s_conn_timeout{0};  // 监督超时（10 ms 单位）
static ble_addr_t s_peer_addr{};  // 当前连接的对端身份地址（加密后有效）；主机任务写，工作任务读（有 kEvtSecured 同步）
static uint8_t s_own_addr_type = BLE_OWN_ADDR_RANDOM;
static uint8_t s_tx_msg_id = 0;

// 只在主机任务里用
static remote::Reassembler s_reassembler;
static uint8_t s_rx_buf[kRxWriteMax];

// GATT 属性句柄
static uint16_t s_kb_in_handle;
static uint16_t s_kb_out_handle;
static uint16_t s_mouse_in_handle;
static uint16_t s_consumer_in_handle;
static uint16_t s_presenter_tx_handle;

static void Notify(uint32_t bits);
static void StartAdvertising();

static void UpdateStatus(void (*change)(RemoteStatus&, intptr_t), intptr_t arg = 0) {
    std::lock_guard<std::mutex> lock(s_mutex);
    change(s_status, arg);
    ++s_status.sequence;
}

static int BondCount() {
    int count = 0;
    if (ble_store_util_count(BLE_STORE_OBJ_TYPE_OUR_SEC, &count) != 0) {
        return 0;
    }
    return count;
}

static bool PairingWindowOpen() {
    return esp_timer_get_time() < s_pairing_until_us.load();
}

static RemoteLinkState IdleState() {
    return PairingWindowOpen() ? RemoteLinkState::Pairing : RemoteLinkState::Advertising;
}

static void SetLinkState(RemoteLinkState state) {
    UpdateStatus([](RemoteStatus& s, intptr_t v) { s.state = static_cast<RemoteLinkState>(v); },
                 static_cast<intptr_t>(state));
}

// 静态随机地址：由蓝牙 MAC 派生（每台设备固定），最高两位为 11。与 Muse 配对用的公共地址不同。
static void DeriveStaticAddress(uint8_t out[6]) {
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_BT);
    for (int i = 0; i < 6; ++i) {
        out[i] = mac[5 - i];  // NimBLE 的地址按小端存放
    }
    out[0] ^= 0x5A;
    out[5] |= 0xC0;
}

// ---- 偏好与主机名（NVS 命名空间 remote） -----------------------------------------------

static void EnsurePrefsLoaded() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_prefs_loaded) {
        return;
    }
    Settings settings(kNvsNs);
    s_preset = remote::PresetFromInt(settings.GetInt("preset", 0));
    s_countdown_pref = std::clamp<int>(settings.GetInt("countdown", 0), 0, 4 * 3600);
    s_orient_pref = static_cast<RemotePresenterOrient>(std::clamp<int>(settings.GetInt("orient", 0), 0, 2));
    s_pad_speed = static_cast<remote::TouchpadSpeed>(std::clamp<int>(settings.GetInt("pad_speed", 1), 0, 2));
    s_status.host_name = settings.GetString("last_host", "");
    s_prefs_loaded = true;
}

static std::string HostKey(const ble_addr_t& addr) {
    char key[16];
    std::snprintf(key, sizeof(key), "h%02x%02x%02x%02x%02x%02x", addr.val[5], addr.val[4], addr.val[3], addr.val[2],
                  addr.val[1], addr.val[0]);
    return key;
}

static void SaveHostName(const ble_addr_t& addr, const std::string& name) {
    if (name.empty()) {
        return;
    }
    Settings settings(kNvsNs, true);
    settings.SetString(HostKey(addr), name);
    settings.SetString("last_host", name);
    settings.Commit();
}

static std::string LoadHostName(const ble_addr_t& addr) {
    Settings settings(kNvsNs);
    return settings.GetString(HostKey(addr), "");
}

// ---- 发送 ------------------------------------------------------------------------

// HID 报告发送统计（remote_status 调试用）
static std::mutex s_stats_mutex;
static remote::RateCounter s_tx_rate;
static uint32_t s_tx_total = 0;
static uint32_t s_tx_failed = 0;

static void CountHidReport(bool ok) {
    std::lock_guard<std::mutex> lock(s_stats_mutex);
    if (ok) {
        s_tx_rate.Add(esp_timer_get_time());
        ++s_tx_total;
    } else {
        ++s_tx_failed;
    }
}

// 持 s_tx_mutex 调用
static bool NotifyLocked(uint16_t handle, const uint8_t* data, size_t length) {
    const uint16_t conn = s_conn.load();
    if (!s_running.load() || s_stopping.load() || conn == BLE_HS_CONN_HANDLE_NONE) {
        return false;
    }
    struct os_mbuf* om = ble_hs_mbuf_from_flat(data, static_cast<uint16_t>(length));
    if (om == nullptr) {
        return false;
    }
    const int rc = ble_gatts_notify_custom(conn, handle, om);  // 无论成败都会释放 om
    if (handle != s_presenter_tx_handle) {
        CountHidReport(rc == 0);
    }
    if (rc != 0) {
        ESP_LOGW(kTag, "operation=notify handle=%u rc=%d", handle, rc);
    }
    return rc == 0;
}

static bool HidReady() {
    return s_running.load() && s_conn.load() != BLE_HS_CONN_HANDLE_NONE && s_encrypted.load();
}

static bool SendKeyStroke(const remote::KeyStroke& stroke) {
    if (stroke.key == 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(s_tx_mutex);
    if (!HidReady() || !s_kb_subscribed.load()) {
        ESP_LOGI(kTag, "operation=key result=dropped reason=not_ready");  // 加密完成前的按键直接丢弃
        return false;
    }
    uint8_t report[remote::kKeyboardReportLen];
    remote::BuildKeyboardReport(stroke.modifiers, stroke.key, report);
    if (!NotifyLocked(s_kb_in_handle, report, sizeof(report))) {
        return false;
    }
    remote::BuildKeyboardReport(0, 0, report);
    // 松开必须送到，否则 Mac 会认为键一直按着：缓冲暂满时稍等重试
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (NotifyLocked(s_kb_in_handle, report, sizeof(report))) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

bool RemoteServiceSendAction(remote::Action action) {
    return SendKeyStroke(remote::KeyFor(RemoteServiceGetPreset(), action));
}

bool RemoteServiceMouseClick() {
    std::lock_guard<std::mutex> lock(s_tx_mutex);
    if (!HidReady() || !s_mouse_subscribed.load()) {
        return false;
    }
    uint8_t report[remote::kMouseReportLen];
    remote::BuildMouseReport(1, 0, 0, 0, report);
    if (!NotifyLocked(s_mouse_in_handle, report, sizeof(report))) {
        return false;
    }
    remote::BuildMouseReport(0, 0, 0, 0, report);
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (NotifyLocked(s_mouse_in_handle, report, sizeof(report))) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

bool RemoteServiceConsumer(uint16_t usage) {
    std::lock_guard<std::mutex> lock(s_tx_mutex);
    if (!HidReady() || !s_consumer_subscribed.load()) {
        return false;
    }
    uint8_t report[remote::kConsumerReportLen];
    remote::BuildConsumerReport(usage, report);
    if (!NotifyLocked(s_consumer_in_handle, report, sizeof(report))) {
        return false;
    }
    remote::BuildConsumerReport(0, report);
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (NotifyLocked(s_consumer_in_handle, report, sizeof(report))) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

// ---- 触控板 ------------------------------------------------------------------------
//
// 采样来源：触摸采样任务的原始采样旁路（UiInputSetTouchRawHook，按住期间约 100 Hz），不经 LVGL 输入设备
// 33 ms 的读取周期。LVGL 只用来确认这次触摸确实按在触控板控件上（弹窗、快捷面板盖住时收不到 PRESSED）：
// 确认前算出的位移先攒着，确认后一并发出；确认前就抬起的轻点，确认时补发单击。
// 发送：每次采样算出位移后立即尝试发送；距上次发送不足一个连接间隔时先累加，由下一次采样合并成一个报告
// （一个连接事件里只发一条指针报告，不在控制器里排队）。采样任务里从不阻塞等待发送锁（拿不到就留到下次），
// 只有松开左键 / 单击这类必须送达的报告才会短暂等待。

static constexpr int64_t kPadIdleUs = 8LL * 1000 * 1000;  // 触控板停用这么久后放宽连接间隔
static constexpr int kPadMaxPending = 4 * 127;             // 发不出去时最多积压的位移

static std::mutex s_pad_mutex;  // 保护以下触控板状态（采样任务、UI 任务都会进来）
static remote::Touchpad s_pad;
static bool s_pad_enabled = false;
static int s_pad_x1 = 0, s_pad_y1 = 0, s_pad_x2 = -1, s_pad_y2 = -1;
static bool s_pad_tracking = false;     // 本次触摸从触控板内开始
static bool s_pad_ignore = false;       // 本次触摸从触控板外开始：到抬起前都不理
static bool s_pad_armed = false;        // LVGL 已确认按在触控板上
static bool s_pad_tap_pending = false;  // 确认前就抬起的轻点
static int s_pad_pend_dx = 0;
static int s_pad_pend_dy = 0;
static uint8_t s_pad_buttons = 0;
static bool s_pad_buttons_dirty = false;
static int64_t s_pad_last_tx_us = 0;
static int s_pad_last_x = -1;
static int s_pad_last_y = -1;
static remote::RateCounter s_pad_sample_rate;  // 送进触控板的采样数
static remote::RateCounter s_pad_move_rate;    // 其中坐标有变化的（反映触摸芯片实际的报点率）
static std::atomic<bool> s_pad_click_failed{false};
static std::atomic<int64_t> s_pad_activity_us{0};

static int64_t ConnIntervalUs() {
    const uint16_t itvl = s_conn_itvl.load();
    return itvl != 0 ? static_cast<int64_t>(itvl) * 1250 : 15000;
}

// 持 s_tx_mutex：发一条指针报告
static bool SendMouseLocked(uint8_t buttons, int dx, int dy) {
    uint8_t report[remote::kMouseReportLen];
    remote::BuildMouseReport(buttons, dx, dy, 0, report);
    return NotifyLocked(s_mouse_in_handle, report, sizeof(report));
}

// 持 s_pad_mutex：把攒着的位移 / 按键变化发出去。force = 不等连接间隔（抬起、按键变化时）
static void PadFlushLocked(int64_t now, bool force) {
    if (!s_pad_armed || (s_pad_pend_dx == 0 && s_pad_pend_dy == 0 && !s_pad_buttons_dirty)) {
        return;
    }
    if (!force && now - s_pad_last_tx_us < ConnIntervalUs() - 1000) {
        return;  // 这个连接事件已经发过一条：合并到下一次采样
    }
    std::unique_lock<std::mutex> tx(s_tx_mutex, std::try_to_lock);
    if (!tx.owns_lock()) {
        return;  // 正在发键：下一次采样再发，不阻塞采样任务
    }
    if (!HidReady() || !s_mouse_subscribed.load()) {
        s_pad_pend_dx = s_pad_pend_dy = 0;
        s_pad_buttons_dirty = false;
        return;
    }
    const int sx = std::clamp(s_pad_pend_dx, -127, 127);
    const int sy = std::clamp(s_pad_pend_dy, -127, 127);
    if (SendMouseLocked(s_pad_buttons, sx, sy)) {
        s_pad_pend_dx -= sx;
        s_pad_pend_dy -= sy;
        s_pad_buttons_dirty = false;
        s_pad_last_tx_us = now;
    } else {
        // 缓冲满：留到下次，积压有上限（宁可少走一点也不在抬手后继续漂）
        s_pad_pend_dx = std::clamp(s_pad_pend_dx, -kPadMaxPending, kPadMaxPending);
        s_pad_pend_dy = std::clamp(s_pad_pend_dy, -kPadMaxPending, kPadMaxPending);
    }
}

// 持 s_pad_mutex：按键状态必须送达（松开左键丢了 Mac 会以为一直按着）
static bool PadSendButtonsReliableLocked() {
    std::lock_guard<std::mutex> tx(s_tx_mutex);
    if (!HidReady() || !s_mouse_subscribed.load()) {
        s_pad_buttons_dirty = false;
        return false;
    }
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (SendMouseLocked(s_pad_buttons, 0, 0)) {
            s_pad_buttons_dirty = false;
            s_pad_last_tx_us = esp_timer_get_time();
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

// 持 s_pad_mutex：左键单击（按下 + 松开）
static void PadClickLocked() {
    std::lock_guard<std::mutex> tx(s_tx_mutex);
    bool ok = HidReady() && s_mouse_subscribed.load() && SendMouseLocked(1, 0, 0);
    if (ok) {
        ok = false;
        for (int attempt = 0; attempt < 5 && !ok; ++attempt) {
            ok = SendMouseLocked(0, 0, 0);
            if (!ok) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
    }
    s_pad_last_tx_us = esp_timer_get_time();
    if (!ok) {
        s_pad_click_failed.store(true);
    }
}

// 持 s_pad_mutex：本次触摸结束（抬起或被取消）
static void PadEndLocked(int64_t now, bool cancelled) {
    const remote::TouchpadStep step = cancelled ? s_pad.Cancel() : s_pad.Up(now);
    s_pad_tracking = false;
    if (!s_pad_armed) {
        // LVGL 还没确认：位移作废；轻点留着，确认时补发
        s_pad_tap_pending = step.tap && !cancelled;
        s_pad_pend_dx = s_pad_pend_dy = 0;
        s_pad_buttons = 0;
        s_pad_buttons_dirty = false;
        return;
    }
    if (step.drag_end) {
        s_pad_buttons = 0;
        s_pad_buttons_dirty = true;
    }
    if (cancelled) {
        s_pad_pend_dx = s_pad_pend_dy = 0;
    }
    PadFlushLocked(now, true);  // 剩下的整数位移（小数余量已在 Up 里丢弃）连同松键一起发
    if (s_pad_buttons_dirty) {
        PadSendButtonsReliableLocked();
    }
    s_pad_pend_dx = s_pad_pend_dy = 0;
    if (step.tap) {
        PadClickLocked();
    }
}

static void PadSample(bool pressed, int x, int y, int64_t now, bool confirmed) {
    bool wake_worker = false;
    {
        std::lock_guard<std::mutex> lock(s_pad_mutex);
        if (!pressed) {
            if (s_pad_tracking) {
                PadEndLocked(now, false);
            }
            s_pad_ignore = false;
            return;
        }
        if (s_pad_ignore) {
            return;
        }
        if (!s_pad_tracking) {
            if (!s_pad_enabled || x < s_pad_x1 || x > s_pad_x2 || y < s_pad_y1 || y > s_pad_y2) {
                s_pad_ignore = true;
                return;
            }
            s_pad_tracking = true;
            s_pad_armed = confirmed;
            s_pad_tap_pending = false;
            s_pad_pend_dx = s_pad_pend_dy = 0;
            s_pad_buttons = 0;
            s_pad_buttons_dirty = false;
            s_pad_last_x = x;
            s_pad_last_y = y;
            s_pad_sample_rate.Add(now);
            s_pad_move_rate.Add(now);
            s_pad.Down(static_cast<float>(x), static_cast<float>(y), now);
            // 刚从空闲回来：请求更短的连接间隔
            wake_worker = now - s_pad_activity_us.load() >= kPadIdleUs;
            s_pad_activity_us.store(now);
        } else {
            s_pad_sample_rate.Add(now);
            if (x != s_pad_last_x || y != s_pad_last_y) {
                s_pad_move_rate.Add(now);
                s_pad_last_x = x;
                s_pad_last_y = y;
            }
            const remote::TouchpadStep step = s_pad.Move(static_cast<float>(x), static_cast<float>(y), now);
            s_pad_pend_dx += step.dx;
            s_pad_pend_dy += step.dy;
            if (step.drag_start) {
                s_pad_buttons = 1;
                s_pad_buttons_dirty = true;
                HapticPulseIfEnabled();  // 长按到时轻振：已按住左键，可以拖了
            }
            s_pad_activity_us.store(now);
            PadFlushLocked(now, step.drag_start);
        }
    }
    if (wake_worker) {
        Notify(kEvtConnParams);
    }
}

void RemoteServicePadRawSample(bool pressed, int x, int y, int64_t time_us) {
    PadSample(pressed, x, y, time_us, false);
}

void RemoteServicePadSetArea(bool enabled, int x1, int y1, int x2, int y2) {
    const remote::TouchpadSpeed speed = RemoteServiceGetPadSpeed();
    std::lock_guard<std::mutex> lock(s_pad_mutex);
    if (!s_pad.Pressed()) {
        s_pad.SetParams(remote::TouchpadParamsForSpeed(speed));
    }
    if (!enabled && s_pad_tracking) {
        PadEndLocked(esp_timer_get_time(), true);
    }
    s_pad_enabled = enabled;
    s_pad_x1 = x1;
    s_pad_y1 = y1;
    s_pad_x2 = x2;
    s_pad_y2 = y2;
}

void RemoteServicePadConfirm() {
    std::lock_guard<std::mutex> lock(s_pad_mutex);
    if (s_pad_tap_pending) {
        s_pad_tap_pending = false;
        s_pad_armed = true;
        PadClickLocked();
        return;
    }
    if (s_pad_tracking && !s_pad_armed) {
        s_pad_armed = true;
        PadFlushLocked(esp_timer_get_time(), true);
    }
}

void RemoteServicePadLvglSample(bool pressed, int x, int y) {
    PadSample(pressed, x, y, esp_timer_get_time(), true);
}

bool RemoteServicePadTakeClickFailed() {
    return s_pad_click_failed.exchange(false);
}

// 副屏 TX：按 ATT MTU 分片发通知（伴侣程序订阅后才发）
static bool SendPresenter(uint8_t type, const std::string& payload) {
    std::lock_guard<std::mutex> lock(s_tx_mutex);
    if (!HidReady() || !s_tx_subscribed.load()) {
        return false;
    }
    const size_t max_frame = std::max<size_t>(s_mtu.load(), 23) - 3;
    bool ok = true;
    const uint8_t msg_id = s_tx_msg_id++;
    remote::BuildFrames(type, msg_id, reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), max_frame,
                        [&](const uint8_t* frame, size_t length) {
                            if (!ok) {
                                return;
                            }
                            for (int attempt = 0; attempt < 10; ++attempt) {
                                if (NotifyLocked(s_presenter_tx_handle, frame, length)) {
                                    return;
                                }
                                vTaskDelay(pdMS_TO_TICKS(10));
                            }
                            ok = false;
                        });
    return ok;
}

bool RemoteServiceSendCompanionCmd(const std::string& json) {
    bool companion;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        companion = s_status.companion;
    }
    return companion && !json.empty() && SendPresenter(remote::kTypeCmd, json);
}

// ---- GATT 表 ---------------------------------------------------------------------

static const ble_uuid16_t kHidSvcUuid = BLE_UUID16_INIT(0x1812);
static const ble_uuid16_t kHidInfoUuid = BLE_UUID16_INIT(0x2A4A);
static const ble_uuid16_t kReportMapUuid = BLE_UUID16_INIT(0x2A4B);
static const ble_uuid16_t kHidControlUuid = BLE_UUID16_INIT(0x2A4C);
static const ble_uuid16_t kReportUuid = BLE_UUID16_INIT(0x2A4D);
static const ble_uuid16_t kProtocolModeUuid = BLE_UUID16_INIT(0x2A4E);
static const ble_uuid16_t kReportRefUuid = BLE_UUID16_INIT(0x2908);
static const ble_uuid16_t kDisSvcUuid = BLE_UUID16_INIT(0x180A);
static const ble_uuid16_t kManufacturerUuid = BLE_UUID16_INIT(0x2A29);
static const ble_uuid16_t kPnpIdUuid = BLE_UUID16_INIT(0x2A50);

// Metalio Presenter：6d6c0001-6d65-7461-6c69-6f2d70726573（按小端写）
#define PRESENTER_UUID(b12, b13) \
    BLE_UUID128_INIT(0x73, 0x65, 0x72, 0x70, 0x2d, 0x6f, 0x69, 0x6c, 0x61, 0x74, 0x65, 0x6d, b12, b13, 0x6c, 0x6d)
static const ble_uuid128_t kPresenterSvcUuid = PRESENTER_UUID(0x01, 0x00);
static const ble_uuid128_t kPresenterRxUuid = PRESENTER_UUID(0x02, 0x00);
static const ble_uuid128_t kPresenterTxUuid = PRESENTER_UUID(0x03, 0x00);

// 描述符 / 特征的 arg：报告引用 {ID, 类型}
struct ReportRef {
    uint8_t id;
    uint8_t type;  // 1 输入、2 输出
};
static const ReportRef kRefKbIn = {remote::kReportIdKeyboard, 1};
static const ReportRef kRefKbOut = {remote::kReportIdKeyboard, 2};
static const ReportRef kRefMouseIn = {remote::kReportIdMouse, 1};
static const ReportRef kRefConsumerIn = {remote::kReportIdConsumer, 1};

static int Append(struct ble_gatt_access_ctxt* ctxt, const void* data, size_t length) {
    return os_mbuf_append(ctxt->om, data, static_cast<uint16_t>(length)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int HidInfoAccess(uint16_t, uint16_t, struct ble_gatt_access_ctxt* ctxt, void*) {
    uint8_t info[remote::kHidInfoLen];
    remote::BuildHidInfo(info);  // bcdHID 1.11、国家码 33（美国 / ANSI）、可远程唤醒 | 可正常连接
    return ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR ? Append(ctxt, info, sizeof(info)) : BLE_ATT_ERR_READ_NOT_PERMITTED;
}

static int ReportMapAccess(uint16_t, uint16_t, struct ble_gatt_access_ctxt* ctxt, void*) {
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_READ_NOT_PERMITTED;
    }
    size_t length = 0;
    const uint8_t* map = remote::ReportMap(&length);
    return Append(ctxt, map, length);
}

static int ControlAccess(uint16_t, uint16_t, struct ble_gatt_access_ctxt* ctxt, void*) {
    // HID 控制点（挂起 / 退出挂起）：只接受，不处理
    return ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR ? 0 : BLE_ATT_ERR_UNLIKELY;
}

static int ProtocolModeAccess(uint16_t, uint16_t, struct ble_gatt_access_ctxt* ctxt, void*) {
    static const uint8_t kReportProtocol = 0x01;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        return Append(ctxt, &kReportProtocol, 1);
    }
    return 0;  // 只支持报告协议，写入忽略
}

static int ReportAccess(uint16_t, uint16_t, struct ble_gatt_access_ctxt* ctxt, void* arg) {
    const auto* ref = static_cast<const ReportRef*>(arg);
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_DSC) {
        const uint8_t value[2] = {ref->id, ref->type};
        return Append(ctxt, value, sizeof(value));
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        static const uint8_t kZero[remote::kKeyboardReportLen] = {};
        size_t length = remote::kKeyboardReportLen;
        if (ref->id == remote::kReportIdMouse) {
            length = remote::kMouseReportLen;
        } else if (ref->id == remote::kReportIdConsumer) {
            length = remote::kConsumerReportLen;
        } else if (ref->type == 2) {
            length = 1;  // LED 输出报告
        }
        return Append(ctxt, kZero, length);
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return 0;  // Mac 写 LED（大写锁定等）：不需要
    }
    return BLE_ATT_ERR_UNLIKELY;
}

static int DisAccess(uint16_t, uint16_t, struct ble_gatt_access_ctxt* ctxt, void* arg) {
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_READ_NOT_PERMITTED;
    }
    if (arg == nullptr) {
        static const char kManufacturer[] = "Metalio";
        return Append(ctxt, kManufacturer, sizeof(kManufacturer) - 1);
    }
    // PnP ID：默认 Apple ANSI 键盘身份，macOS 不弹「键盘设置助理」（理由与副作用见 remote_proto.h）
    uint8_t pnp[remote::kPnpIdLen];
    remote::BuildPnpId(remote::kPnpIdentity, pnp);
    return Append(ctxt, pnp, sizeof(pnp));
}

// 副屏 RX 丢消息的诊断日志（主机任务）：每秒最多一条，期间被压掉的条数一并报出
static uint32_t s_rx_drops_logged = 0;
static int64_t s_rx_drop_log_us = 0;

static void LogPresenterDrops() {
    const uint32_t drops = s_reassembler.Drops();
    if (drops == s_rx_drops_logged) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (s_rx_drop_log_us != 0 && now - s_rx_drop_log_us < 1000 * 1000) {
        return;  // 限频：计数留着，下次一起报
    }
    const auto& drop = s_reassembler.LastDrop();
    ESP_LOGW(kTag, "operation=presenter_rx result=dropped type=0x%02x reason=%s idx=%u count=%u drops=%u",
             drop.type, drop.reason, drop.index, drop.count, static_cast<unsigned>(drops - s_rx_drops_logged));
    s_rx_drops_logged = drops;
    s_rx_drop_log_us = now;
}

// 副屏 RX（主机任务）：拼分片，收齐的消息交给工作任务
static int PresenterRxAccess(uint16_t, uint16_t, struct ble_gatt_access_ctxt* ctxt, void*) {
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    }
    uint16_t length = 0;
    if (OS_MBUF_PKTLEN(ctxt->om) > kRxWriteMax || ble_hs_mbuf_to_flat(ctxt->om, s_rx_buf, kRxWriteMax, &length) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    try {
        remote::Message message;
        const remote::Reassembler::Result result = s_reassembler.Feed(s_rx_buf, length, message);
        LogPresenterDrops();
        if (result == remote::Reassembler::Result::Complete) {
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                // 同类旧消息还没处理就来了新的：只留最新的
                for (auto it = s_messages.begin(); it != s_messages.end();) {
                    it = it->type == message.type ? s_messages.erase(it) : it + 1;
                }
                if (s_messages.size() >= kMaxQueuedMessages) {
                    s_messages.pop_front();
                }
                s_messages.push_back(std::move(message));
            }
            Notify(kEvtMessage);
        }
    } catch (const std::bad_alloc&) {
        s_reassembler.Reset();
        ESP_LOGW(kTag, "operation=presenter_rx result=no_memory");
    }
    return 0;
}

static int PresenterTxAccess(uint16_t, uint16_t, struct ble_gatt_access_ctxt*, void*) {
    return BLE_ATT_ERR_READ_NOT_PERMITTED;
}

// HID 特征要求加密：Mac 首次读报告映射时会触发配对。CCCD 由 NimBLE 自动添加。
#define ENC_READ (BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC)

static struct ble_gatt_dsc_def kKbInDsc[] = {
    {.uuid = &kReportRefUuid.u, .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC, .min_key_size = 0,
     .access_cb = ReportAccess, .arg = const_cast<ReportRef*>(&kRefKbIn)},
    {},
};
static struct ble_gatt_dsc_def kKbOutDsc[] = {
    {.uuid = &kReportRefUuid.u, .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC, .min_key_size = 0,
     .access_cb = ReportAccess, .arg = const_cast<ReportRef*>(&kRefKbOut)},
    {},
};
static struct ble_gatt_dsc_def kMouseInDsc[] = {
    {.uuid = &kReportRefUuid.u, .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC, .min_key_size = 0,
     .access_cb = ReportAccess, .arg = const_cast<ReportRef*>(&kRefMouseIn)},
    {},
};
static struct ble_gatt_dsc_def kConsumerInDsc[] = {
    {.uuid = &kReportRefUuid.u, .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC, .min_key_size = 0,
     .access_cb = ReportAccess, .arg = const_cast<ReportRef*>(&kRefConsumerIn)},
    {},
};

static struct ble_gatt_chr_def kHidChrs[] = {
    {.uuid = &kHidInfoUuid.u, .access_cb = HidInfoAccess, .flags = ENC_READ},
    {.uuid = &kReportMapUuid.u, .access_cb = ReportMapAccess, .flags = ENC_READ},
    {.uuid = &kHidControlUuid.u, .access_cb = ControlAccess,
     .flags = BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC},
    {.uuid = &kProtocolModeUuid.u, .access_cb = ProtocolModeAccess,
     .flags = ENC_READ | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC},
    {.uuid = &kReportUuid.u, .access_cb = ReportAccess, .arg = const_cast<ReportRef*>(&kRefKbIn),
     .descriptors = kKbInDsc, .flags = ENC_READ | BLE_GATT_CHR_F_NOTIFY, .val_handle = &s_kb_in_handle},
    {.uuid = &kReportUuid.u, .access_cb = ReportAccess, .arg = const_cast<ReportRef*>(&kRefKbOut),
     .descriptors = kKbOutDsc,
     .flags = ENC_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC,
     .val_handle = &s_kb_out_handle},
    {.uuid = &kReportUuid.u, .access_cb = ReportAccess, .arg = const_cast<ReportRef*>(&kRefMouseIn),
     .descriptors = kMouseInDsc, .flags = ENC_READ | BLE_GATT_CHR_F_NOTIFY, .val_handle = &s_mouse_in_handle},
    {.uuid = &kReportUuid.u, .access_cb = ReportAccess, .arg = const_cast<ReportRef*>(&kRefConsumerIn),
     .descriptors = kConsumerInDsc, .flags = ENC_READ | BLE_GATT_CHR_F_NOTIFY, .val_handle = &s_consumer_in_handle},
    {},
};

static void* const kPnpArg = reinterpret_cast<void*>(1);
static struct ble_gatt_chr_def kDisChrs[] = {
    {.uuid = &kManufacturerUuid.u, .access_cb = DisAccess, .arg = nullptr, .flags = BLE_GATT_CHR_F_READ},
    {.uuid = &kPnpIdUuid.u, .access_cb = DisAccess, .arg = kPnpArg, .flags = BLE_GATT_CHR_F_READ},
    {},
};

static struct ble_gatt_chr_def kPresenterChrs[] = {
    {.uuid = &kPresenterRxUuid.u, .access_cb = PresenterRxAccess,
     .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC},
    {.uuid = &kPresenterTxUuid.u, .access_cb = PresenterTxAccess, .flags = BLE_GATT_CHR_F_NOTIFY,
     .val_handle = &s_presenter_tx_handle},
    {},
};

static const struct ble_gatt_svc_def kServices[] = {
    {.type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &kDisSvcUuid.u, .characteristics = kDisChrs},
    {.type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &kHidSvcUuid.u, .characteristics = kHidChrs},
    {.type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &kPresenterSvcUuid.u, .characteristics = kPresenterChrs},
    {},
};

// ---- 连接参数 ---------------------------------------------------------------------
//
// 外设发通知只能在连接事件里发，连接间隔就是指针报告的最小间隔。触控板活动时请求短间隔
// （7.5~15 ms，被 Mac 拒绝时依次退到 11.25~15 ms、15 ms），停用 8 秒后放宽到 15~30 ms、从机延迟 4 省电。
// 从机延迟只让外设在没数据时跳过连接事件，不影响上行通知；监督超时满足 Apple 配件设计指南
// （间隔上限 × (延迟 + 1) × 3 < 超时，2~6 秒）。请求在工作任务里发，结果在 CONN_UPDATE 事件里看。

struct ConnProfile {
    uint16_t itvl_min;  // 1.25 ms 单位
    uint16_t itvl_max;
    uint16_t latency;
    uint16_t timeout;   // 10 ms 单位
};
static constexpr ConnProfile kFastProfiles[] = {
    {6, 12, 0, 300},   // 7.5~15 ms
    {9, 12, 0, 300},   // 11.25~15 ms（Apple 对 HID 外设允许的下限）
    {12, 12, 0, 300},  // 15 ms
};
static constexpr int kFastProfileCount = sizeof(kFastProfiles) / sizeof(kFastProfiles[0]);
static constexpr ConnProfile kIdleProfile = {12, 24, 4, 400};  // 15~30 ms、从机延迟 4、4 秒

enum ConnMode : int { kConnNone = 0, kConnFast = 1, kConnIdle = 2 };
static std::atomic<int> s_conn_applied{kConnNone};    // 最近一次成功（或放弃重试）的模式
static std::atomic<int> s_conn_requested{kConnNone};  // 正在等结果的请求；kConnNone = 没有
static std::atomic<int> s_fast_try{0};                 // 用 kFastProfiles 的第几档
static int64_t s_conn_request_us = 0;                  // 只在工作任务里用

static void ResetConnParams() {
    s_conn_itvl.store(0);
    s_conn_latency.store(0);
    s_conn_timeout.store(0);
    s_conn_applied.store(kConnNone);
    s_conn_requested.store(kConnNone);
    s_fast_try.store(0);
}

static void ReadConnParams(uint16_t conn) {
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn, &desc) == 0) {
        s_conn_itvl.store(desc.conn_itvl);
        s_conn_latency.store(desc.conn_latency);
        s_conn_timeout.store(desc.supervision_timeout);
    }
}

// 工作任务：按触控板活动决定要快还是要省电，需要时发起更新
static void UpdateConnParams(int64_t now) {
    const uint16_t conn = s_conn.load();
    if (conn == BLE_HS_CONN_HANDLE_NONE || !s_encrypted.load()) {
        return;
    }
    if (s_conn_requested.load() != kConnNone && now - s_conn_request_us < 3LL * 1000 * 1000) {
        return;  // 上一个请求还没结果（一般几个连接事件就有）
    }
    const int want = now - s_pad_activity_us.load() < kPadIdleUs ? kConnFast : kConnIdle;
    if (want == s_conn_applied.load()) {
        return;
    }
    const ConnProfile& p = want == kConnFast ? kFastProfiles[std::min(s_fast_try.load(), kFastProfileCount - 1)]
                                             : kIdleProfile;
    struct ble_gap_upd_params params = {};
    params.itvl_min = p.itvl_min;
    params.itvl_max = p.itvl_max;
    params.latency = p.latency;
    params.supervision_timeout = p.timeout;
    const int rc = ble_gap_update_params(conn, &params);
    s_conn_request_us = now;
    s_conn_requested.store(rc == 0 ? want : kConnNone);
    ESP_LOGI(kTag, "operation=conn_params_request mode=%s itvl=%u-%u latency=%u rc=%d",
             want == kConnFast ? "fast" : "idle", p.itvl_min, p.itvl_max, p.latency, rc);
}

// 主机任务：CONN_UPDATE 事件
static void OnConnUpdate(uint16_t conn, int status) {
    ReadConnParams(conn);
    const int requested = s_conn_requested.exchange(kConnNone);
    if (status == 0) {
        if (requested != kConnNone) {
            s_conn_applied.store(requested);
        }
    } else if (requested == kConnFast && s_fast_try.load() + 1 < kFastProfileCount) {
        s_fast_try.fetch_add(1);  // Mac 不接受：退一档再试
        Notify(kEvtConnParams);
    } else if (requested != kConnNone) {
        s_conn_applied.store(requested);  // 最后一档也被拒：接受 Mac 给的，不再重试
    }
    ESP_LOGI(kTag, "operation=conn_update status=%d itvl=%u latency=%u timeout=%u", status, s_conn_itvl.load(),
             s_conn_latency.load(), s_conn_timeout.load());
}

// ---- 广播与 GAP（主机任务） -----------------------------------------------------------

static int GapEvent(struct ble_gap_event* event, void* arg);

static void StartAdvertising() {
    if (!s_running.load() || s_stopping.load() || !ble_hs_synced() || s_conn.load() != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    if (ble_gap_adv_active()) {
        ble_gap_adv_stop();
    }
    const int bonds = BondCount();
    if (bonds == 0 && !PairingWindowOpen()) {
        // 还没有任何绑定：直接进入可发现，方便第一次使用
        s_pairing_until_us.store(esp_timer_get_time() + kPairingWindowUs);
    }
    const bool discoverable = PairingWindowOpen();

    struct ble_hs_adv_fields fields = {};
    fields.flags = BLE_HS_ADV_F_BREDR_UNSUP | (discoverable ? BLE_HS_ADV_F_DISC_GEN : 0);
    fields.appearance = kAppearanceHid;
    fields.appearance_is_present = 1;
    static const ble_uuid16_t kAdvUuids[] = {BLE_UUID16_INIT(0x1812)};
    fields.uuids16 = kAdvUuids;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 0;
    // 副屏服务 UUID 也放进广播（网页蓝牙 requestDevice 按它或「Metalio」名称前缀过滤）：
    // 标志 3 + 外观 4 + 16 位 UUID 4 + 128 位 UUID 18 = 29 字节，不超过 31
    fields.uuids128 = &kPresenterSvcUuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 0;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc == 0) {
        struct ble_hs_adv_fields rsp = {};
        rsp.name = reinterpret_cast<const uint8_t*>(kDeviceName);
        rsp.name_len = static_cast<uint8_t>(std::strlen(kDeviceName));
        rsp.name_is_complete = 1;
        rc = ble_gap_adv_rsp_set_fields(&rsp);
    }
    if (rc == 0) {
        struct ble_gap_adv_params params = {};
        params.conn_mode = BLE_GAP_CONN_MODE_UND;
        params.disc_mode = discoverable ? BLE_GAP_DISC_MODE_GEN : BLE_GAP_DISC_MODE_NON;
        const bool slow = s_adv_slow.load();
        // 快速 20~30 ms 持续 30 秒，之后 211.25 ms（0.625 ms 单位）
        params.itvl_min = slow ? 338 : 32;
        params.itvl_max = slow ? 338 : 48;
        rc = ble_gap_adv_start(s_own_addr_type, nullptr, slow ? BLE_HS_FOREVER : kFastAdvMs, &params, GapEvent,
                               nullptr);
    }
    if (rc != 0) {
        ESP_LOGE(kTag, "operation=advertise result=failed rc=%d", rc);
        return;
    }
    UpdateStatus(
        [](RemoteStatus& s, intptr_t v) {
            s.state = v & 1 ? RemoteLinkState::Pairing : RemoteLinkState::Advertising;
            s.pairing_window = v & 1;
            s.bonded = static_cast<int>(v >> 1);
        },
        (discoverable ? 1 : 0) | (bonds << 1));
    ESP_LOGI(kTag, "operation=advertise discoverable=%d slow=%d bonds=%d", discoverable, s_adv_slow.load(), bonds);
}

static void OnConnected(uint16_t conn) {
    s_conn.store(conn);
    s_encrypted.store(false);
    s_kb_subscribed.store(false);
    s_mouse_subscribed.store(false);
    s_consumer_subscribed.store(false);
    s_tx_subscribed.store(false);
    s_mtu.store(23);
    ResetConnParams();
    ReadConnParams(conn);
    s_reassembler.Reset();
    SetLinkState(RemoteLinkState::Connected);
    // 外设主动请求加密：已绑定的 Mac 会立即用存好的密钥加密，减少回连后按键被丢的窗口
    const int rc = ble_gap_security_initiate(conn);
    ESP_LOGI(kTag, "operation=connected conn=%u security_rc=%d", conn, rc);
}

static void OnDisconnected(int reason) {
    s_conn.store(BLE_HS_CONN_HANDLE_NONE);
    ResetConnParams();
    s_encrypted.store(false);
    s_kb_subscribed.store(false);
    s_mouse_subscribed.store(false);
    s_consumer_subscribed.store(false);
    s_tx_subscribed.store(false);
    s_reassembler.Reset();
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_messages.clear();
        s_status.companion = false;
        s_status.state = IdleState();
        ++s_status.sequence;
    }
    ESP_LOGI(kTag, "operation=disconnected reason=0x%x", reason);
    s_adv_slow.store(false);
    StartAdvertising();
}

static void OnEncrypted(uint16_t conn) {
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn, &desc) != 0 || !desc.sec_state.encrypted) {
        return;
    }
    if (!desc.sec_state.bonded && !PairingWindowOpen()) {
        // 不是用已存的绑定加密的（即新配对），又不在配对窗口内：断开。只允许用户在设备上点了
        // 「配对新设备」后的 3 分钟内配对；配对完成事件里还会再查一次（见 GapEvent）。
        ESP_LOGW(kTag, "operation=encrypted result=reject_unbonded");
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }
    s_peer_addr = desc.peer_id_addr;
    s_encrypted.store(true);
    // 刚连上多半马上要用：先请求短间隔，触控板停用 8 秒后工作任务再放宽（见「连接参数」）
    s_pad_activity_us.store(esp_timer_get_time());
    Notify(kEvtConnParams);
    SetLinkState(s_kb_subscribed.load() ? RemoteLinkState::Ready : RemoteLinkState::Connected);
    Notify(kEvtSecured);
    ESP_LOGI(kTag, "operation=encrypted bonded=%d", desc.sec_state.bonded);
}

// 配对（新建绑定）完成
static void OnPairingComplete(uint16_t conn, int status) {
    struct ble_gap_conn_desc desc;
    if (status != 0 || ble_gap_conn_find(conn, &desc) != 0) {
        ESP_LOGW(kTag, "operation=pairing result=failed status=%d", status);
        return;
    }
    if (!PairingWindowOpen()) {
        ESP_LOGW(kTag, "operation=pairing result=reject_outside_window");
        ble_gap_unpair(&desc.peer_id_addr);
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }
    s_pairing_until_us.store(0);  // 新配对成功：关掉可发现窗口
    s_peer_addr = desc.peer_id_addr;
    UpdateStatus(
        [](RemoteStatus& s, intptr_t v) {
            s.pairing_window = false;
            s.bonded = static_cast<int>(v);
        },
        BondCount());
    Notify(kEvtSecured);
    ESP_LOGI(kTag, "operation=pairing result=ok");
}

static int GapEvent(struct ble_gap_event* event, void*) {
    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                OnConnected(event->connect.conn_handle);
            } else {
                ESP_LOGI(kTag, "operation=connect result=failed status=%d", event->connect.status);
                StartAdvertising();
            }
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            OnDisconnected(event->disconnect.reason);
            break;
        case BLE_GAP_EVENT_ADV_COMPLETE:
            // 快速广播 30 秒到时：转慢速继续等
            if (s_conn.load() == BLE_HS_CONN_HANDLE_NONE) {
                s_adv_slow.store(true);
                StartAdvertising();
            }
            break;
        case BLE_GAP_EVENT_ENC_CHANGE:
            if (event->enc_change.status == 0) {
                OnEncrypted(event->enc_change.conn_handle);
            } else {
                ESP_LOGW(kTag, "operation=encrypt result=failed status=%d", event->enc_change.status);
            }
            break;
        case BLE_GAP_EVENT_PARING_COMPLETE:
            OnPairingComplete(event->pairing_complete.conn_handle, event->pairing_complete.status);
            break;
        case BLE_GAP_EVENT_REPEAT_PAIRING: {
            // Mac 丢了绑定（「忘记设备」后重新配对）：只在配对窗口内接受，删旧绑定后重来
            if (!PairingWindowOpen()) {
                return BLE_GAP_REPEAT_PAIRING_IGNORE;
            }
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
                ble_store_util_delete_peer(&desc.peer_id_addr);
            }
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        }
        case BLE_GAP_EVENT_SUBSCRIBE: {
            const uint16_t handle = event->subscribe.attr_handle;
            const bool on = event->subscribe.cur_notify != 0;
            if (handle == s_kb_in_handle) {
                s_kb_subscribed.store(on);
                if (s_encrypted.load()) {
                    SetLinkState(on ? RemoteLinkState::Ready : RemoteLinkState::Connected);
                }
            } else if (handle == s_mouse_in_handle) {
                s_mouse_subscribed.store(on);
            } else if (handle == s_consumer_in_handle) {
                s_consumer_subscribed.store(on);
            } else if (handle == s_presenter_tx_handle) {
                s_tx_subscribed.store(on);
            }
            break;
        }
        case BLE_GAP_EVENT_MTU:
            s_mtu.store(event->mtu.value);
            ESP_LOGI(kTag, "operation=mtu value=%u", event->mtu.value);
            break;
        case BLE_GAP_EVENT_CONN_UPDATE:
            OnConnUpdate(event->conn_update.conn_handle, event->conn_update.status);
            break;
        default:
            break;
    }
    return 0;
}

static void OnSync() {
    uint8_t addr[6];
    DeriveStaticAddress(addr);
    int rc = ble_hs_id_set_rnd(addr);
    if (rc != 0) {
        ESP_LOGE(kTag, "operation=set_addr result=failed rc=%d", rc);
        return;
    }
    s_own_addr_type = BLE_OWN_ADDR_RANDOM;
    s_adv_slow.store(false);
    StartAdvertising();
}

static void OnReset(int reason) {
    ESP_LOGW(kTag, "operation=host_reset reason=%d", reason);
}

static void HostTask(void*) {
    nimble_port_run();  // 直到 nimble_port_stop()
    nimble_port_freertos_deinit();
}

// ---- 协议栈启停（工作任务） -----------------------------------------------------------

static void UpdateBattery() {
    int level = 0;
    bool charging = false;
    bool discharging = false;
    if (Board::GetInstance().GetBatteryLevel(level, charging, discharging)) {
        ble_svc_bas_battery_level_set(static_cast<uint8_t>(std::clamp(level, 0, 100)));
    }
}

static bool StartStack() {
    SetLinkState(RemoteLinkState::Starting);
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "operation=start stage=nimble_init result=%s", esp_err_to_name(err));
        SetLinkState(RemoteLinkState::Error);
        return false;
    }
    // ble_hs_cfg 是全局的，Muse 配对每次启动会整套改成它要的（不绑定）；这里设遥控器要的：
    // 绑定、Just Works（无输入输出能力）、LE 安全连接，交换 LTK 与 IRK。
    ble_hs_cfg.sync_cb = OnSync;
    ble_hs_cfg.reset_cb = OnReset;
    ble_hs_cfg.gatts_register_cb = nullptr;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;  // 绑定满了删最旧的
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_bas_init();
    int rc = ble_gatts_count_cfg(kServices);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(kServices);
    }
    if (rc == 0) {
        rc = ble_svc_gap_device_name_set(kDeviceName);
    }
    if (rc == 0) {
        rc = ble_svc_gap_device_appearance_set(kAppearanceHid);
    }
    if (rc != 0) {
        ESP_LOGE(kTag, "operation=start stage=gatt result=failed rc=%d", rc);
        nimble_port_deinit();
        SetLinkState(RemoteLinkState::Error);
        return false;
    }
    ble_store_config_init();  // 从 NVS 读入已有绑定（CONFIG_BT_NIMBLE_NVS_PERSIST）
    s_stopping.store(false);
    s_running.store(true);
    nimble_port_freertos_init(HostTask);  // 同步完成后在 OnSync 里开始广播
    ESP_LOGI(kTag, "operation=start result=ok");
    return true;
}

static void StopStack() {
    if (!s_running.load()) {
        return;
    }
    {
        // 等正在发送的 UI 调用结束；之后发送路径看到 s_stopping 直接返回
        std::lock_guard<std::mutex> lock(s_tx_mutex);
        s_stopping.store(true);
    }
    const uint16_t conn = s_conn.load();
    if (conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        vTaskDelay(pdMS_TO_TICKS(200));  // 让断开先发出去
    }
    int rc = -1;
    for (int attempt = 0; attempt < 5 && rc != 0; ++attempt) {
        rc = nimble_port_stop();
        if (rc != 0) {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
    if (rc != 0) {
        ESP_LOGE(kTag, "operation=stop result=failed rc=%d", rc);
        return;  // 保持运行状态，下一轮再试
    }
    nimble_port_deinit();
    // 绑定存储回调只给遥控器用：清掉，Muse 配对会话不会读写这些绑定
    ble_hs_cfg.store_read_cb = nullptr;
    ble_hs_cfg.store_write_cb = nullptr;
    ble_hs_cfg.store_delete_cb = nullptr;
    ble_hs_cfg.store_status_cb = nullptr;
    s_conn.store(BLE_HS_CONN_HANDLE_NONE);
    s_encrypted.store(false);
    s_kb_subscribed.store(false);
    s_mouse_subscribed.store(false);
    s_consumer_subscribed.store(false);
    s_tx_subscribed.store(false);
    ResetConnParams();
    s_reassembler.Reset();
    s_running.store(false);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_messages.clear();
        s_status.companion = false;
        s_status.pairing_window = false;
        s_status.state = s_suspended.load() ? RemoteLinkState::Suspended : RemoteLinkState::Off;
        ++s_status.sequence;
    }
    ESP_LOGI(kTag, "operation=stop result=ok");
}

// ---- 副屏消息处理（工作任务） ---------------------------------------------------------

static void HandleMessage(remote::Message& message) {
    const char* text = reinterpret_cast<const char*>(message.payload.data());
    const size_t length = message.payload.size();
    switch (message.type) {
        case remote::kTypeHello: {
            int version = 0;
            std::string name;
            if (!remote::ParseHello(text, length, version, name)) {
                ESP_LOGW(kTag, "operation=hello result=bad_json");
                return;
            }
            if (!name.empty()) {
                SaveHostName(s_peer_addr, name);
            }
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                s_status.companion = true;
                if (!name.empty()) {
                    s_status.host_name = name;
                }
                ++s_status.sequence;
            }
            const int mtu = s_mtu.load();
            const bool sent = SendPresenter(remote::kTypeHelloAck,
                                            remote::BuildHelloAck(kRemoteThumbW, kRemoteThumbH, kRemoteNextW,
                                                                  kRemoteNextH, mtu));
            ESP_LOGI(kTag, "operation=hello ver=%d ack=%d mtu=%d", version, sent, mtu);
            // 设备上设了倒计时：告诉 Mac（设备本地设置优先）
            const int countdown = RemoteServiceGetCountdownPref();
            if (countdown > 0) {
                SendPresenter(remote::kTypeCmd, remote::BuildCountdownCmd(countdown));
            }
            break;
        }
        case remote::kTypeState: {
            auto state = std::make_shared<remote::PresenterState>();
            if (!remote::ParsePresenterState(text, length, *state)) {
                ESP_LOGW(kTag, "operation=state result=bad_json bytes=%u", static_cast<unsigned>(length));
                return;
            }
            std::lock_guard<std::mutex> lock(s_mutex);
            if (s_presenter.state && *s_presenter.state == *state) {
                return;  // 内容没变：不触发重绘
            }
            s_presenter.state = std::move(state);
            ++s_presenter.state_seq;
            break;
        }
        case remote::kTypeCurrImg:
        case remote::kTypeNextImg: {
            const bool next = message.type == remote::kTypeNextImg;
            auto bitmap = std::make_shared<remote::Bitmap>();
            if (!remote::DecodeBitmap(message.payload.data(), length, next ? kRemoteNextW : kRemoteThumbW,
                                      next ? kRemoteNextH : kRemoteThumbH, *bitmap)) {
                ESP_LOGW(kTag, "operation=image type=%s result=bad_bitmap bytes=%u", next ? "next" : "curr",
                         static_cast<unsigned>(length));
                return;
            }
            ESP_LOGI(kTag, "operation=image type=%s w=%u h=%u bytes=%u", next ? "next" : "curr", bitmap->width,
                     bitmap->height, static_cast<unsigned>(length));
            std::lock_guard<std::mutex> lock(s_mutex);
            auto& slot = next ? s_presenter.next : s_presenter.current;
            if (slot && slot->width == bitmap->width && slot->height == bitmap->height && slot->l8 == bitmap->l8) {
                return;
            }
            slot = std::move(bitmap);
            ++(next ? s_presenter.next_seq : s_presenter.current_seq);
            break;
        }
        default:
            break;
    }
}

static void DrainMessages() {
    for (;;) {
        remote::Message message;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            if (s_messages.empty()) {
                return;
            }
            message = std::move(s_messages.front());
            s_messages.pop_front();
        }
        try {
            HandleMessage(message);
        } catch (const std::bad_alloc&) {
            ESP_LOGW(kTag, "operation=presenter_message type=0x%02x result=no_memory", message.type);
        }
    }
}

static void OnSecured() {
    const std::string name = LoadHostName(s_peer_addr);
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!name.empty()) {
        s_status.host_name = name;
        ++s_status.sequence;
    }
}

static void WorkerTask(void*) {
    int64_t battery_at = 0;
    bool was_pairing = false;
    for (;;) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(1000));
        {
            std::lock_guard<std::mutex> stack_lock(s_stack_mutex);
            const bool wanted = s_active.load() && !s_suspended.load();
            if (wanted && !s_running.load()) {
                StartStack();
                battery_at = 0;  // 同步后马上写一次电量
            } else if (!wanted && s_running.load()) {
                StopStack();
            }
        }
        if (s_running.load()) {
            if (bits & kEvtForget) {
                const uint16_t conn = s_conn.load();
                if (conn != BLE_HS_CONN_HANDLE_NONE) {
                    ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
                }
                const int rc = ble_store_clear();
                ESP_LOGI(kTag, "operation=forget rc=%d", rc);
                bits |= kEvtAdvert;
            }
            if (bits & kEvtSecured) {
                OnSecured();
            }
            if (bits & kEvtMessage) {
                DrainMessages();
            }
            // 配对窗口到时或被打开：按新模式重新广播
            const bool pairing = PairingWindowOpen();
            if ((bits & kEvtAdvert) || pairing != was_pairing) {
                s_adv_slow.store(false);
                StartAdvertising();
            }
            was_pairing = pairing;
            const int64_t now = esp_timer_get_time();
            UpdateConnParams(now);  // 每次醒来（至少每秒）看一次：触控板活动要快，停用后放宽
            if (ble_hs_synced() && (battery_at == 0 || now - battery_at > 60LL * 1000 * 1000)) {
                battery_at = now;
                UpdateBattery();
            }
        }
        // 页面已关、协议栈已释放：任务退出，不占内存
        std::unique_lock<std::mutex> lock(s_mutex);
        if (!s_active.load() && !s_running.load()) {
            s_task = nullptr;
            lock.unlock();
            ESP_LOGI(kTag, "operation=worker_exit stack_free=%u",
                     static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)));
            vTaskDelete(nullptr);
        }
    }
}

static void Notify(uint32_t bits) {
    TaskHandle_t task;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        task = s_task;
    }
    if (task != nullptr) {
        xTaskNotify(task, bits, eSetBits);
    }
}

// ---- 对外接口 ---------------------------------------------------------------------

void RemoteServiceSetActive(bool active) {
    EnsurePrefsLoaded();
    s_active.store(active);
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_task != nullptr) {
        xTaskNotify(s_task, kEvtWake, eSetBits);
        return;
    }
    if (!active) {
        return;
    }
    if (FirmwareCreateTask(WorkerTask, "remote_ble", kTaskStackBytes, nullptr, tskIDLE_PRIORITY + 3, &s_task,
                           tskNO_AFFINITY, 0) != pdPASS) {
        s_task = nullptr;
        s_status.state = RemoteLinkState::Error;
        ++s_status.sequence;
        ESP_LOGE(kTag, "operation=worker_create result=failed");
        return;
    }
    xTaskNotify(s_task, kEvtWake, eSetBits);
}

void RemoteServiceStartPairing() {
    s_pairing_until_us.store(esp_timer_get_time() + kPairingWindowUs);
    UpdateStatus([](RemoteStatus& s, intptr_t) {
        s.pairing_window = true;
        if (s.state == RemoteLinkState::Advertising) {
            s.state = RemoteLinkState::Pairing;
        }
    });
    Notify(kEvtAdvert);
}

void RemoteServiceForgetAll() {
    // 删绑定要在协议栈运行时做（工作任务里）；页面打开期间协议栈总是开着的
    Settings settings(kNvsNs, true);
    settings.EraseKey("last_host");
    settings.Commit();
    s_pairing_until_us.store(esp_timer_get_time() + kPairingWindowUs);
    UpdateStatus([](RemoteStatus& s, intptr_t) {
        s.bonded = 0;
        s.host_name.clear();
        s.pairing_window = true;
    });
    Notify(kEvtForget);
}

RemoteStatus RemoteServiceGetStatus() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_status;
}

RemoteDebugInfo RemoteServiceGetDebugInfo() {
    RemoteDebugInfo info;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        info.state = s_status.state;
        info.companion = s_status.companion;
        info.bonded = s_status.bonded;
    }
    info.connected = s_conn.load() != BLE_HS_CONN_HANDLE_NONE;
    info.encrypted = s_encrypted.load();
    info.kb_subscribed = s_kb_subscribed.load();
    info.mouse_subscribed = s_mouse_subscribed.load();
    info.mtu = s_mtu.load();
    info.conn_itvl_x100_ms = info.connected ? s_conn_itvl.load() * 125 : 0;
    info.conn_latency = s_conn_latency.load();
    info.conn_timeout_ms = s_conn_timeout.load() * 10;
    const int mode = s_conn_applied.load();
    info.conn_mode = mode == kConnFast ? "fast" : mode == kConnIdle ? "idle" : "none";
    info.fast_profile = s_fast_try.load();
    const int64_t now = esp_timer_get_time();
    {
        std::lock_guard<std::mutex> lock(s_stats_mutex);
        info.reports_1s = s_tx_rate.Count(now);
        info.reports_total = s_tx_total;
        info.reports_failed = s_tx_failed;
    }
    {
        std::lock_guard<std::mutex> lock(s_pad_mutex);
        info.pad_samples_1s = s_pad_sample_rate.Count(now);
        info.pad_moves_1s = s_pad_move_rate.Count(now);
        info.pad_enabled = s_pad_enabled;
        info.pad_tracking = s_pad_tracking;
        info.pad_dragging = s_pad.Dragging();
    }
    uint8_t pnp[remote::kPnpIdLen];
    remote::BuildPnpId(remote::kPnpIdentity, pnp);
    info.pnp_vid = static_cast<uint16_t>(pnp[1] | (pnp[2] << 8));
    info.pnp_pid = static_cast<uint16_t>(pnp[3] | (pnp[4] << 8));
    return info;
}

remote::Preset RemoteServiceGetPreset() {
    EnsurePrefsLoaded();
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_preset;
}

void RemoteServiceSetPreset(remote::Preset preset) {
    EnsurePrefsLoaded();
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_preset == preset) {
            return;
        }
        s_preset = preset;
    }
    Settings settings(kNvsNs, true);
    settings.SetInt("preset", static_cast<int32_t>(preset));
    settings.Commit();
}

int RemoteServiceGetCountdownPref() {
    EnsurePrefsLoaded();
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_countdown_pref;
}

void RemoteServiceSetCountdownPref(int seconds) {
    EnsurePrefsLoaded();
    seconds = std::clamp(seconds, 0, 4 * 3600);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_countdown_pref == seconds) {
            return;
        }
        s_countdown_pref = seconds;
    }
    Settings settings(kNvsNs, true);
    settings.SetInt("countdown", seconds);
    settings.Commit();
    RemoteServiceSendCompanionCmd(remote::BuildCountdownCmd(seconds));
}

RemotePresenterOrient RemoteServiceGetPresenterOrient() {
    EnsurePrefsLoaded();
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_orient_pref;
}

void RemoteServiceSetPresenterOrient(RemotePresenterOrient orient) {
    EnsurePrefsLoaded();
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_orient_pref == orient) {
            return;
        }
        s_orient_pref = orient;
    }
    Settings settings(kNvsNs, true);
    settings.SetInt("orient", static_cast<int32_t>(orient));
    settings.Commit();
}

remote::TouchpadSpeed RemoteServiceGetPadSpeed() {
    EnsurePrefsLoaded();
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_pad_speed;
}

void RemoteServiceSetPadSpeed(remote::TouchpadSpeed speed) {
    EnsurePrefsLoaded();
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_pad_speed == speed) {
            return;
        }
        s_pad_speed = speed;
    }
    {
        std::lock_guard<std::mutex> lock(s_pad_mutex);
        if (!s_pad.Pressed()) {
            s_pad.SetParams(remote::TouchpadParamsForSpeed(speed));
        }
    }
    Settings settings(kNvsNs, true);
    settings.SetInt("pad_speed", static_cast<int32_t>(speed));
    settings.Commit();
}

bool RemoteServiceInjectPresenter(uint8_t type, const std::string& payload) {
    if (type != remote::kTypeState && type != remote::kTypeCurrImg && type != remote::kTypeNextImg &&
        type != remote::kTypeHello) {
        return false;
    }
    if (type == remote::kTypeHello) {
        // 只模拟「伴侣程序已连上」，不回 HELLO_ACK
        int version = 0;
        std::string name;
        if (!remote::ParseHello(payload.data(), payload.size(), version, name)) {
            return false;
        }
        std::lock_guard<std::mutex> lock(s_mutex);
        s_status.companion = true;
        if (!name.empty()) {
            s_status.host_name = name;
        }
        ++s_status.sequence;
        return true;
    }
    remote::Message message;
    message.type = type;
    message.payload.assign(payload.begin(), payload.end());
    try {
        HandleMessage(message);
    } catch (const std::bad_alloc&) {
        return false;
    }
    return true;
}

void RemoteServiceRequestPresenterView() {
    std::lock_guard<std::mutex> lock(s_mutex);
    ++s_view_request;
}

uint32_t RemoteServicePresenterViewRequest() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_view_request;
}

RemotePresenterSnapshot RemoteServiceGetPresenter() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_presenter;
}

bool RemoteServiceSuspendForMuse(uint32_t timeout_ms) {
    s_suspended.store(true);
    Notify(kEvtWake);
    const int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000;
    for (;;) {
        {
            // 拿到这把锁时工作任务不在启停中途；之后它再判断时已能看到 s_suspended
            std::lock_guard<std::mutex> stack_lock(s_stack_mutex);
            if (!s_running.load()) {
                break;
            }
        }
        if (esp_timer_get_time() >= deadline) {
            ESP_LOGW(kTag, "operation=suspend_for_muse result=timeout");
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_task != nullptr || s_active.load()) {
            s_status.state = RemoteLinkState::Suspended;
            ++s_status.sequence;
        }
    }
    return true;
}

void RemoteServiceResumeAfterMuse() {
    s_suspended.store(false);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_status.state == RemoteLinkState::Suspended) {
            s_status.state = RemoteLinkState::Off;
            ++s_status.sequence;
        }
    }
    Notify(kEvtWake);
}

// ---- 计时提醒振动 -------------------------------------------------------------------
// 不看「震动反馈」开关：倒计时提醒是用户主动设的。强度用最强一档，振完恢复原档位。

static esp_timer_handle_t s_vibe_timer = nullptr;
static std::atomic<int> s_vibe_left{0};
static int s_vibe_on_ms = 0;
static uint8_t s_vibe_saved_level = 0;

static void OnVibeTick(void*) {
    const int left = s_vibe_left.fetch_sub(1);
    if (left <= 0) {
        s_vibe_left.store(0);
        Vibration_SetIntensity(s_vibe_saved_level);
        return;
    }
    Vibration_SetIntensity(3);
    Vibration_PulseFor(s_vibe_on_ms);
    esp_timer_start_once(s_vibe_timer, static_cast<uint64_t>(s_vibe_on_ms + 350) * 1000);
}

void RemoteServiceVibrate(int pulses, int on_ms) {
    if (pulses <= 0) {
        return;
    }
    if (s_vibe_timer == nullptr) {
        const esp_timer_create_args_t args{.callback = OnVibeTick, .arg = nullptr, .dispatch_method = ESP_TIMER_TASK,
                                           .name = "remote_vibe", .skip_unhandled_events = true};
        if (esp_timer_create(&args, &s_vibe_timer) != ESP_OK) {
            s_vibe_timer = nullptr;
            return;
        }
    }
    if (s_vibe_left.load() > 0) {
        esp_timer_stop(s_vibe_timer);  // 上一组还没振完：直接换成新的一组
    } else {
        s_vibe_saved_level = Vibration_GetIntensity();
    }
    s_vibe_on_ms = std::clamp(on_ms, 50, 2000);
    s_vibe_left.store(pulses);
    OnVibeTick(nullptr);
}
