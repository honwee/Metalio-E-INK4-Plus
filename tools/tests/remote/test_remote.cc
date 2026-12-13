// 「Mac 遥控器」纯逻辑主机单测：按键预设、HID 报告组包、副屏分片协议、位图解码、演讲计时、JSON。
// 运行：tools/tests/remote/run.sh

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "business/remote/remote_presenter_json.h"
#include "business/remote/remote_proto.h"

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

    CHECK_EQ(AccelerateDelta(0), 0);
    CHECK_EQ(AccelerateDelta(1), 1);
    CHECK_EQ(AccelerateDelta(-1), -1);
    CHECK(AccelerateDelta(12) > 12 * 2);
    CHECK_EQ(AccelerateDelta(-30), -30 * 21 / 6);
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

    // 非法帧
    const uint8_t short_frame[] = {1, 2, 0};
    CHECK(r.Feed(short_frame, sizeof(short_frame), m) == Reassembler::Result::Dropped);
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
    TestFrames();
    TestBitmap();
    TestTimer();
    TestJson();
    std::printf("remote tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
