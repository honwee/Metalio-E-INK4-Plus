// 「Mac 遥控器」纯逻辑实现：按键预设、HID 报告组包、副屏分片协议与演讲计时。
// 不依赖 ESP-IDF，主机单测见 tools/tests/remote。
#include "business/remote/remote_proto.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace remote {

// ---- 按键预设 ------------------------------------------------------------------
//
// 组合键来源（macOS）：
//   Keynote：播放幻灯片 ⌥⌘P；放映中 →/← 翻页、B 黑屏（任意键恢复）、Esc 退出。
//   PowerPoint for Mac：从头放映 ⇧⌘↩（从当前页为 ⌘↩）；放映中 →/←、B 黑屏、Esc 结束。
//   通用：翻页笔惯例 PageDown/PageUp 翻页、B 黑屏、Esc 退出；⌘↩ 是 Google 幻灯片在 Mac 上的「演示」，
//         PDF 阅读器 / 浏览器里的 HTML 幻灯片（reveal.js、Slidev、Marp）也都认 PageUp/PageDown 与 B。
static const KeyStroke kKeyTable[static_cast<size_t>(Preset::kCount)][static_cast<size_t>(Action::kCount)] = {
    // Next, Prev, Black, Start, Stop
    {{0, kKeyRight}, {0, kKeyLeft}, {0, kKeyB}, {kModAlt | kModGui, kKeyP}, {0, kKeyEsc}},           // Keynote
    {{0, kKeyRight}, {0, kKeyLeft}, {0, kKeyB}, {kModShift | kModGui, kKeyEnter}, {0, kKeyEsc}},     // PowerPoint
    {{0, kKeyPageDown}, {0, kKeyPageUp}, {0, kKeyB}, {kModGui, kKeyEnter}, {0, kKeyEsc}},            // 通用
};

KeyStroke KeyFor(Preset preset, Action action) {
    const auto p = static_cast<size_t>(preset);
    const auto a = static_cast<size_t>(action);
    if (p >= static_cast<size_t>(Preset::kCount) || a >= static_cast<size_t>(Action::kCount)) {
        return {};
    }
    return kKeyTable[p][a];
}

const char* PresetName(Preset preset) {
    switch (preset) {
        case Preset::Keynote:
            return "Keynote";
        case Preset::PowerPoint:
            return "PowerPoint";
        case Preset::Generic:
        default:
            return "通用";
    }
}

Preset PresetFromInt(int value) {
    if (value < 0 || value >= static_cast<int>(Preset::kCount)) {
        return Preset::Keynote;
    }
    return static_cast<Preset>(value);
}

// ---- HID 报告 ------------------------------------------------------------------

static const uint8_t kReportMap[] = {
    // 键盘（报告 ID 1）：8 位修饰键 + 保留字节 + 5 个 LED（输出）+ 6 个键码
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x06,        // Usage (Keyboard)
    0xA1, 0x01,        // Collection (Application)
    0x85, kReportIdKeyboard,
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0xE0,        //   Usage Minimum (Left Control)
    0x29, 0xE7,        //   Usage Maximum (Right GUI)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x08,        //   Report Count (8)
    0x81, 0x02,        //   Input (Data, Var, Abs)：修饰键
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x08,        //   Report Size (8)
    0x81, 0x01,        //   Input (Const)：保留
    0x95, 0x05,        //   Report Count (5)
    0x75, 0x01,        //   Report Size (1)
    0x05, 0x08,        //   Usage Page (LEDs)
    0x19, 0x01,        //   Usage Minimum (Num Lock)
    0x29, 0x05,        //   Usage Maximum (Kana)
    0x91, 0x02,        //   Output (Data, Var, Abs)：LED
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x03,        //   Report Size (3)
    0x91, 0x01,        //   Output (Const)：LED 补齐
    0x95, 0x06,        //   Report Count (6)
    0x75, 0x08,        //   Report Size (8)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x65,        //   Logical Maximum (101)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,        //   Usage Minimum (0)
    0x29, 0x65,        //   Usage Maximum (101)
    0x81, 0x00,        //   Input (Data, Array)：键码
    0xC0,              // End Collection

    // 相对指针（报告 ID 2）：3 键 + X/Y/滚轮
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x02,        // Usage (Mouse)
    0xA1, 0x01,        // Collection (Application)
    0x85, kReportIdMouse,
    0x09, 0x01,        //   Usage (Pointer)
    0xA1, 0x00,        //   Collection (Physical)
    0x05, 0x09,        //     Usage Page (Button)
    0x19, 0x01,        //     Usage Minimum (1)
    0x29, 0x03,        //     Usage Maximum (3)
    0x15, 0x00,        //     Logical Minimum (0)
    0x25, 0x01,        //     Logical Maximum (1)
    0x95, 0x03,        //     Report Count (3)
    0x75, 0x01,        //     Report Size (1)
    0x81, 0x02,        //     Input (Data, Var, Abs)：按键
    0x95, 0x01,        //     Report Count (1)
    0x75, 0x05,        //     Report Size (5)
    0x81, 0x01,        //     Input (Const)：补齐
    0x05, 0x01,        //     Usage Page (Generic Desktop)
    0x09, 0x30,        //     Usage (X)
    0x09, 0x31,        //     Usage (Y)
    0x09, 0x38,        //     Usage (Wheel)
    0x15, 0x81,        //     Logical Minimum (-127)
    0x25, 0x7F,        //     Logical Maximum (127)
    0x75, 0x08,        //     Report Size (8)
    0x95, 0x03,        //     Report Count (3)
    0x81, 0x06,        //     Input (Data, Var, Rel)
    0xC0,              //   End Collection
    0xC0,              // End Collection

    // 消费类（报告 ID 3）：一个 16 位用途
    0x05, 0x0C,        // Usage Page (Consumer)
    0x09, 0x01,        // Usage (Consumer Control)
    0xA1, 0x01,        // Collection (Application)
    0x85, kReportIdConsumer,
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xFF, 0x03,  //   Logical Maximum (1023)
    0x19, 0x00,        //   Usage Minimum (0)
    0x2A, 0xFF, 0x03,  //   Usage Maximum (1023)
    0x75, 0x10,        //   Report Size (16)
    0x95, 0x01,        //   Report Count (1)
    0x81, 0x00,        //   Input (Data, Array)
    0xC0,              // End Collection
};

const uint8_t* ReportMap(size_t* length) {
    if (length != nullptr) {
        *length = sizeof(kReportMap);
    }
    return kReportMap;
}

static int Clamp127(int value) {
    return std::clamp(value, -127, 127);
}

void BuildKeyboardReport(uint8_t modifiers, uint8_t key, uint8_t out[kKeyboardReportLen]) {
    std::fill(out, out + kKeyboardReportLen, 0);
    out[0] = modifiers;
    out[2] = key;
}

void BuildMouseReport(uint8_t buttons, int dx, int dy, int wheel, uint8_t out[kMouseReportLen]) {
    out[0] = buttons & 0x07;
    out[1] = static_cast<uint8_t>(static_cast<int8_t>(Clamp127(dx)));
    out[2] = static_cast<uint8_t>(static_cast<int8_t>(Clamp127(dy)));
    out[3] = static_cast<uint8_t>(static_cast<int8_t>(Clamp127(wheel)));
}

void BuildConsumerReport(uint16_t usage, uint8_t out[kConsumerReportLen]) {
    out[0] = static_cast<uint8_t>(usage & 0xFF);
    out[1] = static_cast<uint8_t>(usage >> 8);
}

size_t SplitMouseDelta(int dx, int dy, std::vector<std::pair<int, int>>& out) {
    out.clear();
    // 一次最多拆 16 条（约 2000 像素），再大的位移是异常采样，丢掉剩余部分
    while ((dx != 0 || dy != 0) && out.size() < 16) {
        const int sx = Clamp127(dx);
        const int sy = Clamp127(dy);
        out.emplace_back(sx, sy);
        dx -= sx;
        dy -= sy;
    }
    return out.size();
}

// ---- 设备身份 ------------------------------------------------------------------

void BuildPnpId(PnpIdentity identity, uint8_t out[kPnpIdLen]) {
    uint16_t vid = 0x05AC;  // Apple
    uint16_t pid = 0x0220;  // Apple Keyboard（铝制有线，ANSI，A1243）
    if (identity == PnpIdentity::Metalio) {
        vid = 0x303A;  // Espressif
        pid = 0x8270;
    }
    const uint16_t version = 0x0100;
    out[0] = 0x02;  // VID 来源：USB-IF
    out[1] = static_cast<uint8_t>(vid & 0xFF);
    out[2] = static_cast<uint8_t>(vid >> 8);
    out[3] = static_cast<uint8_t>(pid & 0xFF);
    out[4] = static_cast<uint8_t>(pid >> 8);
    out[5] = static_cast<uint8_t>(version & 0xFF);
    out[6] = static_cast<uint8_t>(version >> 8);
}

void BuildHidInfo(uint8_t out[kHidInfoLen]) {
    out[0] = 0x11;  // bcdHID 1.11（小端）
    out[1] = 0x01;
    out[2] = kHidCountryCodeUs;
    out[3] = 0x03;  // 可远程唤醒 | 可正常连接
}

// ---- 副屏协议 ------------------------------------------------------------------

static uint16_t ReadU16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

static void WriteU16(uint8_t* p, uint16_t value) {
    p[0] = static_cast<uint8_t>(value & 0xFF);
    p[1] = static_cast<uint8_t>(value >> 8);
}

Reassembler::Slot* Reassembler::SlotFor(uint8_t type) {
    switch (type) {
        case kTypeState:
            return &slots_[0];
        case kTypeCurrImg:
            return &slots_[1];
        case kTypeNextImg:
            return &slots_[2];
        case kTypeHello:
            return &slots_[3];
        default:
            return nullptr;
    }
}

void Reassembler::RecordDrop(uint8_t type, const char* reason, uint16_t index, uint16_t count) {
    ++drops_;
    last_drop_ = {type, reason, index, count};
}

Reassembler::Result Reassembler::Feed(const uint8_t* frame, size_t length, Message& out) {
    if (frame == nullptr || length < kFrameHeaderLen) {
        RecordDrop(frame != nullptr && length > 0 ? frame[0] : 0, "short", 0, 0);
        return Result::Dropped;
    }
    const uint8_t type = frame[0];
    const uint8_t msg_id = frame[1];
    const uint16_t index = ReadU16(frame + 2);
    const uint16_t count = ReadU16(frame + 4);
    Slot* slot = SlotFor(type);
    if (slot == nullptr) {
        RecordDrop(type, "unknown_type", index, count);
        return Result::Dropped;
    }
    if (count == 0 || index >= count) {
        if (slot->active && slot->msg_id == msg_id) {
            slot->active = false;
            slot->data.clear();
        }
        RecordDrop(type, "bad_index", index, count);
        return Result::Dropped;
    }
    if (index == 0) {
        // 新消息的第一片：同类旧的未完成消息直接丢弃（多半是旧消息的后几片丢了）
        if (slot->active) {
            RecordDrop(type, "superseded", slot->next, slot->count);
        }
        slot->active = true;
        slot->msg_id = msg_id;
        slot->count = count;
        slot->next = 0;
        slot->data.clear();
    } else if (!slot->active || slot->msg_id != msg_id || slot->count != count || slot->next != index) {
        // 中途换了 msg_id（漏了新消息的开头）、分片数不一致、缺片或乱序：整条作废，等下一条
        const bool was_active = slot->active;
        slot->active = false;
        slot->data.clear();
        // 同一条消息已经作废后，后续分片不再重复计数
        if (was_active) {
            RecordDrop(type, "out_of_order", index, count);
        }
        return Result::Dropped;
    }
    const size_t chunk = length - kFrameHeaderLen;
    if (slot->data.size() + chunk > kMaxMessageLen) {
        slot->active = false;
        slot->data.clear();
        slot->data.shrink_to_fit();
        RecordDrop(type, "too_long", index, count);
        return Result::Dropped;
    }
    slot->data.insert(slot->data.end(), frame + kFrameHeaderLen, frame + length);
    ++slot->next;
    if (slot->next < slot->count) {
        return Result::Partial;
    }
    out.type = type;
    out.msg_id = msg_id;
    out.payload.swap(slot->data);
    slot->data.clear();
    slot->active = false;
    return Result::Complete;
}

void Reassembler::Reset() {
    for (auto& slot : slots_) {
        slot.active = false;
        slot.data.clear();
        slot.data.shrink_to_fit();
    }
}

size_t BuildFrames(uint8_t type, uint8_t msg_id, const uint8_t* payload, size_t length, size_t max_frame,
                   const std::function<void(const uint8_t* frame, size_t frame_len)>& emit) {
    if (max_frame <= kFrameHeaderLen) {
        return 0;
    }
    const size_t chunk = max_frame - kFrameHeaderLen;
    const size_t count = length == 0 ? 1 : (length + chunk - 1) / chunk;
    if (count > 0xFFFF) {
        return 0;
    }
    std::vector<uint8_t> frame(max_frame);
    for (size_t i = 0; i < count; ++i) {
        const size_t offset = i * chunk;
        const size_t n = std::min(chunk, length - std::min(length, offset));
        frame[0] = type;
        frame[1] = msg_id;
        WriteU16(&frame[2], static_cast<uint16_t>(i));
        WriteU16(&frame[4], static_cast<uint16_t>(count));
        if (n > 0) {
            std::copy(payload + offset, payload + offset + n, frame.begin() + kFrameHeaderLen);
        }
        emit(frame.data(), kFrameHeaderLen + n);
    }
    return count;
}

bool DecodeBitmap(const uint8_t* payload, size_t length, uint16_t max_w, uint16_t max_h, Bitmap& out) {
    out = {};
    if (payload == nullptr || length < 4) {
        return false;
    }
    const uint16_t w = ReadU16(payload);
    const uint16_t h = ReadU16(payload + 2);
    if (w == 0 && h == 0) {
        return true;  // 无图
    }
    if (w == 0 || h == 0 || w > max_w || h > max_h) {
        return false;
    }
    const size_t stride = (static_cast<size_t>(w) + 7) / 8;
    if (length < 4 + stride * h) {
        return false;
    }
    out.width = w;
    out.height = h;
    out.l8.resize(static_cast<size_t>(w) * h);
    const uint8_t* bits = payload + 4;
    for (uint16_t y = 0; y < h; ++y) {
        const uint8_t* row = bits + stride * y;
        uint8_t* dst = &out.l8[static_cast<size_t>(y) * w];
        for (uint16_t x = 0; x < w; ++x) {
            const bool black = (row[x >> 3] >> (7 - (x & 7))) & 1;
            dst[x] = black ? 0 : 255;
        }
    }
    return true;
}

// ---- 演讲计时 ------------------------------------------------------------------

static constexpr int kFiveMinS = 5 * 60;
static constexpr int kOneMinS = 60;
static constexpr uint8_t kBit(TalkTimer::Alert alert) {
    return static_cast<uint8_t>(1u << alert);
}

void TalkTimer::Start(int64_t now_us) {
    StartAt(now_us, now_us);
}

void TalkTimer::StartAt(int64_t start_us, int64_t now_us) {
    start_us_ = std::max<int64_t>(1, std::min(start_us, now_us));
    stopped_elapsed_s_ = -1;
    fired_ = 0;
    MarkPassedAlerts(now_us);  // 中途接手（Mac 给了 started_at）时，已经过去的提醒不补
}

void TalkTimer::Stop(int64_t now_us) {
    if (start_us_ != 0) {
        stopped_elapsed_s_ = ElapsedS(now_us);
        start_us_ = 0;
    }
}

void TalkTimer::Reset() {
    start_us_ = 0;
    stopped_elapsed_s_ = -1;
    fired_ = 0;
}

void TalkTimer::SetCountdown(int seconds, int64_t now_us) {
    countdown_s_ = std::max(0, seconds);
    fired_ = 0;
    if (Ticking()) {
        MarkPassedAlerts(now_us);
    }
}

int TalkTimer::ElapsedS(int64_t now_us) const {
    if (start_us_ != 0) {
        return static_cast<int>(std::max<int64_t>(0, now_us - start_us_) / 1000000);
    }
    return stopped_elapsed_s_ > 0 ? stopped_elapsed_s_ : 0;
}

int TalkTimer::RemainingS(int64_t now_us) const {
    return countdown_s_ > 0 ? countdown_s_ - ElapsedS(now_us) : 0;
}

void TalkTimer::MarkPassedAlerts(int64_t now_us) {
    if (countdown_s_ <= 0) {
        return;
    }
    const int remaining = RemainingS(now_us);
    if (remaining <= kFiveMinS) {
        fired_ |= kBit(kAlertFiveMin);
    }
    if (remaining <= kOneMinS) {
        fired_ |= kBit(kAlertOneMin);
    }
    if (remaining <= 0) {
        fired_ |= kBit(kAlertOvertime);
    }
}

TalkTimer::Alert TalkTimer::Poll(int64_t now_us) {
    if (!Ticking() || countdown_s_ <= 0) {
        return kAlertNone;
    }
    const int remaining = RemainingS(now_us);
    Alert alert = kAlertNone;
    if (remaining <= 0 && !(fired_ & kBit(kAlertOvertime))) {
        alert = kAlertOvertime;
    } else if (remaining <= kOneMinS && remaining > 0 && !(fired_ & kBit(kAlertOneMin))) {
        alert = kAlertOneMin;
    } else if (remaining <= kFiveMinS && remaining > kOneMinS && !(fired_ & kBit(kAlertFiveMin))) {
        alert = kAlertFiveMin;
    }
    MarkPassedAlerts(now_us);  // 同时越过的较早档位一并记为已提醒，不补发
    return alert;
}

std::string FormatClock(int seconds) {
    const int total = std::abs(seconds);
    char text[16];
    if (total >= 100 * 60) {
        std::snprintf(text, sizeof(text), "%d:%02d:%02d", total / 3600, (total / 60) % 60, total % 60);
    } else {
        std::snprintf(text, sizeof(text), "%02d:%02d", total / 60, total % 60);
    }
    return text;
}

std::string TalkTimer::Text(int64_t now_us) const {
    if (!Running()) {
        return "--:--";
    }
    if (countdown_s_ > 0) {
        const int remaining = RemainingS(now_us);
        return remaining < 0 ? "+" + FormatClock(-remaining) : FormatClock(remaining);
    }
    return FormatClock(ElapsedS(now_us));
}

}  // namespace remote
