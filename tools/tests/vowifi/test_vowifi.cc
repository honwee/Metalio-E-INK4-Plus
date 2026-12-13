// VoWiFi 远程 SIM 执行器（vowifi_core / vowifi_session）的主机单测。
// 运行：tools/tests/vowifi/run.sh
// 测试向量来源：
//  - 握手签名：用 vohive 仓库 internal/remotesim/proto.go 的 AuthMAC/ServerProof（Go）对下列固定输入算出；
//  - HMAC-SHA256：RFC 4231 测试用例 2；
//  - 白名单用例逐条对照 internal/remotesim/policy_test.go；
//  - 模拟模组按 3GPP TS 27.007（+CCHO/+CGLA/+CCHC）应答，AUTHENTICATE 的 9862 与真机随机挑战一致。
// 所有号码、令牌均为假值。

#include <cJSON.h>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>
#include "business/vowifi/vowifi_core.h"
#include "business/vowifi/vowifi_session.h"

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

#define CHECK_EQ(a, b)                                                          \
    do {                                                                        \
        const auto& va = (a);                                                   \
        const auto& vb = (b);                                                   \
        if (va == vb) {                                                         \
            ++g_passed;                                                         \
        } else {                                                                \
            ++g_failed;                                                         \
            std::printf("FAIL %s:%d  %s != %s\n", __FILE__, __LINE__, #a, #b); \
        }                                                                       \
    } while (0)

static const char kToken[] = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
static const std::string kAuthApdu = "0088008122" "10" + std::string(32, 'A') + "10" + std::string(32, 'B');

static std::string Rep(const char* s, int n) {
    std::string out;
    for (int i = 0; i < n; ++i) {
        out += s;
    }
    return out;
}

// ---------------------------------------------------------------- 签名

static void TestHmac() {
    // RFC 4231 用例 2
    CHECK_EQ(HmacSha256Hex("Jefe", "what do ya want for nothing?"),
             std::string("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
    // 长于块长的密钥先做哈希（RFC 4231 用例 6）
    CHECK_EQ(HmacSha256Hex(std::string(131, '\xaa'), "Test Using Larger Than Block-Size Key - Hash Key First"),
             std::string("60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"));
    // 与 Go 参考实现（proto.go）一致
    const std::string nonce = "6e6f6e63652d6e6f6e63652d6e6f6e63652d6e6f6e63652d6e6f6e63652d3031";
    const std::string cnonce = "636e6f6e63652d636e6f6e63652d3031";
    CHECK_EQ(AuthMac(kToken, "metalio-01", nonce, cnonce),
             std::string("e1c6cb2d66a2813262b651a9fee58bc5b51d7462141e63423376216fdaaeede8"));
    CHECK_EQ(ServerProof(kToken, "metalio-01", nonce, cnonce, "0123456789abcdef"),
             std::string("335f7f2e5623fe4c9e050b6d95f164e2849c06e46c6353b663f2ad690fc85c25"));
    CHECK(AuthMac(kToken, "d", "n", "c") != ServerProof(kToken, "d", "n", "c", ""));  // 域分离
    CHECK(MacEqual("abcd", "abcd"));
    CHECK(!MacEqual("abcd", "abce"));
    CHECK(!MacEqual("abcd", "abc"));
    CHECK(!MacEqual("", ""));
}

// ---------------------------------------------------------------- 白名单（对照 policy_test.go）

static Request Req(const char* op, const std::string& a = "", int ch = 0) {
    Request r;
    r.op = op;
    if (std::strcmp(op, "at") == 0) {
        r.cmd = a;
    } else if (std::strcmp(op, "open") == 0) {
        r.aid = a;
    } else {
        r.apdu = a;
    }
    r.ch = ch;
    return r;
}

static void TestClassify() {
    struct Ok {
        Request req;
        Class want;
    };
    const Ok ok[] = {
        {Req("apdu", kAuthApdu, 1), Class::Authenticate},
        {Req("apdu", "00C0000035", 2), Class::GetResponse},
        {Req("open", "a0000000871004ff49ff0189"), Class::Open},
        {Req("open", "A0000000871002FF44FF128900000100"), Class::Open},
        {Req("close", "", 3), Class::Close},
        {Req("reset"), Class::Reset},
        {Req("at", "AT+CRSM=178,12032,3,4,0"), Class::ReadEfDir},
        {Req("at", "AT+CRSM=178,12032,16,4,0"), Class::ReadEfDir},
        {Req("at", " at+cimi "), Class::ReadImsi},
        {Req("at", "AT+CGSN"), Class::ReadImei},
        {Req("at", "AT+CNUM"), Class::ReadMsisdn},
        {Req("at", "AT+CSCA?"), Class::ReadSmsc},
        {Req("apdu", kAuthApdu + "00", 1), Class::Authenticate},          // 带 Le=00
        {Req("apdu", "01" + kAuthApdu.substr(2), 1), Class::Authenticate},  // 带通道位的 CLA
        {Req("apdu", "41" + kAuthApdu.substr(2), 5), Class::Authenticate},
    };
    for (const auto& c : ok) {
        const Verdict v = Classify(c.req);
        CHECK(v.err == nullptr);
        CHECK(v.cls == c.want);
    }
    const Request bad[] = {
        Req("apdu", kAuthApdu + "01", 1),                         // Le≠00
        Req("apdu", "80" + kAuthApdu.substr(2), 1),               // 专有 CLA
        Req("apdu", "0088008010" + Rep("00", 16), 1),             // P2=80（GSM 上下文）
        Req("apdu", "0088008110" + Rep("00", 16), 1),             // 长度不符
        Req("apdu", "0088008122" "11" + Rep("AA", 16) + "10" + Rep("BB", 16), 1),  // 数据体格式不符
        Req("apdu", "00C0010010", 1),
        Req("apdu", "00C000001000", 1),
        Req("apdu", "00C0000010", 0),   // 基础通道
        Req("apdu", "00C0000010", 20),  // 越界
        Req("apdu", "zz", 1),
        Req("apdu", "00A4040000", 1),   // SELECT
        Req("apdu", "00B0000010", 1),   // READ BINARY
        Req("apdu", "0020000108" + Rep("31", 8), 1),  // VERIFY PIN
        Req("open", "A0000000871002"),  // 短前缀
        Req("open", "A0000000871003FF"),
        Req("open", "A0000005591010FFFFFFFF8900000100"),  // ISD-R（eSIM）不放
        Req("open", "A0000000871002FF44FF12890000010000"), // 超过 16 字节
        Req("at", "AT+CRSM=178,12032,17,4,0"),
        Req("at", "AT+CRSM=178,12032,0,4,0"),
        Req("at", "AT+CRSM=176,28423,0,0,9"),  // READ BINARY EF_IMSI
        Req("at", "AT+CIMI;+CFUN=0"),
        Req("at", "AT+CIMI\r\nAT+CFUN=0"),
        Req("at", "AT+CGLA=1,10,\"00A4040000\""),
        Req("at", "AT+CSIM=10,\"00A4040000\""),
        Req("at", "AT+CMGS=\"10086\""),
        Req("at", "AT+CFUN=0"),
        Req("close", "", 0),
        Req("status"),
        Req("xyz"),
    };
    for (const auto& r : bad) {
        CHECK(Classify(r).err != nullptr);
    }
    CHECK(std::strcmp(Classify(Req("close", "", 0)).err, kErrBadRequest) == 0);
    CHECK(std::strcmp(Classify(Req("apdu", "zz", 1)).err, kErrBadRequest) == 0);
    CHECK(std::strcmp(Classify(Req("at", "AT+CFUN=0")).err, kErrForbidden) == 0);
    Request malformed = Req("apdu", kAuthApdu, 1);
    malformed.malformed = true;
    CHECK(std::strcmp(Classify(malformed).err, kErrBadRequest) == 0);
    CHECK_EQ(NormalizeAt(" at+csca? \r\n"), std::string("AT+CSCA?"));
}

static void TestLimiter() {
    LimitConfig cfg;
    cfg.auth_per_minute = 6;
    cfg.auth_burst = 2;
    cfg.ops_per_minute = 60;
    cfg.ops_burst = 100;
    Limiter l(cfg);
    CHECK(l.Allow(Class::Authenticate, 0));
    CHECK(l.Allow(Class::Authenticate, 0));
    CHECK(!l.Allow(Class::Authenticate, 0));  // 超过突发
    CHECK(l.Allow(Class::GetResponse, 0));     // 不受 auth 桶限制
    CHECK(l.Allow(Class::Authenticate, 10000));  // 6/min → 10 s 补 1 个
    CHECK(!l.Allow(Class::Authenticate, 10000));
    // 默认值：全部操作突发 60
    Limiter d;
    int allowed = 0;
    for (int i = 0; i < 100; ++i) {
        allowed += d.Allow(Class::ReadImsi, 1000) ? 1 : 0;
    }
    CHECK_EQ(allowed, 60);
}

// ---------------------------------------------------------------- 模拟模组

class FakeModem : public uicc::AtPort {
public:
    std::vector<std::string> log;
    std::map<int, bool> open;
    int next_channel = 1;
    bool t0 = true;
    bool fail_all = false;

    bool Exec(const std::string& command, std::string& response, uint32_t timeout_ms) override {
        log.push_back(command);
        last_timeout = timeout_ms;
        if (fail_all) {
            response = "\r\n+CME ERROR: 13\r\n";
            return false;
        }
        if (command == "AT+CIMI") {
            response = "\r\n001010000000001\r\n\r\nOK\r\n";
            return true;
        }
        if (command.rfind("AT+CCHO=\"", 0) == 0) {
            const int ch = next_channel++;
            open[ch] = true;
            response = "\r\n+CCHO: " + std::to_string(ch) + "\r\n\r\nOK\r\n";
            return true;
        }
        if (command.rfind("AT+CCHC=", 0) == 0) {
            const int ch = std::atoi(command.c_str() + 8);
            if (!open.count(ch)) {
                response = "\r\n+CME ERROR: 21\r\n";
                return false;
            }
            open.erase(ch);
            response = "\r\nOK\r\n";
            return true;
        }
        if (command.rfind("AT+CGLA=", 0) == 0) {
            const size_t q = command.find('"');
            const std::string apdu = command.substr(q + 1, command.size() - q - 2);
            if (apdu.compare(2, 2, "88") == 0) {
                if (apdu.find(Rep("CC", 16)) != std::string::npos) {
                    response = "\r\n+CGLA: 4,\"9862\"\r\n\r\nOK\r\n";  // 随机挑战：MAC 失败
                } else if (t0) {
                    response = "\r\n+CGLA: 4,\"6135\"\r\n\r\nOK\r\n";
                } else {
                    response = "\r\n+CGLA: 12,\"DB0211229000\"\r\n\r\nOK\r\n";
                }
                return true;
            }
            if (apdu.compare(2, 2, "C0") == 0) {
                response = "\r\n+CGLA: 12,\"DB0211229000\"\r\n\r\nOK\r\n";
                return true;
            }
            response = "\r\n+CGLA: 4,\"6D00\"\r\n\r\nOK\r\n";
            return true;
        }
        response = "\r\nERROR\r\n";
        return false;
    }
    uint32_t last_timeout = 0;
};

static void TestExecutor() {
    FakeModem modem;
    AtBackend backend(modem);
    Executor ex(backend);
    Class cls = Class::None;

    Request r = Req("at", " at+cimi ");
    r.id = 1;
    Response resp = ex.Handle(r, 0, kRequestBudgetMs, cls);
    CHECK(resp.ok);
    CHECK(cls == Class::ReadImsi);
    CHECK_EQ(modem.log.back(), std::string("AT+CIMI"));  // 下发规范化后的命令
    CHECK_EQ(modem.last_timeout, kAtTimeoutMs);
    CHECK(resp.resp.find("OK") != std::string::npos);

    // 白名单外的 AT 不会到模组
    const size_t before = modem.log.size();
    resp = ex.Handle(Req("at", "AT+CFUN=0"), 0, kRequestBudgetMs, cls);
    CHECK(!resp.ok);
    CHECK_EQ(resp.err, std::string(kErrForbidden));
    CHECK_EQ(modem.log.size(), before);

    // 别人的通道（例如 eSIM 打开的 2 号）：不能用，也不能关
    resp = ex.Handle(Req("apdu", "00C0000010", 2), 0, kRequestBudgetMs, cls);
    CHECK_EQ(resp.err, std::string(kErrForbidden));
    resp = ex.Handle(Req("close", "", 2), 0, kRequestBudgetMs, cls);
    CHECK_EQ(resp.err, std::string(kErrForbidden));
    CHECK_EQ(modem.log.size(), before);

    resp = ex.Handle(Req("open", "a0000000871002ff44ff128900000100"), 0, kRequestBudgetMs, cls);
    CHECK(resp.ok);
    CHECK_EQ(resp.ch, 1);
    CHECK_EQ(modem.log.back(), std::string("AT+CCHO=\"A0000000871002FF44FF128900000100\""));
    CHECK_EQ(ex.open_count(), size_t(1));

    // CLA 原样透传（不改写），长度为十六进制字符数
    resp = ex.Handle(Req("apdu", kAuthApdu, 1), 0, 3000, cls);
    CHECK(resp.ok);
    CHECK_EQ(resp.sw, std::string("6135"));  // 61xx 不在设备处理，交给服务器
    CHECK_EQ(resp.data, std::string(""));
    CHECK_EQ(modem.log.back(), "AT+CGLA=1,78,\"" + kAuthApdu + "\"");
    CHECK_EQ(modem.last_timeout, uint32_t(3000));  // 预算小于 8 s 时取预算
    resp = ex.Handle(Req("apdu", "00C0000035", 1), 0, kRequestBudgetMs, cls);
    CHECK(resp.ok);
    CHECK_EQ(resp.sw, std::string("9000"));
    CHECK_EQ(resp.data, std::string("DB021122"));

    // 预算耗尽：不再下发
    const size_t n = modem.log.size();
    resp = ex.Handle(Req("apdu", "00C0000035", 1), 0, 100, cls);
    CHECK_EQ(resp.err, std::string(kErrModem));
    CHECK_EQ(modem.log.size(), n);

    // reset 只关自己的通道
    resp = ex.Handle(Req("open", "A0000000871004FF49FF0189"), 0, kRequestBudgetMs, cls);
    CHECK_EQ(resp.ch, 2);
    resp = ex.Handle(Req("reset"), 0, kRequestBudgetMs, cls);
    CHECK(resp.ok);
    CHECK_EQ(ex.open_count(), size_t(0));
    CHECK(modem.open.empty());

    // 模组错误回传原文
    resp = ex.Handle(Req("open", "A0000000871002FF44FF128900000100"), 0, kRequestBudgetMs, cls);
    modem.fail_all = true;
    resp = ex.Handle(Req("apdu", kAuthApdu, 3), 0, kRequestBudgetMs, cls);
    CHECK_EQ(resp.err, std::string(kErrModem));
    CHECK_EQ(resp.msg, std::string("+CME ERROR: 13"));
    resp = ex.Handle(Req("at", "AT+CNUM"), 0, kRequestBudgetMs, cls);
    CHECK_EQ(resp.msg, std::string("+CME ERROR: 13"));
    modem.fail_all = false;
    ex.CloseAll();
    CHECK(modem.open.empty());

    // 限频：AUTHENTICATE 突发 10 次后拒绝（不到模组）
    resp = ex.Handle(Req("open", "A0000000871002FF44FF128900000100"), 100000, kRequestBudgetMs, cls);
    const int ch = resp.ch;
    int limited = 0;
    for (int i = 0; i < 12; ++i) {
        resp = ex.Handle(Req("apdu", kAuthApdu, ch), 100000, kRequestBudgetMs, cls);
        limited += resp.err == kErrRateLimited ? 1 : 0;
    }
    CHECK_EQ(limited, 2);
    ex.CloseAll();
}

// ---------------------------------------------------------------- 编解码

static void TestCodec() {
    Inbound in;
    const char* challenge = "{\"type\":\"challenge\",\"proto\":\"metalio-sim/1\",\"nonce\":\"abc\"}";
    CHECK(ParseInbound(challenge, std::strlen(challenge), in));
    CHECK(in.kind == InKind::Challenge);
    CHECK_EQ(in.nonce, std::string("abc"));
    const char* ready = "{\"type\":\"ready\",\"proto\":\"metalio-sim/1\",\"session\":\"s1\",\"proof\":\"p\",\"ping_sec\":15}";
    CHECK(ParseInbound(ready, std::strlen(ready), in));
    CHECK(in.kind == InKind::Ready);
    CHECK_EQ(in.ping_sec, 15);
    const char* error = "{\"type\":\"error\",\"err\":\"auth_failed\"}";
    CHECK(ParseInbound(error, std::strlen(error), in));
    CHECK(in.kind == InKind::Error);
    const char* status = "{\"type\":\"status\",\"state\":\"registered\",\"t\":1765600000}";
    CHECK(ParseInbound(status, std::strlen(status), in));
    CHECK(in.kind == InKind::Status);
    CHECK_EQ(in.state, std::string("registered"));
    const char* apdu = "{\"id\":7,\"op\":\"apdu\",\"args\":{\"ch\":1,\"apdu\":\"00C0000035\"}}";
    CHECK(ParseInbound(apdu, std::strlen(apdu), in));
    CHECK(in.kind == InKind::Request);
    CHECK_EQ(in.req.id, uint64_t(7));
    CHECK_EQ(in.req.ch, 1);
    CHECK(!in.req.malformed);
    const char* reset = "{\"id\":9,\"op\":\"reset\"}";
    CHECK(ParseInbound(reset, std::strlen(reset), in));
    CHECK_EQ(in.req.op, std::string("reset"));
    const char* bad_ch = "{\"id\":8,\"op\":\"close\",\"args\":{\"ch\":1.5}}";
    CHECK(ParseInbound(bad_ch, std::strlen(bad_ch), in));
    CHECK(in.req.malformed);
    CHECK_EQ(in.req.id, uint64_t(8));
    const char* bad_cmd = "{\"id\":8,\"op\":\"at\",\"args\":{\"cmd\":5}}";
    CHECK(ParseInbound(bad_cmd, std::strlen(bad_cmd), in));
    CHECK(in.req.malformed);
    CHECK(!ParseInbound("not json", 8, in));
    CHECK(!ParseInbound("{\"id\":1}", 8, in));

    Response r;
    r.id = 12;
    r.ok = true;
    r.resp = "\r\n+CNUM: \"\",\"+447700900123\",145\r\n\r\nOK\r\n";
    const std::string json = EncodeResponse(r);
    cJSON* parsed = cJSON_Parse(json.c_str());
    CHECK(parsed != nullptr);
    if (parsed != nullptr) {
        CHECK_EQ(cJSON_GetObjectItem(parsed, "id")->valueint, 12);
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(parsed, "ok")));
        CHECK_EQ(std::string(cJSON_GetObjectItem(parsed, "resp")->valuestring), r.resp);
        CHECK(cJSON_GetObjectItem(parsed, "ch") == nullptr);   // 0 值省略（同 Go omitempty）
        CHECK(cJSON_GetObjectItem(parsed, "err") == nullptr);
        cJSON_Delete(parsed);
    }
    Response f;
    f.id = 3;
    f.err = kErrForbidden;
    f.msg = "x";
    CHECK_EQ(EncodeResponse(f), std::string("{\"id\":3,\"ok\":false,\"err\":\"forbidden\",\"msg\":\"x\"}"));
    Response o;
    o.id = 4;
    o.ok = true;
    o.ch = 2;
    CHECK_EQ(EncodeResponse(o), std::string("{\"id\":4,\"ok\":true,\"ch\":2}"));
    const std::string auth = EncodeAuth("metalio-01", "cn", "mac", "fw1", "ready");
    CHECK_EQ(auth, std::string("{\"type\":\"auth\",\"device\":\"metalio-01\",\"cnonce\":\"cn\",\"mac\":\"mac\",\"fw\":\"fw1\","
                               "\"sim\":\"ready\"}"));
}

static void TestConfig() {
    Config cfg;
    CHECK(ParseConfigText("\xEF\xBB\xBFmetalio-01\r\n" + std::string(kToken) + "\r\n", cfg));
    CHECK_EQ(cfg.device, std::string("metalio-01"));
    CHECK_EQ(cfg.token, std::string(kToken));
    CHECK_EQ(cfg.host, std::string("metalio.au56.com"));
    CHECK_EQ(cfg.port, 443);
    CHECK_EQ(cfg.path, std::string("/sim"));
    CHECK(ParseConfigText("# 注释\n\nmetalio-02\n" + std::string(kToken) + "\nwss://relay.example.com:8443/x/sim\n", cfg));
    CHECK_EQ(cfg.host, std::string("relay.example.com"));
    CHECK_EQ(cfg.port, 8443);
    CHECK_EQ(cfg.path, std::string("/x/sim"));
    CHECK(!ParseConfigText("metalio-01\n", cfg));                         // 缺令牌
    CHECK(!ParseConfigText("metalio-01\nshort\n", cfg));                  // 令牌太短
    CHECK(!ParseConfigText("metalio-01\n" + std::string(64, 'z') + "\n", cfg));  // 不是 hex
    CHECK(!ParseConfigText("bad id\n" + std::string(kToken) + "\n", cfg));
    CHECK(!ParseConfigText("metalio-01\n" + std::string(kToken) + "\nws://plain.example.com/sim\n", cfg));  // 只接受 wss
    std::string host, path;
    int port = 0;
    CHECK(ParseWssUrl("wss://a.b", host, port, path));
    CHECK_EQ(path, std::string("/"));
    CHECK(!ParseWssUrl("wss://a.b:0/x", host, port, path));
    CHECK(!ParseWssUrl("wss://a b/x", host, port, path));
    CHECK(!ParseWssUrl("wss://a.b/x y", host, port, path));
}

static RequestLog Log(Class cls, bool ok, const char* sw, const char* data, uint64_t start, uint64_t end) {
    Response r;
    r.ok = ok;
    r.sw = sw;
    r.data = data;
    if (!ok) {
        r.err = kErrModem;
    }
    return MakeRequestLog(cls, r, start, end);
}

static void TestAuthTracker() {
    AuthTracker t;
    CHECK(!t.Feed(Log(Class::Open, true, "", "", 0, 10)));
    CHECK(!t.Feed(Log(Class::Authenticate, true, "6135", "", 100, 400)));
    CHECK(t.pending());
    CHECK(t.Feed(Log(Class::GetResponse, true, "9000", "DB08AA", 500, 700)));
    CHECK(!t.pending());
    CHECK(t.last().result == AuthResult::Success);
    CHECK_EQ(t.last().ms, uint32_t(600));
    CHECK_EQ(t.count(), uint32_t(1));
    CHECK(t.Feed(Log(Class::Authenticate, true, "9862", "", 1000, 1200)));
    CHECK(t.last().result == AuthResult::MacFailure);
    CHECK_EQ(t.last().sw, uint16_t(0x9862));
    CHECK(!t.Feed(Log(Class::Authenticate, true, "6110", "", 2000, 2100)));
    CHECK(t.Feed(Log(Class::GetResponse, true, "9000", "DC0E", 2200, 2300)));
    CHECK(t.last().result == AuthResult::SyncFailure);
    CHECK(t.Feed(Log(Class::Authenticate, true, "9000", "DB10", 3000, 3100)));  // 非 T=0 卡直接给数据
    CHECK(t.last().result == AuthResult::Success);
    CHECK(t.Feed(Log(Class::Authenticate, false, "", "", 4000, 4100)));
    CHECK(t.last().result == AuthResult::Failed);
    CHECK(!t.Feed(Log(Class::Authenticate, true, "6135", "", 5000, 5100)));
    CHECK(!t.Feed(Log(Class::Close, true, "", "", 5200, 5300)));
    CHECK(!t.pending());
    CHECK_EQ(t.count(), uint32_t(6));
}

// ---------------------------------------------------------------- 会话（内存里的假中继）

// 服务端视角：解客户端帧（必须带掩码），发不带掩码的服务端帧
static bool ParseClientFrame(std::string& buf, uint8_t& opcode, std::string& payload) {
    if (buf.size() < 2) {
        return false;
    }
    const uint8_t b0 = static_cast<uint8_t>(buf[0]);
    const uint8_t b1 = static_cast<uint8_t>(buf[1]);
    if (!(b1 & 0x80)) {
        std::printf("FAIL 客户端帧没有掩码\n");
        ++g_failed;
        return false;
    }
    size_t len = b1 & 0x7F;
    size_t pos = 2;
    if (len == 126) {
        if (buf.size() < 4) {
            return false;
        }
        len = (static_cast<uint8_t>(buf[2]) << 8) | static_cast<uint8_t>(buf[3]);
        pos = 4;
    }
    if (buf.size() < pos + 4 + len) {
        return false;
    }
    const uint8_t* mask = reinterpret_cast<const uint8_t*>(buf.data() + pos);
    payload.assign(buf, pos + 4, len);
    for (size_t i = 0; i < len; ++i) {
        payload[i] = static_cast<char>(payload[i] ^ mask[i & 3]);
    }
    opcode = b0 & 0x0F;
    buf.erase(0, pos + 4 + len);
    return true;
}

static std::string ServerFrame(uint8_t opcode, const std::string& payload) {
    std::string f;
    f.push_back(static_cast<char>(0x80 | opcode));
    if (payload.size() < 126) {
        f.push_back(static_cast<char>(payload.size()));
    } else {
        f.push_back(126);
        f.push_back(static_cast<char>(payload.size() >> 8));
        f.push_back(static_cast<char>(payload.size() & 0xFF));
    }
    return f + payload;
}

enum class RelayMode { Honest, WrongProof, Reject, RequestBeforeReady };

class FakeRelay : public Link, public SessionHost {
public:
    RelayMode mode = RelayMode::Honest;
    std::deque<std::string> script;  // 握手后依次发给设备的文本帧（"PING"、"CLOSE" 为控制帧）
    std::vector<std::string> responses;
    std::vector<std::string> pongs;
    std::vector<std::string> statuses;
    std::vector<RequestLog> logs;
    bool upgrade_ok = false;
    bool saw_origin = false;
    bool got_close = false;
    bool ready_seen = false;
    uint64_t now = 1000;
    std::string nonce = Rep("ab", 32);

    // Link
    int Read(uint8_t* buf, size_t cap, int timeout_ms) override {
        if (ready_seen && timeout_ms < min_wait) {
            min_wait = timeout_ms;
        }
        if (out_.empty()) {
            Feed();
        }
        if (out_.empty()) {
            now += static_cast<uint64_t>(timeout_ms);
            return 0;
        }
        const size_t n = out_.size() < cap ? out_.size() : cap;
        std::memcpy(buf, out_.data(), n);
        out_.erase(0, n);
        return static_cast<int>(n);
    }
    bool Write(const uint8_t* buf, size_t len) override {
        write_sizes.push_back(len);
        in_.append(reinterpret_cast<const char*>(buf), len);
        if (!upgraded_) {
            const size_t end = in_.find("\r\n\r\n");
            if (end == std::string::npos) {
                return true;
            }
            const std::string head = in_.substr(0, end);
            in_.erase(0, end + 4);
            upgraded_ = true;
            upgrade_ok = head.rfind("GET /sim HTTP/1.1\r\n", 0) == 0 && head.find("Sec-WebSocket-Key: ") != std::string::npos &&
                         head.find("Upgrade: websocket") != std::string::npos;
            saw_origin = head.find("Origin:") != std::string::npos;
            // 101 与 challenge 放在同一段里，检验头后剩余字节的处理
            out_ += "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n";
            out_ += ServerFrame(1, "{\"type\":\"challenge\",\"proto\":\"metalio-sim/1\",\"nonce\":\"" + nonce + "\"}");
            return true;
        }
        uint8_t op = 0;
        std::string payload;
        while (ParseClientFrame(in_, op, payload)) {
            OnClientFrame(op, payload);
        }
        return true;
    }

    // SessionHost
    uint64_t NowMs() override { return now; }
    void Random(void* out, size_t n) override {
        for (size_t i = 0; i < n; ++i) {
            static_cast<uint8_t*>(out)[i] = static_cast<uint8_t>(rand_++ * 37 + 11);
        }
    }
    bool ShouldStop() override { return stop; }
    void OnReady(int) override { ready_seen = true; }
    void OnStatus(const std::string& s) override { statuses.push_back(s); }
    void OnRequest(const RequestLog& log, size_t) override { logs.push_back(log); }
    bool stop = false;

    // 通话通道
    std::vector<std::string> typed;        // 设备收到的带 type 的其他文本帧
    std::vector<std::string> bins_in;      // 设备收到的二进制帧
    std::vector<std::string> client_bins;  // 设备发出的二进制帧
    std::deque<std::string> out_texts;     // Pump 时由设备发出
    std::deque<std::string> out_bins;
    int pump_ms = 500;
    int pump_calls = 0;
    bool batch = false;                // Pump 时合并发送
    std::vector<size_t> write_sizes;   // 每次 Link::Write 的字节数
    int min_wait = 1 << 30;
    bool pump_before_ready = false;
    void OnTyped(const char* text, size_t len) override { typed.emplace_back(text, len); }
    void OnBinary(const uint8_t* data, size_t len) override {
        bins_in.emplace_back(reinterpret_cast<const char*>(data), len);
    }
    int Pump(FrameSink& sink) override {
        ++pump_calls;
        pump_before_ready |= !ready_seen;
        if (batch) {
            sink.BeginBatch();
        }
        while (!out_texts.empty()) {
            if (!sink.SendText(out_texts.front())) {
                return -1;
            }
            out_texts.pop_front();
        }
        while (!out_bins.empty()) {
            const std::string& b = out_bins.front();
            if (!sink.SendBinary(reinterpret_cast<const uint8_t*>(b.data()), b.size())) {
                return -1;
            }
            out_bins.pop_front();
        }
        if (batch && !sink.EndBatch()) {
            return -1;
        }
        return pump_ms;
    }

private:
    void OnClientFrame(uint8_t op, const std::string& payload) {
        if (op == 0xA) {
            pongs.push_back(payload);
            return;
        }
        if (op == 0x8) {
            got_close = true;
            return;
        }
        if (op == 0x2) {
            client_bins.push_back(payload);
            return;
        }
        cJSON* obj = cJSON_Parse(payload.c_str());
        if (obj == nullptr) {
            return;
        }
        const cJSON* type = cJSON_GetObjectItem(obj, "type");
        if (cJSON_IsString(type) && std::strcmp(type->valuestring, "auth") == 0) {
            const std::string device = cJSON_GetObjectItem(obj, "device")->valuestring;
            const std::string cnonce = cJSON_GetObjectItem(obj, "cnonce")->valuestring;
            const std::string mac = cJSON_GetObjectItem(obj, "mac")->valuestring;
            auth_ok_ = cnonce.size() >= 32 && MacEqual(AuthMac(kToken, device, nonce, cnonce), mac);
            if (mode == RelayMode::Reject || !auth_ok_) {
                out_ += ServerFrame(1, "{\"type\":\"error\",\"err\":\"auth_failed\"}");
                out_ += ServerFrame(8, std::string("\x03\xF0", 2));
            } else if (mode == RelayMode::RequestBeforeReady) {
                out_ += ServerFrame(1, "{\"id\":1,\"op\":\"at\",\"args\":{\"cmd\":\"AT+CIMI\"}}");
            } else {
                const std::string session = "0123456789abcdef";
                std::string proof = ServerProof(kToken, device, nonce, cnonce, session);
                if (mode == RelayMode::WrongProof) {
                    proof = ServerProof("ff" + std::string(kToken).substr(2), device, nonce, cnonce, session);
                }
                out_ += ServerFrame(1, "{\"type\":\"ready\",\"proto\":\"metalio-sim/1\",\"session\":\"" + session +
                                           "\",\"proof\":\"" + proof + "\",\"ping_sec\":15}");
                handshaken_ = true;
            }
        } else {
            responses.push_back(payload);
        }
        cJSON_Delete(obj);
    }

    // 设备每应答一条（或空闲时），送出脚本里的下一帧
    void Feed() {
        if (!handshaken_ || script.empty() || responses.size() < sent_requests_) {
            return;
        }
        const std::string next = script.front();
        script.pop_front();
        if (next == "PING") {
            out_ += ServerFrame(9, "hb");
        } else if (next == "CLOSE") {
            out_ += ServerFrame(8, std::string("\x03\xE8", 2));
        } else if (next == "SILENCE") {
            silence_ = true;
        } else if (next.rfind("BIN:", 0) == 0) {
            out_ += ServerFrame(2, next.substr(4));
        } else {
            out_ += ServerFrame(1, next);
            if (next.find("\"op\"") != std::string::npos) {
                ++sent_requests_;
            }
        }
    }

    std::string in_;
    std::string out_;
    bool upgraded_ = false;
    bool handshaken_ = false;
    bool auth_ok_ = false;
    bool silence_ = false;
    size_t sent_requests_ = 0;
    uint32_t rand_ = 1;
};

static SessionParams Params() {
    SessionParams p;
    p.host = "metalio.au56.com";
    p.path = "/sim";
    p.device = "metalio-01";
    p.token = kToken;
    p.fw = "test";
    p.sim = "ready";
    return p;
}

static void TestSessionHonest() {
    FakeRelay relay;
    FakeModem modem;
    AtBackend backend(modem);
    Executor ex(backend);
    relay.script = {
        "PING",
        "{\"type\":\"status\",\"state\":\"registered\"}",
        "{\"id\":1,\"op\":\"at\",\"args\":{\"cmd\":\"AT+CIMI\"}}",
        "{\"id\":2,\"op\":\"open\",\"args\":{\"aid\":\"A0000000871002FF44FF128900000100\"}}",
        "{\"id\":3,\"op\":\"apdu\",\"args\":{\"ch\":1,\"apdu\":\"" + kAuthApdu + "\"}}",
        "{\"id\":4,\"op\":\"apdu\",\"args\":{\"ch\":1,\"apdu\":\"00C0000035\"}}",
        "{\"id\":5,\"op\":\"at\",\"args\":{\"cmd\":\"AT+CFUN=0\"}}",
        "{\"id\":6,\"op\":\"apdu\",\"args\":{\"ch\":7,\"apdu\":\"00C0000035\"}}",
        "{\"id\":7,\"op\":\"open\",\"args\":{\"aid\":\"A0000000871004FF49FF0189\"}}",
        "CLOSE",
    };
    const SessionEnd end = RunSession(relay, ex, relay, Params());
    CHECK(end == SessionEnd::PeerClosed);
    CHECK(relay.upgrade_ok);
    CHECK(!relay.saw_origin);
    CHECK(relay.ready_seen);
    CHECK_EQ(relay.pongs.size(), size_t(1));
    if (!relay.pongs.empty()) {
        CHECK_EQ(relay.pongs[0], std::string("hb"));
    }
    CHECK_EQ(relay.statuses.size(), size_t(1));
    CHECK_EQ(relay.responses.size(), size_t(7));
    if (relay.responses.size() == 7) {
        CHECK(relay.responses[0].find("\"id\":1,\"ok\":true") != std::string::npos);
        CHECK(relay.responses[1].find("\"ch\":1") != std::string::npos);
        CHECK(relay.responses[2].find("\"sw\":\"6135\"") != std::string::npos);
        CHECK(relay.responses[3].find("\"data\":\"DB021122\"") != std::string::npos);
        CHECK(relay.responses[4].find("\"err\":\"forbidden\"") != std::string::npos);
        CHECK(relay.responses[5].find("\"err\":\"forbidden\"") != std::string::npos);
        CHECK(relay.responses[6].find("\"ch\":2") != std::string::npos);
    }
    CHECK_EQ(relay.logs.size(), size_t(7));
    // 断线后由调用方关闭本会话打开的全部通道
    CHECK_EQ(ex.open_count(), size_t(2));
    ex.CloseAll();
    CHECK(modem.open.empty());
    AuthTracker tracker;
    for (const auto& log : relay.logs) {
        tracker.Feed(log);
    }
    CHECK(tracker.last().result == AuthResult::Success);
}

static void TestSessionImpostor(RelayMode mode, SessionEnd want) {
    FakeRelay relay;
    relay.mode = mode;
    FakeModem modem;
    AtBackend backend(modem);
    Executor ex(backend);
    relay.script = {"{\"id\":1,\"op\":\"at\",\"args\":{\"cmd\":\"AT+CIMI\"}}"};
    const SessionEnd end = RunSession(relay, ex, relay, Params());
    CHECK(end == want);
    CHECK(modem.log.empty());  // 校验通过前不执行任何命令
    CHECK(relay.responses.empty());
    CHECK(!relay.ready_seen);
}

static void TestSessionWrongToken() {
    FakeRelay relay;
    FakeModem modem;
    AtBackend backend(modem);
    Executor ex(backend);
    SessionParams p = Params();
    p.token = "ff" + std::string(kToken).substr(2);
    CHECK(RunSession(relay, ex, relay, p) == SessionEnd::AuthRejected);
    CHECK(modem.log.empty());
}

static void TestSessionIdleAndStop() {
    {
        FakeRelay relay;
        FakeModem modem;
        AtBackend backend(modem);
        Executor ex(backend);
        relay.script = {"SILENCE"};
        const uint64_t start = relay.now;
        CHECK(RunSession(relay, ex, relay, Params()) == SessionEnd::IdleTimeout);
        CHECK(relay.now - start >= 45000);  // 3 × ping_sec
        CHECK(relay.now - start < 47000);
    }
    {
        FakeRelay relay;
        FakeModem modem;
        AtBackend backend(modem);
        Executor ex(backend);
        relay.stop = true;
        CHECK(RunSession(relay, ex, relay, Params()) == SessionEnd::Stopped);
    }
}

// 通话通道：二进制帧与带 type 的文本帧交给宿主，Pump 发出的控制与媒体帧按序上行，SIM 请求照常执行；
// 握手完成前不调用 Pump；通话中读等待片按 Pump 返回值缩短。
static void TestSessionCallChannel() {
    FakeRelay relay;
    FakeModem modem;
    AtBackend backend(modem);
    Executor ex(backend);
    std::string media(10 + 160, '\x55');
    media[0] = 0x01;
    media[1] = 8;
    relay.script = {
        "{\"type\":\"call_invite\",\"call\":7,\"from\":\"+10000000000\"}",
        "BIN:" + media,
        "{\"id\":1,\"op\":\"at\",\"args\":{\"cmd\":\"AT+CIMI\"}}",
        "CLOSE",
    };
    relay.out_texts = {"{\"type\":\"call_answer\",\"call\":7}"};
    std::string up(10 + 160, '\x2A');
    up[0] = 0x01;
    relay.out_bins = {up};
    relay.pump_ms = 10;
    const SessionEnd end = RunSession(relay, ex, relay, Params());
    CHECK(end == SessionEnd::PeerClosed);
    CHECK(!relay.pump_before_ready);
    CHECK(relay.pump_calls > 0);
    CHECK(relay.min_wait <= 10);  // 通话中读等待片按 Pump 返回值缩短
    CHECK_EQ(relay.typed.size(), size_t(1));
    if (!relay.typed.empty()) {
        CHECK(relay.typed[0].find("call_invite") != std::string::npos);
    }
    CHECK_EQ(relay.bins_in.size(), size_t(1));
    if (!relay.bins_in.empty()) {
        CHECK(relay.bins_in[0] == media);
    }
    CHECK_EQ(relay.client_bins.size(), size_t(1));
    if (!relay.client_bins.empty()) {
        CHECK(relay.client_bins[0] == up);
    }
    bool answered = false;
    bool cimi = false;
    for (const auto& r : relay.responses) {
        answered |= r.find("call_answer") != std::string::npos;
        cimi |= r.find("\"id\":1,\"ok\":true") != std::string::npos;
    }
    CHECK(answered);
    CHECK(cimi);
}

// 合并发送：一次 Pump 里排队的控制与媒体帧拼成一次 Link::Write，中继按序收到完整的各帧
static void TestSessionBatchedSend() {
    FakeRelay relay;
    FakeModem modem;
    AtBackend backend(modem);
    Executor ex(backend);
    relay.script = {"{\"type\":\"call_invite\",\"call\":7}", "CLOSE"};
    relay.out_texts = {"{\"type\":\"call_answer\",\"call\":7}"};
    std::vector<std::string> ups;
    for (int i = 0; i < 3; ++i) {
        std::string up(10 + 160, static_cast<char>(0x30 + i));
        up[0] = 0x01;
        ups.push_back(up);
        relay.out_bins.push_back(up);
    }
    relay.batch = true;
    relay.pump_ms = 10;
    CHECK(RunSession(relay, ex, relay, Params()) == SessionEnd::PeerClosed);
    CHECK(relay.client_bins == ups);
    bool combined = false;
    for (size_t n : relay.write_sizes) {
        combined |= n >= 3 * (170 + 6) + 6;  // 3 个媒体帧 + 1 个控制帧（各带 WS 头与掩码）
    }
    CHECK(combined);
    bool answered = false;
    for (const auto& r : relay.responses) {
        answered |= r.find("call_answer") != std::string::npos;
    }
    CHECK(answered);
}

int main() {
    TestHmac();
    TestClassify();
    TestLimiter();
    TestExecutor();
    TestCodec();
    TestConfig();
    TestAuthTracker();
    TestSessionHonest();
    TestSessionImpostor(RelayMode::WrongProof, SessionEnd::ProofMismatch);
    TestSessionImpostor(RelayMode::RequestBeforeReady, SessionEnd::ProofMismatch);
    TestSessionImpostor(RelayMode::Reject, SessionEnd::AuthRejected);
    TestSessionWrongToken();
    TestSessionIdleAndStop();
    TestSessionCallChannel();
    TestSessionBatchedSend();
    std::printf("vowifi tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
