#pragma once

// 「Mac 遥控器」的纯逻辑部分（不依赖 ESP-IDF / NimBLE / LVGL，主机单测直接编译）：
//   - 按键预设：Keynote / PowerPoint / 通用 三套「动作 → 键盘组合键」映射
//   - HID 报告：复合报告描述符（键盘 ID1 + 相对指针 ID2 + 消费类 ID3）与各报告组包
//   - 副屏协议（Metalio Presenter）：分片帧的拆分与重组、1bpp 位图解码
//   - 演讲计时：已用 / 剩余时间与 5 分钟、1 分钟、超时三档提醒
// 协议细节见 docs/presenter_protocol.md。

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace remote {

// ---- 按键预设 ------------------------------------------------------------------

enum class Preset : uint8_t {
    Keynote = 0,
    PowerPoint = 1,
    Generic = 2,  // 通用：PageUp/PageDown 翻页（多数翻页笔的做法），Cmd+Enter 开始（Google 幻灯片等）
    kCount
};

enum class Action : uint8_t {
    Next = 0,  // 下一页
    Prev,      // 上一页
    Black,     // 黑屏（再按一次恢复）
    Start,     // 开始放映
    Stop,      // 退出放映
    kCount
};

// HID 键盘修饰键位（报告第 0 字节）
constexpr uint8_t kModCtrl = 0x01;
constexpr uint8_t kModShift = 0x02;
constexpr uint8_t kModAlt = 0x04;  // Mac 的 Option
constexpr uint8_t kModGui = 0x08;  // Mac 的 Command

// HID 键码（Keyboard/Keypad 用途页 0x07）
constexpr uint8_t kKeyB = 0x05;
constexpr uint8_t kKeyP = 0x13;
constexpr uint8_t kKeyEnter = 0x28;
constexpr uint8_t kKeyEsc = 0x29;
constexpr uint8_t kKeySpace = 0x2C;
constexpr uint8_t kKeyPeriod = 0x37;
constexpr uint8_t kKeyF5 = 0x3E;
constexpr uint8_t kKeyPageUp = 0x4B;
constexpr uint8_t kKeyPageDown = 0x4E;
constexpr uint8_t kKeyRight = 0x4F;
constexpr uint8_t kKeyLeft = 0x50;
constexpr uint8_t kKeyDown = 0x51;
constexpr uint8_t kKeyUp = 0x52;

// 消费类用途（用途页 0x0C）
constexpr uint16_t kConsumerPlayPause = 0x00CD;
constexpr uint16_t kConsumerMute = 0x00E2;
constexpr uint16_t kConsumerVolumeUp = 0x00E9;
constexpr uint16_t kConsumerVolumeDown = 0x00EA;

struct KeyStroke {
    uint8_t modifiers = 0;
    uint8_t key = 0;
    bool operator==(const KeyStroke& other) const { return modifiers == other.modifiers && key == other.key; }
};

/** @brief 预设下某个动作对应的组合键；越界返回空组合（key 为 0）。 */
KeyStroke KeyFor(Preset preset, Action action);

/** @brief 预设的显示名（ASCII 或中文，供页面直接显示）。 */
const char* PresetName(Preset preset);

/** @brief 把持久化的整数还原成预设，非法值回落到 Keynote。 */
Preset PresetFromInt(int value);

// ---- HID 报告 ------------------------------------------------------------------

constexpr uint8_t kReportIdKeyboard = 1;
constexpr uint8_t kReportIdMouse = 2;
constexpr uint8_t kReportIdConsumer = 3;
constexpr size_t kKeyboardReportLen = 8;  // 修饰键、保留、6 个键码
constexpr size_t kMouseReportLen = 4;     // 按键、X、Y、滚轮
constexpr size_t kConsumerReportLen = 2;  // 16 位用途（小端）

/** @brief 复合 HID 报告描述符（GATT Report Map 特征值）。 */
const uint8_t* ReportMap(size_t* length);

/** @brief 键盘输入报告：一个键加修饰键；key 为 0 表示全部松开。 */
void BuildKeyboardReport(uint8_t modifiers, uint8_t key, uint8_t out[kKeyboardReportLen]);

/** @brief 相对指针报告；位移与滚轮先夹到 [-127, 127]。 */
void BuildMouseReport(uint8_t buttons, int dx, int dy, int wheel, uint8_t out[kMouseReportLen]);

/** @brief 消费类报告；usage 为 0 表示松开。 */
void BuildConsumerReport(uint16_t usage, uint8_t out[kConsumerReportLen]);

/**
 * @brief 把一次较大的指针位移拆成若干条 [-127,127] 内的报告位移。
 * @return 需要的报告条数；out 依次放 (dx, dy)
 */
size_t SplitMouseDelta(int dx, int dy, std::vector<std::pair<int, int>>& out);

// ---- 设备身份（设备信息服务 PnP ID 0x2A50、HID Information 0x2A4A） ------------------------
//
// macOS 对「不认识」的键盘（按 PnP ID 里的 VID/PID 判断，结果存在 /Library/Preferences/
// com.apple.keyboardtype.plist，键为 "PID-VID-0"）会弹「键盘设置助理」让用户按键鉴定 ANSI/ISO/JIS。
// Apple 没有公开判定机制；据社区反馈改报告描述符或 HID 国家码都不能让它跳过，系统已知列表里只有 Apple 自己的 VID/PID。
// 因此默认用 Apple 有线铝键盘 ANSI（A1243，USB 05AC:0220）的身份：
//   - 本机从不发 F1~F12，也没有 Apple 厂商页的 fn 键，所以 macOS 对 Apple 键盘的 F 键→媒体键映射不会触发；
//   - 0220 是有线 USB 型号，Linux hid-apple 只在 USB 总线上匹配它，经蓝牙连接时仍走通用 HID 驱动；
//   - Windows 不按 VID/PID 区分键盘布局。
// 改成 kPnpIdentityMetalio 会回到乐鑫 VID（macOS 会再弹助理，按一次键即可，之后记住）。
// 改身份后，已配对的主机要「忘记此设备」再重新配对，HID 属性才会重新读取。

enum class PnpIdentity : uint8_t {
    AppleAnsiKeyboard = 0,  // USB-IF 05AC:0220 v1.00
    Metalio = 1,            // USB-IF 303A:8270 v1.00（乐鑫 VID）
};
constexpr PnpIdentity kPnpIdentity = PnpIdentity::AppleAnsiKeyboard;
constexpr size_t kPnpIdLen = 7;

/** @brief PnP ID 特征值：u8 VID 来源（2 = USB-IF）、u16 VID、u16 PID、u16 版本（均小端）。 */
void BuildPnpId(PnpIdentity identity, uint8_t out[kPnpIdLen]);

// HID 国家码 33 = 美国（HID 1.11 §6.2.1）：表明是 ANSI 键位。单靠它不能跳过 macOS 键盘设置助理，
// 但与 Apple ANSI 身份一致，避免系统按国家码把键盘当成 ISO / JIS。
constexpr uint8_t kHidCountryCodeUs = 33;
constexpr size_t kHidInfoLen = 4;

/** @brief HID Information 特征值：bcdHID 1.11、国家码、标志（可远程唤醒 | 可正常连接）。 */
void BuildHidInfo(uint8_t out[kHidInfoLen]);

// ---- 副屏协议（Metalio Presenter） ------------------------------------------------

// 帧格式：u8 type, u8 msg_id, u16 index(LE), u16 count(LE), payload...
constexpr size_t kFrameHeaderLen = 6;
constexpr uint8_t kTypeState = 0x01;     // Mac→设备：UTF-8 JSON 状态
constexpr uint8_t kTypeCurrImg = 0x02;   // Mac→设备：当前页小图
constexpr uint8_t kTypeNextImg = 0x03;   // Mac→设备：下一页缩略图
constexpr uint8_t kTypeHello = 0x04;     // Mac→设备：{"ver":1,"name":"主机名"}
constexpr uint8_t kTypeCmd = 0x81;       // 设备→Mac：{"cmd":...}
constexpr uint8_t kTypeHelloAck = 0x84;  // 设备→Mac：尺寸与 MTU

/** @brief 单条消息（重组后）的大小上限：图像最大约 25 KB，状态 JSON 约 12 KB。 */
constexpr size_t kMaxMessageLen = 64 * 1024;

struct Message {
    uint8_t type = 0;
    uint8_t msg_id = 0;
    std::vector<uint8_t> payload;
};

/**
 * @brief 按 msg_id 重组分片。每种 type 各有一个进行中的消息；同类新 msg_id 到来时丢弃旧的未完成消息。
 * BLE 单连接上的写入有序，分片须按 index 0,1,2... 依次到达；乱序或缺片时整条丢弃，等下一条。
 */
class Reassembler {
   public:
    enum class Result : uint8_t {
        Partial,   // 收下了，消息还没齐
        Complete,  // 消息已齐，已放进 out
        Dropped,   // 帧不合法 / 乱序 / 超长，已丢弃（可能连带丢弃同类进行中的消息）
    };

    /** @brief 喂一个分片；Complete 时 out 为完整消息。 */
    Result Feed(const uint8_t* frame, size_t length, Message& out);

    /** @brief 丢弃所有进行中的消息（断开连接时调用）。 */
    void Reset();

    /** 最近一次整条消息被丢弃的原因（诊断日志用）。 */
    struct DropInfo {
        uint8_t type = 0;
        const char* reason = "";  // short / unknown_type / bad_index / out_of_order / superseded / too_long
        uint16_t index = 0;       // 出问题的分片序号（superseded 时为旧消息已收到的片数）
        uint16_t count = 0;       // 该消息的分片总数
    };
    /** @brief 累计丢弃次数（含被同类新消息顶掉的未完成消息）；变化时用 LastDrop() 取详情。 */
    uint32_t Drops() const { return drops_; }
    const DropInfo& LastDrop() const { return last_drop_; }

   private:
    void RecordDrop(uint8_t type, const char* reason, uint16_t index, uint16_t count);
    uint32_t drops_ = 0;
    DropInfo last_drop_;
    struct Slot {
        bool active = false;
        uint8_t msg_id = 0;
        uint16_t count = 0;
        uint16_t next = 0;
        std::vector<uint8_t> data;
    };
    Slot* SlotFor(uint8_t type);
    Slot slots_[4];  // STATE / CURR_IMG / NEXT_IMG / HELLO
};

/**
 * @brief 把一条消息切成帧，每帧不超过 max_frame 字节（通常为 ATT MTU - 3）。
 * @return 帧数；max_frame 不足以放下帧头或分片数超过 65535 时返回 0（不调用 emit）
 */
size_t BuildFrames(uint8_t type, uint8_t msg_id, const uint8_t* payload, size_t length, size_t max_frame,
                   const std::function<void(const uint8_t* frame, size_t frame_len)>& emit);

struct Bitmap {
    uint16_t width = 0;
    uint16_t height = 0;
    std::vector<uint8_t> l8;  // 每像素 1 字节灰度：0 黑、255 白（LVGL L8 格式），行优先、无填充
};

/**
 * @brief 解码 CURR_IMG / NEXT_IMG 的负载：u16 w, u16 h (LE) + 1bpp 位图（每行按字节对齐、MSB 在左、1=黑）。
 * w=h=0 表示无图（返回 true，out 为空）。尺寸与长度不符、超过上限时返回 false。
 */
bool DecodeBitmap(const uint8_t* payload, size_t length, uint16_t max_w, uint16_t max_h, Bitmap& out);

// ---- 演讲计时 ------------------------------------------------------------------

/**
 * @brief 演讲计时：开始放映起算，倒计时剩 5 分钟、剩 1 分钟、超时各提醒一次。
 * 时间一律用单调时钟（微秒），由调用方传入，便于主机测试。
 */
class TalkTimer {
   public:
    enum Alert : uint8_t { kAlertNone = 0, kAlertFiveMin = 1, kAlertOneMin = 2, kAlertOvertime = 3 };

    void Start(int64_t now_us);
    /** @brief 以过去某时刻为起点（Mac 告知的 started_at 折算成单调时钟后）。 */
    void StartAt(int64_t start_us, int64_t now_us);
    /** @brief 停止并定格在当前时间。 */
    void Stop(int64_t now_us);
    /** @brief 清零回到未开始。 */
    void Reset();
    bool Running() const { return start_us_ != 0 || stopped_elapsed_s_ >= 0; }
    bool Ticking() const { return start_us_ != 0; }

    /** @brief 倒计时总长（秒），0 = 只正计时。修改后按新总长重新判断哪些提醒已经过了。 */
    void SetCountdown(int seconds, int64_t now_us);
    int Countdown() const { return countdown_s_; }

    /** @brief 已用秒数（未开始为 0；停止后定格）。 */
    int ElapsedS(int64_t now_us) const;
    /** @brief 剩余秒数（可为负，表示超时）；没设倒计时返回 0。 */
    int RemainingS(int64_t now_us) const;
    bool Overtime(int64_t now_us) const { return countdown_s_ > 0 && Running() && RemainingS(now_us) < 0; }

    /** @brief 检查是否越过了新的提醒点；每个提醒只返回一次（同时越过多档时只报最紧急的一档）。 */
    Alert Poll(int64_t now_us);

    /**
     * @brief 显示文字：倒计时时为「剩余 mm:ss」或超时「+mm:ss」，否则为已用「mm:ss」；未开始为 "--:--"。
     * 超过 99 分钟显示 h:mm:ss。
     */
    std::string Text(int64_t now_us) const;

   private:
    void MarkPassedAlerts(int64_t now_us);
    int64_t start_us_ = 0;          // 0 = 没在走
    int stopped_elapsed_s_ = -1;    // 停止后定格的秒数；-1 = 从未开始或已清零
    int countdown_s_ = 0;
    uint8_t fired_ = 0;             // 已提醒过的档位位图
};

/** @brief 格式化秒数为 mm:ss（≥100 分钟时 h:mm:ss）；负数取绝对值。 */
std::string FormatClock(int seconds);

}  // namespace remote
