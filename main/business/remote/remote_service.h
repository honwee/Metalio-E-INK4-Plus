#pragma once

// 「Mac 遥控器」蓝牙服务：设备作为 BLE HID 外设（键盘 + 相对指针 + 消费类）连 Mac，同一连接上另有
// 自定义 GATT 服务「Metalio Presenter」接收 Mac 伴侣程序推来的演讲者副屏内容（协议见 docs/presenter_protocol.md）。
//
// 资源与仲裁：
//   - 只在遥控器页面打开期间（RemoteServiceSetActive(true)）初始化 NimBLE 并广播；离开页面、进入待机时
//     断开并释放整个协议栈，不广播、不占内存与射频。
//   - NimBLE 同时只能有一个使用者：Muse 蓝牙配对（components/muse_pair）开始前调用
//     RemoteServiceSuspendForMuse() 让出协议栈，配完调用 RemoteServiceResumeAfterMuse() 恢复。
//   - 遥控器用固定的静态随机地址（由蓝牙 MAC 派生）广播，与 Muse 配对用的公共地址不同：
//     已绑定的 Mac 不会把 Muse 配对广播当成遥控器去回连、占掉唯一的连接。
//
// 绑定与回连：绑定（LTK/IRK）由 NimBLE 存进 NVS（CONFIG_BT_NIMBLE_NVS_PERSIST）。有绑定时默认只做
// 「可连接、不可发现」的广播，Mac 重启 / 睡醒后会自己回连；「配对新设备」打开 3 分钟的可发现窗口。
// 不在配对窗口内时，陌生主机即使连上也不能新建绑定（加密完成后发现新增绑定会立即删除并断开）。
//
// 线程：所有接口可在 UI 任务调用，不阻塞（SuspendForMuse 除外，它在 Muse 配对任务里阻塞等待）。

#include <cstdint>
#include <memory>
#include <string>
#include "business/remote/remote_presenter_json.h"
#include "business/remote/remote_proto.h"
#include "business/remote/remote_touchpad.h"

enum class RemoteLinkState : uint8_t {
    Off,          // 蓝牙未开（页面未打开或已待机）
    Starting,     // 协议栈启动中
    Advertising,  // 广播中，等已绑定的 Mac 回连
    Pairing,      // 可被发现，等新的 Mac 配对
    Connected,    // 已连上，还没完成加密（此时按键会被丢弃）
    Ready,        // 已加密且 Mac 已订阅键盘报告，可以发键
    Suspended,    // 让给 Muse 配对中
    Error,        // 协议栈启动失败
};

struct RemoteStatus {
    RemoteLinkState state = RemoteLinkState::Off;
    bool pairing_window = false;  // 「配对新设备」窗口打开中
    int bonded = 0;               // 已绑定的主机数
    bool companion = false;       // Mac 伴侣程序已连上（收到 HELLO）
    std::string host_name;        // 当前 / 上次连接的主机名（来自伴侣程序 HELLO）；不知道时为空
    uint32_t sequence = 0;        // 以上任何一项变化时递增
};

/** 副屏内容快照：各项独立更新，序号用来判断哪一块变了。 */
struct RemotePresenterSnapshot {
    std::shared_ptr<const remote::PresenterState> state;
    std::shared_ptr<const remote::Bitmap> current;  // 当前页小图；空或 0 尺寸 = 无图
    std::shared_ptr<const remote::Bitmap> next;     // 下一页缩略图
    uint32_t state_seq = 0;
    uint32_t current_seq = 0;
    uint32_t next_seq = 0;
};

// 副屏图像尺寸（在 HELLO_ACK 里告诉 Mac；横竖屏布局都按这两个尺寸排）
constexpr int kRemoteThumbW = 256;  // 当前页小图
constexpr int kRemoteThumbH = 144;
constexpr int kRemoteNextW = 576;   // 下一页缩略图（主体）
constexpr int kRemoteNextH = 324;

/** @brief 遥控器页面打开 / 离开（含待机暂停与唤醒恢复）。打开时启动蓝牙，关闭时释放。 */
void RemoteServiceSetActive(bool active);

/** @brief 打开 3 分钟的可发现窗口，让新的 Mac 在蓝牙设置里看到并配对本机。 */
void RemoteServiceStartPairing();

/** @brief 删除全部已绑定的主机（Mac 端也需要「忘记此设备」）。 */
void RemoteServiceForgetAll();

RemoteStatus RemoteServiceGetStatus();

/** @brief 按当前预设发送一个动作的组合键（按下 + 松开）。未就绪（未连接 / 未加密）时丢弃并返回 false。 */
bool RemoteServiceSendAction(remote::Action action);

/** @brief 左键单击（按下 + 松开）。 */
bool RemoteServiceMouseClick();

// ---- 触控板 ----
// 低延迟路径：页面把 RemoteServicePadRawSample 设为触摸原始采样钩子（UiInputSetTouchRawHook），
// 采样任务里每次采样（约 100 Hz）直接计算位移并发 HID 报告；触控板控件收到 LVGL PRESSED 时调用
// RemoteServicePadConfirm 确认这次触摸确实落在触控板上（被弹窗等盖住时不会确认，位移与单击都不发）。
// 不支持原始采样的显示后端退回 RemoteServicePadLvglSample（由 LVGL 事件喂采样，已确认）。
// 逻辑（抖动过滤、加速、轻点、长按拖拽）见 remote_touchpad.h。

/** @brief 设置触控板区域（界面坐标，闭区间）；enabled=false 时立即结束进行中的触摸（拖拽中会松开左键）。 */
void RemoteServicePadSetArea(bool enabled, int x1, int y1, int x2, int y2);
/** @brief 触摸原始采样钩子（触摸采样任务里调用）。 */
void RemoteServicePadRawSample(bool pressed, int x, int y, int64_t time_us);
/** @brief LVGL 确认按在触控板上（UI 任务）。 */
void RemoteServicePadConfirm();
/** @brief 不支持原始采样时由 LVGL 事件喂采样（UI 任务）。 */
void RemoteServicePadLvglSample(bool pressed, int x, int y);
/** @brief 取出「单击没发出去（未连接）」标记，页面据此提示。 */
bool RemoteServicePadTakeClickFailed();

/** 调试快照（dev_bridge remote_status）。 */
struct RemoteDebugInfo {
    RemoteLinkState state = RemoteLinkState::Off;
    bool connected = false;
    bool encrypted = false;
    bool kb_subscribed = false;
    bool mouse_subscribed = false;
    bool companion = false;
    int bonded = 0;
    int mtu = 0;
    int conn_itvl_x100_ms = 0;  // 连接间隔（0.01 ms），0 = 未连接
    int conn_latency = 0;
    int conn_timeout_ms = 0;
    const char* conn_mode = "none";  // fast / idle / none
    int fast_profile = 0;             // 快速档用到第几档（被拒会退档）
    uint32_t reports_1s = 0;          // 最近 1 秒发出的 HID 报告数（键盘 + 指针 + 消费类）
    uint32_t reports_total = 0;
    uint32_t reports_failed = 0;
    uint32_t pad_samples_1s = 0;      // 最近 1 秒送进触控板的采样数
    uint32_t pad_moves_1s = 0;        // 其中坐标有变化的
    bool pad_raw = false;             // 走原始采样旁路
    bool pad_enabled = false;
    bool pad_tracking = false;
    bool pad_dragging = false;
    uint16_t pnp_vid = 0;
    uint16_t pnp_pid = 0;
};
RemoteDebugInfo RemoteServiceGetDebugInfo();

/** @brief 发送消费类按键（按下 + 松开），如 remote::kConsumerPlayPause。 */
bool RemoteServiceConsumer(uint16_t usage);

/** @brief 当前按键预设（首次调用从 NVS 读取）。 */
remote::Preset RemoteServiceGetPreset();
void RemoteServiceSetPreset(remote::Preset preset);

/** @brief 设备本地设定的倒计时（秒，0 = 跟随 Mac / 不倒计时），持久化。 */
int RemoteServiceGetCountdownPref();
/** @brief 保存本地倒计时，并在伴侣程序在线时告知 Mac（CMD countdown）。 */
void RemoteServiceSetCountdownPref(int seconds);

/** 副屏方向（遥控器设置里选，持久化）。 */
enum class RemotePresenterOrient : uint8_t { Auto = 0, Portrait = 1, Landscape = 2 };
RemotePresenterOrient RemoteServiceGetPresenterOrient();
void RemoteServiceSetPresenterOrient(RemotePresenterOrient orient);

/** @brief 触控板速度档（持久化），立即作用于下一次触摸。 */
remote::TouchpadSpeed RemoteServiceGetPadSpeed();
void RemoteServiceSetPadSpeed(remote::TouchpadSpeed speed);

/**
 * @brief 调试：把一条「Mac 发来的」副屏消息直接交给处理逻辑（不经蓝牙），用于没有 Mac 时看排版。
 *        type 为 STATE / CURR_IMG / NEXT_IMG（负载同协议）或 HELLO（只把伴侣程序标为在线）。
 */
bool RemoteServiceInjectPresenter(uint8_t type, const std::string& payload);
/** @brief 调试：请求遥控器页面切到副屏视图（页面开着时 200 ms 内生效）。 */
void RemoteServiceRequestPresenterView();
uint32_t RemoteServicePresenterViewRequest();

/** @brief 副屏内容快照。 */
RemotePresenterSnapshot RemoteServiceGetPresenter();

/** @brief 伴侣程序在线时向 Mac 发 CMD（JSON 文本）。 */
bool RemoteServiceSendCompanionCmd(const std::string& json);

/** @brief 计时提醒振动：pulses 次、每次 on_ms 毫秒（UI 任务调用，不阻塞；不受「震动反馈」开关影响）。 */
void RemoteServiceVibrate(int pulses, int on_ms);

/**
 * @brief Muse 配对开始前调用（在 Muse 配对任务里，阻塞）：断开并释放遥控器占用的 NimBLE。
 * @return 已释放（或本来就没占用）返回 true；超时返回 false（此时不要启动 Muse 配对）
 */
bool RemoteServiceSuspendForMuse(uint32_t timeout_ms);

/** @brief Muse 配对结束（协议栈已释放）后调用：页面仍打开时恢复遥控器广播。 */
void RemoteServiceResumeAfterMuse();
