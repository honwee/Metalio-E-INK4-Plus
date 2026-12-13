// VoWiFi 通话通道纯逻辑（vowifi_call_proto）的主机单测：G.711、媒体帧、控制消息、抖动缓冲、重采样、回声抑制。
// 运行：tools/tests/vowifi/run.sh
// G.711 参考值由服务器端 vowifi-go 的 audio.EncodeALaw/EncodeULaw/DecodeALaw/DecodeULaw（Go）算出，
// 保证设备与服务器/IMS 侧编码一致。所有号码均为假值。

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <utility>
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


// ---------------------------------------------------------------- 自适应抖动缓冲

// 语音帧：A 律 ±4000 交替（不会被当静音）；静音帧：A 律 0xD5
static void Loud(uint8_t* p) {
    for (size_t i = 0; i < kFrameBytes; ++i) {
        p[i] = (i & 1) ? 0x9A : 0x1A;
    }
}

struct SimResult {
    int gap_frames = 0;  // 起播后没有真实语音的帧
    int played = 0;
};

// 按到达时刻（毫秒）推入，每 20 ms 取一帧；只统计最后一帧到达之前
static SimResult Simulate(AdaptiveJitterBuffer& jb, const std::vector<std::pair<uint16_t, uint32_t>>& arrivals,
                          bool silent = false) {
    uint8_t frame[kFrameBytes];
    if (silent) {
        std::memset(frame, 0xD5, sizeof(frame));
    } else {
        Loud(frame);
    }
    int16_t pcm[kFrameSamples8k];
    SimResult r;
    bool started = false;
    size_t next = 0;
    const uint32_t end = arrivals.back().second;
    for (uint32_t clock = arrivals.front().second; clock <= end; clock += 20) {
        while (next < arrivals.size() && arrivals[next].second <= clock) {
            const uint16_t seq = arrivals[next].first;
            jb.Push(seq, static_cast<uint32_t>(seq) * 160u, frame, kFrameBytes, arrivals[next].second);
            ++next;
        }
        const bool real = jb.Pop(pcm);
        started = started || real;
        r.gap_frames += started && !real ? 1 : 0;
        r.played += real ? 1 : 0;
    }
    return r;
}

static void TestAdaptiveJitter() {
    {
        // 均匀到达：起播后不断流；目标从 180 ms 慢慢收到下限 120 ms
        std::vector<std::pair<uint16_t, uint32_t>> arr;
        for (uint32_t i = 0; i < 750; ++i) {  // 15 s
            arr.push_back({static_cast<uint16_t>(1000 + i), 5 + i * 20});
        }
        AdaptiveJitterBuffer jb;
        CHECK(jb.TargetFrames() == 9);
        const SimResult r = Simulate(jb, arr);
        CHECK(r.gap_frames == 0);
        CHECK(jb.stats().target_ms == 120);
        CHECK(jb.stats().overflow == 0 && jb.stats().underrun == 0);
    }
    {
        // 成串到达（Nagle/TCP 合并的典型样子）：每 200 ms 一次来 10 帧。旧缓冲（80/160 ms）会断续，
        // 自适应缓冲把目标抬到 ≥200 ms 后不再断
        std::vector<std::pair<uint16_t, uint32_t>> arr;
        for (uint32_t i = 0; i < 500; ++i) {
            arr.push_back({static_cast<uint16_t>(i), (i / 10) * 200 + 200});
        }
        AdaptiveJitterBuffer jb;
        const SimResult r = Simulate(jb, arr);
        CHECK(jb.stats().target_ms >= 200);
        CHECK(r.gap_frames <= 10);  // 只允许开头适应期
        CHECK(jb.stats().overflow == 0);
        // 同样的到达给旧缓冲
        JitterBuffer old(4, 8);
        uint8_t frame[kFrameBytes];
        uint8_t out[kFrameBytes];
        Loud(frame);
        int old_gaps = 0;
        bool started = false;
        size_t next = 0;
        for (uint32_t clock = 200; clock <= arr.back().second; clock += 20) {
            while (next < arr.size() && arr[next].second <= clock) {
                old.Push(arr[next++].first, frame, kFrameBytes);
            }
            const bool real = old.Pop(out);
            started = started || real;
            old_gaps += started && !real ? 1 : 0;
        }
        CHECK(old_gaps > 5 * r.gap_frames + 20);
        CHECK(old.stats().overflow > 0);  // 旧缓冲整段丢帧
    }
    {
        // 长间隔：平稳 4 s 后停 400 ms、之后一次到齐；第一次会断（放补偿），目标抬到 ≥400 ms，
        // 第二次同样的停顿不再断；积压用压缩消化，不整段丢弃
        std::vector<std::pair<uint16_t, uint32_t>> arr;
        uint32_t t = 0;
        uint16_t seq = 0;
        for (int round = 0; round < 2; ++round) {
            for (int i = 0; i < 200; ++i, ++seq) {
                t += 20;
                arr.push_back({seq, t});
            }
            const uint32_t resume = t + 400;
            for (int i = 0; i < 20; ++i, ++seq) {
                arr.push_back({seq, resume});
            }
            t = resume;
        }
        for (int i = 0; i < 100; ++i, ++seq) {
            t += 20;
            arr.push_back({seq, t});
        }
        AdaptiveJitterBuffer jb;
        const SimResult r = Simulate(jb, arr);
        const auto st = jb.stats();
        CHECK(st.target_ms >= 400);
        CHECK(st.underrun == 1);
        CHECK(st.overflow == 0);
        CHECK(r.gap_frames > 0 && r.gap_frames <= 20);
    }
    {
        // 放空后恢复只等目标的一半：目标 400 ms 时，放空后到 10 帧（200 ms）就恢复播放
        AdaptiveJitterBuffer::Config cfg;
        cfg.initial_ms = cfg.min_ms = 400;
        AdaptiveJitterBuffer jb(cfg);
        uint8_t frame[kFrameBytes];
        Loud(frame);
        int16_t pcm[kFrameSamples8k];
        uint16_t seq = 0;
        for (; seq < 20; ++seq) {
            jb.Push(seq, seq * 160u, frame, kFrameBytes, seq * 20u);
        }
        CHECK(jb.Pop(pcm));  // 20 帧 = 400 ms：起播
        while (jb.Pop(pcm)) {
        }
        CHECK(jb.stats().underrun == 1);
        for (int i = 0; i < 9; ++i, ++seq) {
            jb.Push(seq, seq * 160u, frame, kFrameBytes, seq * 20u);
        }
        CHECK(!jb.Pop(pcm));  // 9 帧：还不够一半
        jb.Push(seq, seq * 160u, frame, kFrameBytes, seq * 20u);
        CHECK(jb.Pop(pcm));   // 10 帧：恢复
    }
    {
        // 乱序（每 3 帧里后两帧对调）：全部按序放出，不补偿
        std::vector<std::pair<uint16_t, uint32_t>> arr;
        for (uint32_t i = 0; i < 300; ++i) {
            uint16_t seq = static_cast<uint16_t>(i);
            if (i % 3 == 1) {
                seq = static_cast<uint16_t>(i + 1);
            } else if (i % 3 == 2) {
                seq = static_cast<uint16_t>(i - 1);
            }
            arr.push_back({seq, 10 + i * 20});
        }
        AdaptiveJitterBuffer jb;
        const SimResult r = Simulate(jb, arr);
        CHECK(r.gap_frames == 0);
        CHECK(jb.stats().late == 0 && jb.stats().concealed == 0);
    }
    {
        // 缺帧（上游丢了一帧）：用上一帧衰减重复补，而不是纯静音；之后照常
        AdaptiveJitterBuffer::Config cfg;
        cfg.initial_ms = cfg.min_ms = 40;
        AdaptiveJitterBuffer jb(cfg);
        uint8_t frame[kFrameBytes];
        Loud(frame);
        int16_t pcm[kFrameSamples8k];
        int16_t ref[kFrameSamples8k];
        G711Decode(kCodecPcma, frame, ref, kFrameSamples8k);
        for (uint16_t s : {0, 1, 3, 4, 5}) {  // 2 丢了
            jb.Push(s, s * 160u, frame, kFrameBytes, s * 20u);
        }
        CHECK(jb.Pop(pcm) && jb.Pop(pcm));
        CHECK(!jb.Pop(pcm));  // 2：补偿
        CHECK(jb.stats().concealed == 1 && jb.stats().lost == 1);
        CHECK(pcm[0] != 0 && std::abs(pcm[kFrameSamples8k - 1]) <= std::abs(ref[kFrameSamples8k - 1]));
        CHECK(std::abs(pcm[kFrameSamples8k - 1]) >= std::abs(ref[kFrameSamples8k - 1]) * 8 / 10);  // 约 0.9
        CHECK(jb.Pop(pcm));  // 3
    }
    {
        // 积压：静音帧优先丢弃（不计 overflow）
        AdaptiveJitterBuffer jb;
        uint8_t silence[kFrameBytes];
        std::memset(silence, 0xD5, sizeof(silence));
        int16_t pcm[kFrameSamples8k];
        for (uint16_t s = 0; s < 30; ++s) {  // 时间戳与到达一致（网络不抖），只是播放侧积压
            jb.Push(s, s * 160u, silence, kFrameBytes, s * 20u);
        }
        for (int i = 0; i < 20; ++i) {
            jb.Pop(pcm);
        }
        CHECK(jb.stats().dropped_silence > 0);
        CHECK(jb.stats().overflow == 0);
        CHECK(jb.Depth() <= jb.TargetFrames() + 1);
    }
    {
        // 积压的是语音：每 4 帧压掉 1 帧（交叉淡化），超过硬上限才丢最旧
        AdaptiveJitterBuffer jb;
        uint8_t frame[kFrameBytes];
        Loud(frame);
        int16_t pcm[kFrameSamples8k];
        for (uint16_t s = 0; s < 25; ++s) {
            jb.Push(s, s * 160u, frame, kFrameBytes, s * 20u);
        }
        CHECK(jb.stats().overflow == 0);
        for (int i = 0; i < 40; ++i) {
            jb.Pop(pcm);
        }
        CHECK(jb.stats().compressed == 2);  // 25 帧压到 目标+4 以内：第 4、8 次取帧各压一帧
        CHECK(jb.stats().overflow == 0);
        for (uint16_t s = 25; s < 25 + 47; ++s) {  // 远超硬上限（500+160 ms = 33 帧）
            jb.Push(s, s * 160u, frame, kFrameBytes, s * 20u);
        }
        CHECK(jb.Depth() <= 33 && jb.stats().overflow > 0);
    }
    {
        // 序号大跳变（对端换流）：重置；非 20 ms 帧忽略
        AdaptiveJitterBuffer::Config cfg;
        cfg.initial_ms = cfg.min_ms = 20;
        AdaptiveJitterBuffer jb(cfg);
        uint8_t frame[kFrameBytes];
        Loud(frame);
        int16_t pcm[kFrameSamples8k];
        jb.Push(100, 0, frame, kFrameBytes, 0);
        jb.Push(101, 160, frame, kFrameBytes, 20);
        CHECK(jb.Pop(pcm));
        jb.Push(40000, 999999, frame, kFrameBytes, 40);
        jb.Push(40001, 999999 + 160, frame, kFrameBytes, 60);
        CHECK(jb.stats().resets == 1);
        CHECK(jb.Pop(pcm));
        jb.Push(40002, 0, frame, 80, 80);  // 非 20 ms 帧：忽略
        CHECK(jb.Depth() == 1);
    }
}

// ---------------------------------------------------------------- 媒体探测

static void TestProbe() {
    uint8_t f[kProbeFrameLen];
    std::memset(f, 0xD5, sizeof(f));
    const uint8_t head[10] = {0x02, 0x01, 0x00, 0x07, 0xFF, 0xFF, 0x00, 0x00, 0xEA, 0x4C};
    std::memcpy(f, head, sizeof(head));
    ProbeFrame p;
    CHECK(ParseProbeFrame(f, sizeof(f), p) && p.id == 7 && p.seq == 65535 && p.send_ms == 59980);
    MediaFrame m;
    CHECK(!ParseMediaFrame(f, sizeof(f), m));  // 不会被当成媒体帧
    CHECK(!ParseProbeFrame(f, sizeof(f) - 1, p));
    CHECK(EncodeProbeStart(30) == R"({"type":"media_probe_start","secs":30})");
    CHECK(EncodeProbeStart(600) == R"({"type":"media_probe_start","secs":60})");
    CHECK(EncodeProbeStart(0) == R"({"type":"media_probe_start","secs":1})");

    ProbeReport r;
    const std::string ended =
        R"({"type":"media_probe","state":"ended","probe":3,"secs":30,"sent":1500,"echoed":1498,)"
        R"("rtt_p50":120.5,"rtt_p90":180,"rtt_p99":420,"rtt_max":610,"up_gap_p50":20,"up_gap_p90":35,)"
        R"("up_gap_p99":160,"up_gap_max":400,"up_burst":[900,100,40,10,2,1],"send_gap_max":21.3})";
    CHECK(ParseProbeReport(ended.data(), ended.size(), r));
    CHECK(r.state == "ended" && r.probe == 3 && r.sent == 1500 && r.echoed == 1498);
    CHECK(r.rtt[3] == 610 && r.up_gap[2] == 160 && r.up_burst[0] == 900 && r.up_burst[5] == 1);
    const std::string rej = R"({"type":"media_probe","state":"rejected","reason":"rate_limited"})";
    CHECK(ParseProbeReport(rej.data(), rej.size(), r) && r.reason == "rate_limited");
    const std::string other = R"({"type":"call_state","call":5,"state":"ended"})";
    CHECK(!ParseProbeReport(other.data(), other.size(), r));

    // 记录：每 200 ms 成串到 10 帧；间隔统计、突发直方图与回放对比
    ProbeRecorder rec;
    rec.Begin(0, 1600);
    for (uint32_t i = 0; i < 1500; ++i) {
        ProbeFrame pf;
        pf.id = 3;
        pf.seq = static_cast<uint16_t>(i);
        pf.send_ms = i * 20;
        const int64_t arrive = (static_cast<int64_t>(i / 10) * 200 + 250) * 1000 + (i % 10) * 300;
        CHECK(rec.Record(pf, arrive));
    }
    ProbeFrame stray;
    stray.id = 9;
    CHECK(!rec.Record(stray, 0));  // 别的探测
    CHECK(rec.id() == 3);
    const ProbeRecorder::Summary s = rec.Summarize();
    CHECK(s.received == 1500 && s.missing == 0 && s.duplicates == 0);
    CHECK(s.gap[3] > 196 && s.gap[3] < 200);  // 最大间隔 ≈ 200 − 9×0.3 ms
    CHECK(s.gap[0] < 1);                      // 一半以上的间隔是 0.3 ms
    CHECK(s.burst[4] == 150);                 // 150 串，每串 10 帧
    CHECK(s.delay[3] > 170 && s.delay[3] < 185);
    CHECK(s.adaptive.gap_frames * 5 + 20 < s.legacy.gap_frames);
    CHECK(s.adaptive.overflow == 0 && s.legacy.overflow > 0);
    std::vector<float> v = {5, 1, 3, 2, 4};
    CHECK(PercentileOf(v, 50) == 3 && PercentileOf(v, 99) == 5);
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
    TestAdaptiveJitter();
    TestProbe();
    TestResample();
    TestEcho();
    std::printf("vowifi call tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
