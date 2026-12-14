// 「Mac 遥控器」纯逻辑主机单测：按键预设、HID 报告组包、设备身份、触控板（位移累计、加速曲线、轻点 / 拖拽判定）、
// 副屏分片协议、位图解码、演讲计时、JSON。
// 运行：tools/tests/remote/run.sh

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "business/remote/remote_presenter_json.h"
#include "business/remote/remote_proto.h"
#include "business/remote/remote_touchpad.h"
#include <cmath>
#include <cstdlib>

using namespace remote;

static int g_failed = 0;
static int g_passed = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (cond) {                                                     \
            ++g_passed;                                                 \
        } else {                                                        \
            ++g_failed;                                                 \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        const auto& va = (a);                                                    \
        const auto& vb = (b);                                                    \
        if (va == vb) {                                                          \
            ++g_passed;                                                          \
        } else {                                                                 \
            ++g_failed;                                                          \
            std::printf("FAIL %s:%d  %s == %s\n", __FILE__, __LINE__, #a, #b);   \
        }                                                                        \
    } while (0)

static void TestPresets() {
    // Keynote：→ ← B ⌥⌘P Esc
    CHECK(KeyFor(Preset::Keynote, Action::Next) == (KeyStroke{0, kKeyRight}));
    CHECK(KeyFor(Preset::Keynote, Action::Prev) == (KeyStroke{0, kKeyLeft}));
    CHECK(KeyFor(Preset::Keynote, Action::Black) == (KeyStroke{0, kKeyB}));
    CHECK(KeyFor(Preset::Keynote, Action::Start) == (KeyStroke{kModAlt | kModGui, kKeyP}));
    CHECK(KeyFor(Preset::Keynote, Action::Stop) == (KeyStroke{0, kKeyEsc}));
    // PowerPoint：从头放映 ⇧⌘↩
    CHECK(KeyFor(Preset::PowerPoint, Action::Start) == (KeyStroke{kModShift | kModGui, kKeyEnter}));
    CHECK(KeyFor(Preset::PowerPoint, Action::Next) == (KeyStroke{0, kKeyRight}));
    // 通用：PageDown/PageUp、⌘↩
    CHECK(KeyFor(Preset::Generic, Action::Next) == (KeyStroke{0, kKeyPageDown}));
    CHECK(KeyFor(Preset::Generic, Action::Prev) == (KeyStroke{0, kKeyPageUp}));
    CHECK(KeyFor(Preset::Generic, Action::Start) == (KeyStroke{kModGui, kKeyEnter}));
    CHECK(KeyFor(Preset::Generic, Action::Stop) == (KeyStroke{0, kKeyEsc}));
    // 每个预设每个动作都有键
    for (int p = 0; p < static_cast<int>(Preset::kCount); ++p) {
        for (int a = 0; a < static_cast<int>(Action::kCount); ++a) {
            CHECK(KeyFor(static_cast<Preset>(p), static_cast<Action>(a)).key != 0);
        }
    }
    CHECK(KeyFor(Preset::kCount, Action::Next).key == 0);
    CHECK(KeyFor(Preset::Keynote, Action::kCount).key == 0);
    CHECK(PresetFromInt(1) == Preset::PowerPoint);
    CHECK(PresetFromInt(7) == Preset::Keynote);
    CHECK(PresetFromInt(-1) == Preset::Keynote);
    CHECK(std::strcmp(PresetName(Preset::Generic), "通用") == 0);
}

// 简单的 HID 报告描述符遍历：检查条目格式完整、集合配对、报告 ID 与各报告位数
static void TestReportMap() {
    size_t length = 0;
    const uint8_t* map = ReportMap(&length);
    CHECK(length > 0);
    int depth = 0;
    int report_id = 0;
    int size = 0;
    int count = 0;
    int input_bits[4] = {0, 0, 0, 0};
    int output_bits[4] = {0, 0, 0, 0};
    size_t i = 0;
    bool ok = true;
    while (i < length) {
        const uint8_t prefix = map[i];
        const int n = (prefix & 3) == 3 ? 4 : (prefix & 3);
        if (i + 1 + n > length) {
            ok = false;
            break;
        }
        uint32_t value = 0;
        for (int k = 0; k < n; ++k) {
            value |= static_cast<uint32_t>(map[i + 1 + k]) << (8 * k);
        }
        switch (prefix & 0xFC) {
            case 0xA0:
                ++depth;
                break;
            case 0xC0:
                --depth;
                ok = ok && depth >= 0;
                break;
            case 0x84:
                report_id = static_cast<int>(value);
                break;
            case 0x74:
                size = static_cast<int>(value);
                break;
            case 0x94:
                count = static_cast<int>(value);
                break;
            case 0x80:
                if (report_id >= 1 && report_id <= 3) {
                    input_bits[report_id] += size * count;
                }
                break;
            case 0x90:
                if (report_id >= 1 && report_id <= 3) {
                    output_bits[report_id] += size * count;
                }
                break;
            default:
                break;
        }
        i += 1 + n;
    }
    CHECK(ok);
    CHECK_EQ(depth, 0);
    CHECK_EQ(input_bits[kReportIdKeyboard], static_cast<int>(kKeyboardReportLen * 8));
    CHECK_EQ(output_bits[kReportIdKeyboard], 8);
    CHECK_EQ(input_bits[kReportIdMouse], static_cast<int>(kMouseReportLen * 8));
    CHECK_EQ(input_bits[kReportIdConsumer], static_cast<int>(kConsumerReportLen * 8));
}

static void TestReports() {
    uint8_t kb[kKeyboardReportLen];
    BuildKeyboardReport(kModAlt | kModGui, kKeyP, kb);
    const uint8_t expect_kb[] = {0x0C, 0, 0x13, 0, 0, 0, 0, 0};
    CHECK(std::memcmp(kb, expect_kb, sizeof(kb)) == 0);
    BuildKeyboardReport(0, 0, kb);
    const uint8_t release[8] = {0};
    CHECK(std::memcmp(kb, release, sizeof(kb)) == 0);

    uint8_t mouse[kMouseReportLen];
    BuildMouseReport(1, 5, -3, 0, mouse);
    CHECK(mouse[0] == 1 && mouse[1] == 5 && mouse[2] == 0xFD && mouse[3] == 0);
    BuildMouseReport(0xFF, 500, -500, 1, mouse);
    CHECK(mouse[0] == 7 && mouse[1] == 127 && mouse[2] == 0x81 && mouse[3] == 1);

    uint8_t consumer[kConsumerReportLen];
    BuildConsumerReport(kConsumerVolumeUp, consumer);
    CHECK(consumer[0] == 0xE9 && consumer[1] == 0x00);

    std::vector<std::pair<int, int>> parts;
    CHECK_EQ(SplitMouseDelta(0, 0, parts), static_cast<size_t>(0));
    CHECK_EQ(SplitMouseDelta(300, -10, parts), static_cast<size_t>(3));
    int sx = 0;
    int sy = 0;
    for (const auto& p : parts) {
        CHECK(p.first >= -127 && p.first <= 127 && p.second >= -127 && p.second <= 127);
        sx += p.first;
        sy += p.second;
    }
    CHECK_EQ(sx, 300);
    CHECK_EQ(sy, -10);
    CHECK_EQ(SplitMouseDelta(100000, 0, parts), static_cast<size_t>(16));

}

static void TestIdentity() {
    uint8_t pnp[kPnpIdLen];
    BuildPnpId(PnpIdentity::AppleAnsiKeyboard, pnp);
    const uint8_t apple[] = {0x02, 0xAC, 0x05, 0x20, 0x02, 0x00, 0x01};
    CHECK(std::memcmp(pnp, apple, sizeof(apple)) == 0);
    BuildPnpId(PnpIdentity::Metalio, pnp);
    const uint8_t metalio[] = {0x02, 0x3A, 0x30, 0x70, 0x82, 0x00, 0x01};
    CHECK(std::memcmp(pnp, metalio, sizeof(metalio)) == 0);
    uint8_t info[kHidInfoLen];
    BuildHidInfo(info);
    const uint8_t expected_info[] = {0x11, 0x01, 33, 0x03};
    CHECK(std::memcmp(info, expected_info, sizeof(expected_info)) == 0);
}

// ---- 触控板 ----

static constexpr int64_t kMs = 1000;

// 以 10 ms 一帧沿 (vx, vy) 像素/帧匀速移动 frames 帧，返回累计发出的位移
static std::pair<int, int> Glide(Touchpad& pad, float& x, float& y, int64_t& t, float vx, float vy, int frames) {
    int sx = 0;
    int sy = 0;
    for (int i = 0; i < frames; ++i) {
        x += vx;
        y += vy;
        t += 10 * kMs;
        const TouchpadStep s = pad.Move(x, y, t);
        sx += s.dx;
        sy += s.dy;
    }
    return {sx, sy};
}

static void TestTouchpadGain() {
    const TouchpadParams p;
    CHECK(TouchpadGain(0.0f, p) == p.gain_slow);
    CHECK(TouchpadGain(p.speed_slow, p) == p.gain_slow);
    // 单调不减、没有台阶、不超过上限
    float prev = 0;
    for (int i = 0; i <= 400; ++i) {
        const float g = TouchpadGain(i * 0.01f, p);
        CHECK(g >= prev - 1e-6f);
        CHECK(g >= p.gain_slow - 1e-6f && g <= p.gain_fast + 1e-6f);
        if (i > 0) {
            CHECK(g - prev < 0.05f);
        }
        prev = g;
    }
    CHECK(TouchpadGain(10.0f, p) > p.gain_fast - 0.01f);
    // 速度档：慢 < 中 < 快
    const float v = 1.0f;
    CHECK(TouchpadGain(v, TouchpadParamsForSpeed(TouchpadSpeed::Slow)) <
          TouchpadGain(v, TouchpadParamsForSpeed(TouchpadSpeed::Medium)));
    CHECK(TouchpadGain(v, TouchpadParamsForSpeed(TouchpadSpeed::Medium)) <
          TouchpadGain(v, TouchpadParamsForSpeed(TouchpadSpeed::Fast)));
    CHECK(TouchpadParamsForSpeed(static_cast<TouchpadSpeed>(9)).gain_fast == TouchpadParams().gain_fast);
}

static void TestTouchpadMotion() {
    TouchpadParams p;
    p.drag_hold_ms = 0;  // 这一组不测长按
    // 首帧不产生位移
    {
        Touchpad pad(p);
        const TouchpadStep s = pad.Down(100, 100, 0);
        CHECK(s.dx == 0 && s.dy == 0 && !s.tap && !s.drag_start);
    }
    // 慢速：每帧 0.4 px（整数截断会全部丢失），100 帧走 40 px；小数余量累计后应输出 40 - 迟滞半径
    {
        Touchpad pad(p);
        float x = 100, y = 100;
        int64_t t = 0;
        pad.Down(x, y, t);
        const auto [sx, sy] = Glide(pad, x, y, t, 0.4f, 0.0f, 100);
        CHECK(sy == 0);
        CHECK(sx >= 37 && sx <= 39);
    }
    // 慢速负方向对称
    {
        Touchpad pad(p);
        float x = 300, y = 300;
        int64_t t = 0;
        pad.Down(x, y, t);
        const auto [sx, sy] = Glide(pad, x, y, t, 0.0f, -0.4f, 100);
        CHECK(sx == 0);
        CHECK(sy <= -37 && sy >= -39);
    }
    // 抖动：在按下点附近 ±1 px 来回跳，不动
    {
        Touchpad pad(p);
        int64_t t = 0;
        pad.Down(200, 200, t);
        int total = 0;
        const float jitter[][2] = {{1, 0}, {-1, 1}, {0, -1}, {1, 1}, {-1, -1}, {0.5f, -1}, {-1, 0.5f}};
        for (int i = 0; i < 70; ++i) {
            t += 10 * kMs;
            const TouchpadStep s = pad.Move(200 + jitter[i % 7][0], 200 + jitter[i % 7][1], t);
            total += std::abs(s.dx) + std::abs(s.dy);
        }
        CHECK_EQ(total, 0);
    }
    // 快速：每帧 15 px 明显放大，但不超过最大倍率
    {
        Touchpad pad(p);
        float x = 0, y = 0;
        int64_t t = 0;
        pad.Down(x, y, t);
        const auto [sx, sy] = Glide(pad, x, y, t, 15.0f, 0.0f, 20);
        CHECK(sx > 300 * 1.8);
        CHECK(sx <= static_cast<int>(300 * p.gain_fast) + 1);
        CHECK(sy == 0);
    }
    // 斜向移动保持方向（倍率按合速度算，不分轴）
    {
        Touchpad pad(p);
        float x = 0, y = 0;
        int64_t t = 0;
        pad.Down(x, y, t);
        const auto [sx, sy] = Glide(pad, x, y, t, 6.0f, 3.0f, 30);
        CHECK(sx > 0 && sy > 0);
        const double ratio = static_cast<double>(sx) / sy;
        CHECK(ratio > 1.9 && ratio < 2.1);
    }
    // 与采样率无关：同样的手指速度，100 Hz 与 50 Hz 输出总量相近
    {
        Touchpad a(p);
        Touchpad b(p);
        a.Down(0, 0, 0);
        b.Down(0, 0, 0);
        int sa = 0;
        int sb = 0;
        for (int i = 1; i <= 60; ++i) {
            sa += a.Move(i * 4.0f, 0, i * 10 * kMs).dx;
            if (i % 2 == 0) {
                sb += b.Move(i * 4.0f, 0, i * 10 * kMs).dx;
            }
        }
        CHECK(std::abs(sa - sb) <= sa / 10);
    }
    // 异常跳点不发位移
    {
        Touchpad pad(p);
        pad.Down(0, 0, 0);
        const TouchpadStep s = pad.Move(500, 0, 10 * kMs);
        CHECK(s.dx == 0 && s.dy == 0);
    }
    // 抬起后丢弃余量，抬起后的采样不产生位移
    {
        Touchpad pad(p);
        float x = 0, y = 0;
        int64_t t = 0;
        pad.Down(x, y, t);
        Glide(pad, x, y, t, 2.3f, 0.0f, 5);
        pad.Up(t + 10 * kMs);
        const TouchpadStep s = pad.Move(x + 50, y, t + 20 * kMs);
        CHECK(s.dx == 0 && s.dy == 0);
        CHECK(!pad.Pressed());
    }
}

static void TestTouchpadGestures() {
    const TouchpadParams p;
    // 轻点：120 ms、抖动 2 px → 单击
    {
        Touchpad pad(p);
        pad.Down(50, 50, 0);
        pad.Move(51, 52, 60 * kMs);
        const TouchpadStep s = pad.Up(120 * kMs);
        CHECK(s.tap && !s.drag_end);
    }
    // 按太久（250 ms）→ 不是单击
    {
        Touchpad pad(p);
        pad.Down(50, 50, 0);
        pad.Move(50, 50, 100 * kMs);
        CHECK(!pad.Up(250 * kMs).tap);
    }
    // 移动超过 8 px → 不是单击
    {
        Touchpad pad(p);
        pad.Down(50, 50, 0);
        pad.Move(60, 50, 50 * kMs);
        CHECK(!pad.Up(100 * kMs).tap);
    }
    // 快速划过又回到原处：按离按下点的最大距离算，不是单击
    {
        Touchpad pad(p);
        pad.Down(50, 50, 0);
        pad.Move(70, 50, 40 * kMs);
        pad.Move(50, 50, 80 * kMs);
        CHECK(!pad.Up(120 * kMs).tap);
    }
    // 长按 400 ms 不动 → 开始拖拽；之后移动照常发位移；抬起 → 松开
    {
        Touchpad pad(p);
        int64_t t = 0;
        pad.Down(100, 100, t);
        bool started = false;
        for (int i = 0; i < 45; ++i) {
            t += 10 * kMs;
            const TouchpadStep s = pad.Move(100.0f + static_cast<float>(i % 2), 100, t);
            if (s.drag_start) {
                CHECK(!started);
                CHECK(t >= 400 * kMs);
                started = true;
            }
        }
        CHECK(started);
        CHECK(pad.Dragging());
        float x = 101, y = 100;
        const auto [sx, sy] = Glide(pad, x, y, t, 3.0f, 0.0f, 10);
        CHECK(sx > 20);
        CHECK(sy == 0);
        const TouchpadStep up = pad.Up(t + 10 * kMs);
        CHECK(up.drag_end && !up.tap);
        CHECK(!pad.Dragging());
    }
    // 先移动再停住：不进入拖拽
    {
        Touchpad pad(p);
        pad.Down(100, 100, 0);
        pad.Move(130, 100, 100 * kMs);
        bool started = false;
        for (int i = 0; i < 50; ++i) {
            started |= pad.Move(130, 100, (110 + i * 10) * kMs).drag_start;
        }
        CHECK(!started);
    }
    // 拖拽中被取消：返回 drag_end（松开左键），不算单击
    {
        Touchpad pad(p);
        pad.Down(0, 0, 0);
        pad.Move(0, 0, 450 * kMs);
        CHECK(pad.Dragging());
        const TouchpadStep s = pad.Cancel();
        CHECK(s.drag_end && !s.tap);
    }
    // 关掉长按拖拽（drag_hold_ms = 0）时永不进入拖拽
    {
        TouchpadParams q;
        q.drag_hold_ms = 0;
        Touchpad pad(q);
        pad.Down(0, 0, 0);
        CHECK(!pad.Move(0, 0, 2000 * kMs).drag_start);
    }
}

static void TestRateCounter() {
    RateCounter rc;
    const int64_t base = 5 * 1000 * kMs;
    CHECK_EQ(rc.Count(base), 0u);
    for (int i = 0; i < 100; ++i) {
        rc.Add(base + i * 10 * kMs);  // 100 Hz，持续 1 秒
    }
    const uint32_t c = rc.Count(base + 995 * kMs);
    CHECK(c >= 90 && c <= 100);
    CHECK_EQ(rc.Count(base + 3000 * kMs), 0u);  // 很久之后清零
    rc.Add(base + 4000 * kMs, 3);
    CHECK_EQ(rc.Count(base + 4050 * kMs), 3u);
    rc.Reset();
    CHECK_EQ(rc.Count(base + 4060 * kMs), 0u);
}

static std::vector<std::vector<uint8_t>> Frames(uint8_t type, uint8_t id, const std::vector<uint8_t>& payload,
                                                size_t max_frame) {
    std::vector<std::vector<uint8_t>> frames;
    BuildFrames(type, id, payload.data(), payload.size(), max_frame,
                [&](const uint8_t* f, size_t n) { frames.emplace_back(f, f + n); });
    return frames;
}

static void TestFrames() {
    std::vector<uint8_t> payload(1000);
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>(i * 7);
    }
    auto frames = Frames(kTypeState, 9, payload, 253);
    CHECK_EQ(frames.size(), static_cast<size_t>((1000 + 246) / 247));
    for (const auto& f : frames) {
        CHECK(f.size() <= 253);
        CHECK(f[0] == kTypeState && f[1] == 9);
        CHECK(f[4] == frames.size() && f[5] == 0);
    }
    Reassembler r;
    Message m;
    for (size_t i = 0; i + 1 < frames.size(); ++i) {
        CHECK(r.Feed(frames[i].data(), frames[i].size(), m) == Reassembler::Result::Partial);
    }
    CHECK(r.Feed(frames.back().data(), frames.back().size(), m) == Reassembler::Result::Complete);
    CHECK(m.type == kTypeState && m.msg_id == 9 && m.payload == payload);

    // 空负载：一帧
    auto empty = Frames(kTypeHello, 1, {}, 100);
    CHECK_EQ(empty.size(), static_cast<size_t>(1));
    CHECK(r.Feed(empty[0].data(), empty[0].size(), m) == Reassembler::Result::Complete);
    CHECK(m.payload.empty());

    // MTU 太小
    CHECK_EQ(BuildFrames(kTypeCmd, 0, payload.data(), payload.size(), 6, [](const uint8_t*, size_t) {}),
             static_cast<size_t>(0));

    // 同类新 msg_id 到来：旧的未完成消息被丢弃，新消息照常完成
    auto old_msg = Frames(kTypeNextImg, 1, payload, 100);
    auto new_msg = Frames(kTypeNextImg, 2, std::vector<uint8_t>(150, 0xAB), 100);
    CHECK(r.Feed(old_msg[0].data(), old_msg[0].size(), m) == Reassembler::Result::Partial);
    CHECK(r.Feed(old_msg[1].data(), old_msg[1].size(), m) == Reassembler::Result::Partial);
    CHECK(r.Feed(new_msg[0].data(), new_msg[0].size(), m) == Reassembler::Result::Partial);
    CHECK(std::strcmp(r.LastDrop().reason, "superseded") == 0);  // 旧消息收了 2 片就被顶掉
    CHECK(r.LastDrop().type == kTypeNextImg && r.LastDrop().index == 2);
    CHECK(r.Feed(old_msg[2].data(), old_msg[2].size(), m) == Reassembler::Result::Dropped);
    // 旧消息的插入把槽位作废了：新消息后续分片也被丢弃（不会拼出错数据）
    CHECK(r.Feed(new_msg[1].data(), new_msg[1].size(), m) == Reassembler::Result::Dropped);
    // 重发新消息后完成
    for (size_t i = 0; i < new_msg.size(); ++i) {
        const auto res = r.Feed(new_msg[i].data(), new_msg[i].size(), m);
        CHECK(res == (i + 1 == new_msg.size() ? Reassembler::Result::Complete : Reassembler::Result::Partial));
    }
    CHECK(m.msg_id == 2 && m.payload == std::vector<uint8_t>(150, 0xAB));

    // 不同类型互不干扰
    auto state = Frames(kTypeState, 5, std::vector<uint8_t>(300, 1), 120);
    auto curr = Frames(kTypeCurrImg, 5, std::vector<uint8_t>(300, 2), 120);
    CHECK(r.Feed(state[0].data(), state[0].size(), m) == Reassembler::Result::Partial);
    CHECK(r.Feed(curr[0].data(), curr[0].size(), m) == Reassembler::Result::Partial);
    CHECK(r.Feed(state[1].data(), state[1].size(), m) == Reassembler::Result::Partial);
    CHECK(r.Feed(curr[1].data(), curr[1].size(), m) == Reassembler::Result::Partial);
    CHECK(r.Feed(state[2].data(), state[2].size(), m) == Reassembler::Result::Complete);
    CHECK(m.type == kTypeState && m.payload == std::vector<uint8_t>(300, 1));
    CHECK(r.Feed(curr[2].data(), curr[2].size(), m) == Reassembler::Result::Complete);
    CHECK(m.type == kTypeCurrImg && m.payload == std::vector<uint8_t>(300, 2));

    // 乱序：丢弃
    auto seq = Frames(kTypeState, 6, std::vector<uint8_t>(300, 3), 120);
    CHECK(r.Feed(seq[0].data(), seq[0].size(), m) == Reassembler::Result::Partial);
    CHECK(r.Feed(seq[2].data(), seq[2].size(), m) == Reassembler::Result::Dropped);
    CHECK(r.Feed(seq[1].data(), seq[1].size(), m) == Reassembler::Result::Dropped);

    CHECK(std::strcmp(r.LastDrop().reason, "out_of_order") == 0);
    CHECK(r.LastDrop().index == 2 && r.LastDrop().count == 3);

    // 非法帧
    const uint32_t drops_before = r.Drops();
    const uint8_t short_frame[] = {1, 2, 0};
    CHECK(r.Feed(short_frame, sizeof(short_frame), m) == Reassembler::Result::Dropped);
    CHECK(std::strcmp(r.LastDrop().reason, "short") == 0);
    CHECK_EQ(r.Drops(), drops_before + 1);
    const uint8_t bad_type[] = {0x81, 0, 0, 0, 1, 0};
    CHECK(r.Feed(bad_type, sizeof(bad_type), m) == Reassembler::Result::Dropped);
    const uint8_t zero_count[] = {1, 0, 0, 0, 0, 0};
    CHECK(r.Feed(zero_count, sizeof(zero_count), m) == Reassembler::Result::Dropped);
    const uint8_t index_past[] = {1, 0, 2, 0, 2, 0};
    CHECK(r.Feed(index_past, sizeof(index_past), m) == Reassembler::Result::Dropped);

    // 网页蓝牙 MTU 23：20 字节帧（14 字节载荷）传一张 400×225 位图，约 800 帧
    std::vector<uint8_t> image(4 + 50 * 225, 0x55);
    image[0] = 0x90;  // w = 400
    image[1] = 0x01;
    image[2] = 225;   // h = 225
    image[3] = 0;
    auto tiny = Frames(kTypeNextImg, 42, image, 20);
    CHECK(tiny.size() > 800);
    Reassembler::Result tiny_last = Reassembler::Result::Partial;
    for (const auto& f : tiny) {
        CHECK(f.size() <= 20);
        tiny_last = r.Feed(f.data(), f.size(), m);
    }
    CHECK(tiny_last == Reassembler::Result::Complete);
    CHECK(m.payload == image);
    Bitmap tiny_bmp;
    CHECK(DecodeBitmap(m.payload.data(), m.payload.size(), 576, 324, tiny_bmp));
    CHECK(tiny_bmp.width == 400 && tiny_bmp.height == 225);
    // HELLO_ACK 在 MTU 23 下也按帧格式分片
    const std::string ack = BuildHelloAck(256, 144, 576, 324, 23);
    std::vector<uint8_t> ack_bytes(ack.begin(), ack.end());
    auto ack_frames = Frames(kTypeHelloAck, 0, ack_bytes, 20);
    CHECK(ack_frames.size() == (ack.size() + 13) / 14);

    // 超长：丢弃
    std::vector<uint8_t> big(kMaxMessageLen + 10, 0);
    auto huge = Frames(kTypeNextImg, 7, big, 253);
    Reassembler::Result last = Reassembler::Result::Partial;
    for (const auto& f : huge) {
        last = r.Feed(f.data(), f.size(), m);
        if (last == Reassembler::Result::Dropped) {
            break;
        }
    }
    CHECK(last == Reassembler::Result::Dropped);
    CHECK(std::strcmp(r.LastDrop().reason, "too_long") == 0);
}

static void TestBitmap() {
    // 10×2：第一行 1000000001（左右两端黑），第二行全黑
    const uint8_t payload[] = {10, 0, 2, 0, 0x80, 0x40, 0xFF, 0xC0};
    Bitmap bmp;
    CHECK(DecodeBitmap(payload, sizeof(payload), 100, 100, bmp));
    CHECK(bmp.width == 10 && bmp.height == 2 && bmp.l8.size() == 20);
    CHECK(bmp.l8[0] == 0 && bmp.l8[1] == 255 && bmp.l8[8] == 255 && bmp.l8[9] == 0);
    for (int x = 0; x < 10; ++x) {
        CHECK(bmp.l8[10 + x] == 0);
    }
    const uint8_t none[] = {0, 0, 0, 0};
    CHECK(DecodeBitmap(none, sizeof(none), 100, 100, bmp));
    CHECK(bmp.width == 0 && bmp.l8.empty());
    CHECK(!DecodeBitmap(payload, sizeof(payload) - 1, 100, 100, bmp));  // 长度不够
    CHECK(!DecodeBitmap(payload, sizeof(payload), 8, 100, bmp));         // 超过上限
    const uint8_t half_zero[] = {5, 0, 0, 0};
    CHECK(!DecodeBitmap(half_zero, sizeof(half_zero), 100, 100, bmp));
}

static constexpr int64_t kSec = 1000000;

static void TestTimer() {
    TalkTimer t;
    CHECK(!t.Running());
    CHECK_EQ(t.Text(0), std::string("--:--"));
    // 正计时
    t.Start(10 * kSec);
    CHECK(t.Running());
    CHECK_EQ(t.ElapsedS(75 * kSec), 65);
    CHECK_EQ(t.Text(75 * kSec), std::string("01:05"));
    CHECK(t.Poll(1000 * kSec) == TalkTimer::kAlertNone);  // 没设倒计时不提醒
    t.Stop(80 * kSec);
    CHECK(t.Running() && !t.Ticking());
    CHECK_EQ(t.ElapsedS(500 * kSec), 70);  // 停止后定格
    t.Reset();
    CHECK(!t.Running());

    // 倒计时 10 分钟：剩 5 分钟、剩 1 分钟、超时各一次
    t.SetCountdown(600, 0);
    t.Start(1 * kSec);
    CHECK_EQ(t.Text(1 * kSec), std::string("10:00"));
    CHECK(t.Poll(100 * kSec) == TalkTimer::kAlertNone);
    CHECK(t.Poll(301 * kSec) == TalkTimer::kAlertFiveMin);  // 已用 300 秒，剩 300
    CHECK(t.Poll(302 * kSec) == TalkTimer::kAlertNone);
    CHECK(t.Poll(541 * kSec) == TalkTimer::kAlertOneMin);   // 剩 60
    CHECK(t.Poll(560 * kSec) == TalkTimer::kAlertNone);
    CHECK(t.Poll(601 * kSec) == TalkTimer::kAlertOvertime);  // 剩 0
    CHECK(t.Poll(700 * kSec) == TalkTimer::kAlertNone);
    CHECK(t.Overtime(700 * kSec));
    CHECK_EQ(t.Text(666 * kSec), std::string("+01:05"));

    // 一下子跳过多档（例如待机回来）：只报最紧急的一档
    TalkTimer jump;
    jump.SetCountdown(600, 0);
    jump.Start(kSec);
    CHECK(jump.Poll(1000 * kSec) == TalkTimer::kAlertOvertime);
    CHECK(jump.Poll(1001 * kSec) == TalkTimer::kAlertNone);

    // 中途接手（Mac 给了 started_at）：已经过去的提醒不补
    TalkTimer late;
    late.SetCountdown(600, 0);
    late.StartAt(0 + kSec, 400 * kSec);  // 已用约 399 秒，剩 201 秒（5 分钟提醒已过）
    CHECK(late.Poll(401 * kSec) == TalkTimer::kAlertNone);
    CHECK(late.Poll(542 * kSec) == TalkTimer::kAlertOneMin);

    // 倒计时总长小于 5 分钟：开始时不提醒 5 分钟
    TalkTimer short_talk;
    short_talk.SetCountdown(120, 0);
    short_talk.Start(kSec);
    CHECK(short_talk.Poll(2 * kSec) == TalkTimer::kAlertNone);
    CHECK(short_talk.Poll(62 * kSec) == TalkTimer::kAlertOneMin);

    // 运行中改倒计时
    TalkTimer change;
    change.Start(kSec);
    change.SetCountdown(15 * 60, 602 * kSec);  // 已用 601 秒，剩 300 → 5 分钟提醒算已过
    CHECK(change.Poll(603 * kSec) == TalkTimer::kAlertNone);
    CHECK(change.Poll(842 * kSec) == TalkTimer::kAlertOneMin);

    CHECK_EQ(FormatClock(0), std::string("00:00"));
    CHECK_EQ(FormatClock(5999), std::string("99:59"));
    CHECK_EQ(FormatClock(6000), std::string("1:40:00"));
    CHECK_EQ(FormatClock(-61), std::string("01:01"));
}

static void TestJson() {
    const std::string json =
        R"({"app":"keynote","source":"keynote","playing":true,"slide":3,"total":20,"title":"第三页",)"
        R"("notes":"备注\n第二行","script":"口播稿全文","next_title":"下一页","started_at":1765600000,)"
        R"("countdown_s":900,"unknown":[1,2]})";
    PresenterState s;
    CHECK(ParsePresenterState(json.data(), json.size(), s));
    CHECK(s.app == "keynote" && s.source == "keynote" && s.playing && s.slide == 3 && s.total == 20);
    CHECK(s.title == "第三页" && s.notes == "备注\n第二行" && s.script == "口播稿全文" && s.next_title == "下一页");
    CHECK(s.started_at == 1765600000 && s.countdown_s == 900);

    // 缺省字段与类型不符
    const std::string sparse = R"({"slide":"x","total":-4,"playing":1})";
    PresenterState d;
    CHECK(ParsePresenterState(sparse.data(), sparse.size(), d));
    CHECK(d.slide == 0 && d.total == 0 && !d.playing && d.notes.empty() && d.countdown_s == 0);

    CHECK(!ParsePresenterState("[1,2]", 5, d));
    CHECK(!ParsePresenterState("{bad", 4, d));

    // 不以 0 结尾的缓冲也能按长度解析
    const char raw[] = {'{', '"', 's', 'l', 'i', 'd', 'e', '"', ':', '7', '}', 'X', 'Y'};
    CHECK(ParsePresenterState(raw, 11, d) && d.slide == 7);

    int ver = 0;
    std::string name;
    const std::string hello = R"({"ver":1,"name":"honwee 的 MacBook Pro"})";
    CHECK(ParseHello(hello.data(), hello.size(), ver, name));
    CHECK(ver == 1 && name == "honwee 的 MacBook Pro");

    CHECK_EQ(BuildHelloAck(256, 144, 592, 333, 256),
             std::string(R"({"ver":1,"thumb_w":256,"thumb_h":144,"next_w":592,"next_h":333,"mtu":256})"));
    CHECK_EQ(BuildCmd("next"), std::string(R"({"cmd":"next"})"));
    CHECK_EQ(BuildGotoCmd(4), std::string(R"({"cmd":"goto","slide":4})"));
    CHECK_EQ(BuildCountdownCmd(1200), std::string(R"({"cmd":"countdown","seconds":1200})"));

    // UTF-8 截断不切开多字节字符
    std::string text = "ab中文";  // 2 + 3 + 3 字节
    TruncateUtf8(text, 4);
    CHECK_EQ(text, std::string("ab"));
    text = "ab中文";
    TruncateUtf8(text, 5);
    CHECK_EQ(text, std::string("ab中"));
    text = "abc";
    TruncateUtf8(text, 10);
    CHECK_EQ(text, std::string("abc"));
}

int main() {
    TestPresets();
    TestReportMap();
    TestReports();
    TestIdentity();
    TestTouchpadGain();
    TestTouchpadMotion();
    TestTouchpadGestures();
    TestRateCounter();
    TestFrames();
    TestBitmap();
    TestTimer();
    TestJson();
    std::printf("remote tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
