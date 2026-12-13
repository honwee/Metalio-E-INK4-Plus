// VoWiFi 通话通道纯逻辑（vowifi_call_proto）的主机单测：G.711、媒体帧、控制消息、抖动缓冲、重采样、回声抑制。
// 运行：tools/tests/vowifi/run.sh
// G.711 参考值由服务器端 vowifi-go 的 audio.EncodeALaw/EncodeULaw/DecodeALaw/DecodeULaw（Go）算出，
// 保证设备与服务器/IMS 侧编码一致。所有号码均为假值。

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "business/vowifi/vowifi_call_proto.h"

using namespace vowifi;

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

// ---------------------------------------------------------------- G.711

struct EncVec {
    int16_t pcm;
    uint8_t alaw;
    uint8_t ulaw;
};
static const EncVec kEnc[] = {
    {-32768, 0x2A, 0x00}, {-20000, 0x26, 0x0C}, {-10000, 0x36, 0x1C}, {-4000, 0x1A, 0x2F}, {-1000, 0x7A, 0x4E},
    {-333, 0x41, 0x62},   {-100, 0x53, 0x72},   {-8, 0x55, 0x7E},     {0, 0xD5, 0xFF},     {1, 0xD5, 0xFF},
    {8, 0xD5, 0xFE},      {100, 0xD3, 0xF2},    {333, 0xC1, 0xE2},    {1000, 0xFA, 0xCE},  {4000, 0x9A, 0xAF},
    {10000, 0xB6, 0x9C},  {20000, 0xA6, 0x8C},  {32767, 0xAA, 0x80},
};
struct DecVec {
    uint8_t code;
    int16_t alaw;
    int16_t ulaw;
};
static const DecVec kDec[] = {
    {0x00, -5504, -32124}, {0x13, -2880, -14460}, {0x55, -8, -716}, {0x7F, -848, 0},
    {0x80, 5504, 32124},   {0xAA, 32256, 5372},   {0xD5, 8, 716},   {0xFF, 848, 0},
};

static void TestG711() {
    for (const auto& v : kEnc) {
        CHECK(LinearToAlaw(v.pcm) == v.alaw);
        CHECK(LinearToUlaw(v.pcm) == v.ulaw);
    }
    for (const auto& v : kDec) {
        CHECK(AlawToLinear(v.code) == v.alaw);
        CHECK(UlawToLinear(v.code) == v.ulaw);
    }
    // 每个码字解码后再编码得到同一码字（μ-law 的 0x7F「负零」除外，它与 0xFF 都解成 0）
    int a_bad = 0;
    int u_bad = 0;
    for (int c = 0; c < 256; ++c) {
        a_bad += LinearToAlaw(AlawToLinear(static_cast<uint8_t>(c))) != c;
        if (c != 0x7F) {
            u_bad += LinearToUlaw(UlawToLinear(static_cast<uint8_t>(c))) != c;
        }
    }
    CHECK(a_bad == 0);
    CHECK(u_bad == 0);
    // 量化误差：|x - dec(enc(x))| 不超过所在段步长的一半（粗查 ≤ 1/16 + 16）
    int worst = 0;
    for (int x = -32768; x <= 32767; x += 7) {
        const int16_t s = static_cast<int16_t>(x);
        const int ea = std::abs(x - AlawToLinear(LinearToAlaw(s)));
        const int eu = std::abs(x - UlawToLinear(LinearToUlaw(s)));
        const int limit = std::abs(x) / 16 + 16 + (std::abs(x) > 32000 ? 600 : 0);
        if (ea > limit || eu > limit) {
            ++worst;
        }
    }
    CHECK(worst == 0);
    int16_t pcm[4] = {0, 1000, -1000, 32767};
    uint8_t enc[4];
    int16_t dec[4];
    G711Encode(kCodecPcma, pcm, enc, 4);
    CHECK(enc[0] == 0xD5 && enc[1] == 0xFA && enc[2] == 0x7A);
    G711Decode(kCodecPcmu, enc, dec, 4);
    CHECK(dec[0] == UlawToLinear(0xD5));
}

// ---------------------------------------------------------------- 媒体帧

static void TestMediaFrame() {
    uint8_t payload[kFrameBytes];
    std::memset(payload, 0xD5, sizeof(payload));
    MediaFrame f;
    f.codec = kCodecPcma;
    f.call = 0xBEEF;
    f.seq = 65535;
    f.ts = 0xFFFFFF60u;
    f.payload = payload;
    f.len = sizeof(payload);
    uint8_t buf[kMediaHeaderLen + kFrameBytes];
    CHECK(EncodeMediaFrame(f, buf, sizeof(buf)) == sizeof(buf));
    const uint8_t want[kMediaHeaderLen] = {0x01, 8, 0xBE, 0xEF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x60};
    CHECK(std::memcmp(buf, want, sizeof(want)) == 0);  // 与服务器 TestMediaFrameRoundTrip 的帧头一致
    MediaFrame g;
    CHECK(ParseMediaFrame(buf, sizeof(buf), g));
    CHECK(g.codec == kCodecPcma && g.call == 0xBEEF && g.seq == 65535 && g.ts == 0xFFFFFF60u && g.len == 160);
    CHECK(g.payload == buf + kMediaHeaderLen);
    CHECK(EncodeMediaFrame(f, buf, sizeof(buf) - 1) == 0);  // 容量不足

    uint8_t bad[sizeof(buf)];
    std::memcpy(bad, buf, sizeof(buf));
    bad[0] = 2;
    CHECK(!ParseMediaFrame(bad, sizeof(bad), g));
    std::memcpy(bad, buf, sizeof(buf));
    bad[1] = 9;
    CHECK(!ParseMediaFrame(bad, sizeof(bad), g));
    std::memcpy(bad, buf, sizeof(buf));
    bad[2] = bad[3] = 0;
    CHECK(!ParseMediaFrame(bad, sizeof(bad), g));
    CHECK(!ParseMediaFrame(buf, kMediaHeaderLen + 40, g));
    CHECK(!ParseMediaFrame(buf, 5, g));
    uint8_t codec = 0;
    CHECK(CodecFromName("PCMU", codec) && codec == kCodecPcmu);
    CHECK(CodecFromName("PCMA", codec) && codec == kCodecPcma);
    CHECK(!CodecFromName("AMR", codec));
}

// ---------------------------------------------------------------- 控制消息

static bool Parse(const std::string& s, CallMsg& m) {
    return ParseCallMsg(s.data(), s.size(), m);
}

static void TestCallMsg() {
    CallMsg m;
    CHECK(Parse(R"({"type":"call_invite","call":4660,"from":"+10000000000"})", m));
    CHECK(m.type == kCallInvite && m.call == 4660 && m.from == "+10000000000");
    CHECK(Parse(R"({"type":"call_invite","call":5})", m) && m.from.empty());  // 隐藏号码
    CHECK(Parse(R"({"type":"call_invite","call":5,"from":"<sip:evil>"})", m) && m.from.empty());
    CHECK(Parse(R"({"type":"call_state","call":5,"state":"connected","codec":"PCMA"})", m));
    CHECK(m.state == "connected" && m.codec == "PCMA");
    CHECK(Parse(R"({"type":"call_state","call":5,"state":"ended","reason":"busy"})", m) && m.reason == "busy");
    CHECK(!Parse(R"({"type":"call_state","call":5})", m));                  // 缺 state
    CHECK(!Parse(R"({"type":"call_state","call":0,"state":"ended"})", m));  // call=0
    CHECK(!Parse(R"({"type":"call_state","call":70000,"state":"ended"})", m));
    CHECK(!Parse(R"({"type":"call_state","call":1.5,"state":"ended"})", m));
    CHECK(!Parse(R"({"type":"call_dial","call":5,"to":"1"})", m));  // 方向不对：设备不接受 call_dial
    CHECK(!Parse(R"({"type":"status","state":"registered"})", m));
    CHECK(!Parse("not json", m));

    CallMsg out;
    out.type = kCallDial;
    out.call = 9;
    out.to = "+10000000000";
    CHECK(EncodeCallMsg(out) == R"({"type":"call_dial","call":9,"to":"+10000000000"})");
    out.to = "1;AT+CFUN=0";
    CHECK(EncodeCallMsg(out).empty());
    out.to = std::string(33, '1');
    CHECK(EncodeCallMsg(out).empty());
    out = CallMsg();
    out.type = kCallDtmf;
    out.call = 9;
    out.digit = "#";
    CHECK(EncodeCallMsg(out) == R"({"type":"dtmf","call":9,"digit":"#"})");
    out.digit = "x";
    CHECK(EncodeCallMsg(out).empty());
    out = CallMsg();
    out.type = kCallAnswer;
    out.call = 9;
    CHECK(EncodeCallMsg(out) == R"({"type":"call_answer","call":9})");
    out.call = 0;
    CHECK(EncodeCallMsg(out).empty());
    out.type = kCallInvite;  // 设备不发 invite
    out.call = 9;
    CHECK(EncodeCallMsg(out).empty());
    CHECK(CallNumberValid("*#06#") && !CallNumberValid("") && !CallNumberValid("1+2"));
}

// ---------------------------------------------------------------- 抖动缓冲

static void Fill(uint8_t* p, uint8_t v) {
    std::memset(p, v, kFrameBytes);
}

static void TestJitter() {
    uint8_t in[kFrameBytes];
    uint8_t out[kFrameBytes];
    {
        // 攒够 4 帧才开始放；之后按序输出
        JitterBuffer jb(4, 8);
        CHECK(!jb.Pop(out));
        for (int i = 0; i < 3; ++i) {
            Fill(in, static_cast<uint8_t>(i));
            jb.Push(static_cast<uint16_t>(100 + i), in, kFrameBytes);
        }
        CHECK(!jb.Pop(out));  // 只有 3 帧
        Fill(in, 3);
        jb.Push(103, in, kFrameBytes);
        for (int i = 0; i < 4; ++i) {
            CHECK(jb.Pop(out) && out[0] == i);
        }
        CHECK(!jb.Pop(out));  // 空了：放静音并重新攒
        CHECK(jb.stats().underrun == 1);
    }
    {
        // 乱序重排、缺帧补静音、迟到与重复丢弃
        JitterBuffer jb(3, 8);
        const uint16_t order[] = {10, 12, 11, 14, 11};  // 13 丢了；11 重复
        for (uint16_t s : order) {
            Fill(in, static_cast<uint8_t>(s));
            jb.Push(s, in, kFrameBytes);
        }
        CHECK(jb.stats().duplicate == 1);
        CHECK(jb.Pop(out) && out[0] == 10);
        CHECK(jb.Pop(out) && out[0] == 11);
        CHECK(jb.Pop(out) && out[0] == 12);
        CHECK(!jb.Pop(out));  // 13 缺：补静音
        CHECK(jb.stats().concealed == 1);
        Fill(in, 13);
        jb.Push(13, in, kFrameBytes);  // 迟到
        CHECK(jb.stats().late == 1);
        CHECK(jb.Pop(out) && out[0] == 14);
    }
    {
        // 积压超过上限丢最旧（限制延迟）；跨 65535 回绕
        JitterBuffer jb(2, 4);
        for (int i = 0; i < 7; ++i) {
            Fill(in, static_cast<uint8_t>(i));
            jb.Push(static_cast<uint16_t>(65533 + i), in, kFrameBytes);
        }
        CHECK(jb.Depth() == 4);
        CHECK(jb.stats().overflow == 3);
        CHECK(jb.Pop(out) && out[0] == 3);  // 序号 0（回绕后）
    }
    {
        // 序号大跳变（对端换流）：重置
        JitterBuffer jb(1, 8);
        Fill(in, 1);
        jb.Push(100, in, kFrameBytes);
        CHECK(jb.Pop(out) && out[0] == 1);
        Fill(in, 2);
        jb.Push(40000, in, kFrameBytes);
        CHECK(jb.stats().resets == 1);
        CHECK(jb.Pop(out) && out[0] == 2);
        jb.Push(40001, in, 80);  // 非 20 ms 帧：忽略
        CHECK(jb.Depth() == 0);
    }
}

// ---------------------------------------------------------------- 重采样

static double Rms(const int16_t* x, size_t n) {
    double s = 0;
    for (size_t i = 0; i < n; ++i) {
        s += static_cast<double>(x[i]) * x[i];
    }
    return std::sqrt(s / static_cast<double>(n));
}

static void TestResample() {
    const double kPi = 3.14159265358979323846;
    // 1 kHz 正弦：降采样后幅度保持（±5%），6 kHz 正弦被滤掉（<10%）
    std::vector<int16_t> in(16000);
    std::vector<int16_t> out(8000);
    auto tone = [&](double hz) {
        for (size_t i = 0; i < in.size(); ++i) {
            in[i] = static_cast<int16_t>(10000 * std::sin(2 * kPi * hz * static_cast<double>(i) / 16000));
        }
    };
    Downsampler2 down;
    tone(1000);
    for (size_t f = 0; f < 50; ++f) {
        down.Process(in.data() + f * 320, 160, out.data() + f * 160);
    }
    const double r1 = Rms(out.data() + 800, 7200) / Rms(in.data(), in.size());
    CHECK(r1 > 0.95 && r1 < 1.05);
    down.Reset();
    tone(6000);
    for (size_t f = 0; f < 50; ++f) {
        down.Process(in.data() + f * 320, 160, out.data() + f * 160);
    }
    CHECK(Rms(out.data() + 800, 7200) / Rms(in.data(), in.size()) < 0.1);

    // 升采样：1 kHz 正弦幅度保持，且帧间连续（分帧处理与整段处理一致）
    std::vector<int16_t> low(8000);
    for (size_t i = 0; i < low.size(); ++i) {
        low[i] = static_cast<int16_t>(10000 * std::sin(2 * kPi * 1000 * static_cast<double>(i) / 8000));
    }
    std::vector<int16_t> high(16000);
    std::vector<int16_t> high2(16000);
    Upsampler2 up;
    for (size_t f = 0; f < 50; ++f) {
        up.Process(low.data() + f * 160, 160, high.data() + f * 320);
    }
    Upsampler2 up2;
    up2.Process(low.data(), 80, high2.data());
    up2.Process(low.data() + 80, 8000 - 80, high2.data() + 160);
    const double r2 = Rms(high.data() + 1600, 14400) / Rms(low.data(), low.size());
    CHECK(r2 > 0.95 && r2 < 1.05);
    CHECK(std::memcmp(high.data(), high2.data(), high.size() * sizeof(int16_t)) == 0);
    // 直流：满幅附近不溢出
    std::vector<int16_t> dc(320, 32000);
    std::vector<int16_t> dc8(160);
    Downsampler2 d2;
    d2.Process(dc.data(), 160, dc8.data());
    d2.Process(dc.data(), 160, dc8.data());
    CHECK(dc8[159] > 31000 && dc8[159] <= 32767);
}

// ---------------------------------------------------------------- 回声抑制

static void TestEcho() {
    EchoSuppressor es;
    int16_t far[160];
    int16_t near[160];
    // 远端沉默：近端原样
    std::memset(far, 0, sizeof(far));
    for (int i = 0; i < 160; ++i) {
        near[i] = 3000;
    }
    es.Process(far, near, 160);
    CHECK(near[159] == 3000);
    // 远端在说、近端只有回声（电平低于远端×耦合）：压 20 dB
    for (int i = 0; i < 160; ++i) {
        far[i] = static_cast<int16_t>(i % 2 ? 4000 : -4000);
        near[i] = 2000;
    }
    es.Process(far, near, 160);
    CHECK(es.gain() < 0.11f);
    CHECK(std::abs(near[159]) <= 210);
    // 远端停了：200 ms 拖尾内仍压着，之后逐步放开
    std::memset(far, 0, sizeof(far));
    for (int f = 0; f < 5; ++f) {
        for (int i = 0; i < 160; ++i) {
            near[i] = 2000;
        }
        es.Process(far, near, 160);
    }
    CHECK(es.gain() < 0.11f);
    for (int f = 0; f < 12; ++f) {
        for (int i = 0; i < 160; ++i) {
            near[i] = 2000;
        }
        es.Process(far, near, 160);
    }
    CHECK(es.gain() > 0.9f);
    // 双讲：近端明显响于回声估计时不压
    EchoSuppressor es2;
    for (int i = 0; i < 160; ++i) {
        far[i] = static_cast<int16_t>(i % 2 ? 1000 : -1000);
        near[i] = 12000;
    }
    es2.Process(far, near, 160);
    CHECK(es2.gain() > 0.99f);
}

int main() {
    TestG711();
    TestMediaFrame();
    TestCallMsg();
    TestJitter();
    TestResample();
    TestEcho();
    std::printf("vowifi call tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
