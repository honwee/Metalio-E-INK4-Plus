// 短信 PDU 编解码、会话拼接与调试 AT 白名单/脱敏的主机单测。
// 运行：tools/tests/sms/run.sh
// 期望值来源：dreamfabric.com/sms 公开示例（hellohello），其余由独立的 gen_vectors.py 生成交叉验证。

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include "business/telephony/sms_at_policy.h"
#include "business/telephony/sms_model.h"
#include "business/telephony/sms_pdu.h"

static int g_failed = 0;
static int g_passed = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (cond) {                                                              \
            ++g_passed;                                                          \
        } else {                                                                 \
            ++g_failed;                                                          \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);          \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                                                  \
    do {                                                                                                \
        const auto& va = (a);                                                                           \
        const auto& vb = (b);                                                                           \
        if (va == vb) {                                                                                 \
            ++g_passed;                                                                                 \
        } else {                                                                                        \
            ++g_failed;                                                                                 \
            std::printf("FAIL %s:%d  %s == %s\n", __FILE__, __LINE__, #a, #b);                          \
        }                                                                                               \
    } while (0)

static void TestDreamfabricDeliver() {
    sms::Deliver d;
    CHECK(sms::DecodePdu("07917283010010F5040BC87238880900F10000993092516195800AE8329BFD4697D9EC37", d));
    CHECK(d.type == sms::PduType::Deliver);
    CHECK_EQ(d.smsc, std::string("+27381000015"));
    CHECK_EQ(d.sender, std::string("27838890001"));  // TOA C8：非国际格式，不加 +
    CHECK_EQ(d.text, std::string("hellohello"));
    CHECK(d.alphabet == sms::Alphabet::Gsm7);
    CHECK_EQ(d.timestamp, int64_t(922713419));  // 1999-03-29 15:16:59 +02:00
    CHECK(!d.concat.present);
}

static void TestDreamfabricSubmit() {
    std::vector<sms::SubmitPdu> out;
    CHECK(sms::EncodeSubmit("+46708251358", "hellohello", 0, out));
    CHECK_EQ(out.size(), size_t(1));
    if (!out.empty()) {
        CHECK_EQ(out[0].hex, std::string("0011000B916407281553F80000AA0AE8329BFD4697D9EC37"));
        CHECK_EQ(out[0].tpdu_length, 23);
    }
}

static const char* kUcs2Cn = "00040D91683108108300F00008425060708090400A4F60597DFF0C4E16754C";

static void TestUcs2Chinese() {
    sms::Deliver d;
    CHECK(sms::DecodePdu(kUcs2Cn, d));
    CHECK_EQ(d.sender, std::string("+8613800138000"));
    CHECK_EQ(d.sender_toa, uint8_t(0x91));
    CHECK(d.alphabet == sms::Alphabet::Ucs2);
    CHECK_EQ(d.text, std::string("你好，世界"));
    CHECK_EQ(d.timestamp, int64_t(1714975689));  // 2024-05-06 07:08:09 +01:00
}

static void TestAlnumSender() {
    sms::Deliver d;
    CHECK(sms::DecodePdu("00040ED0436A113F2EB30100004250607080904020D9775D0E1287D961F7B80C4ACF41819A0B06036D78C5AA14B4296F7C",
                         d));
    CHECK(d.sender_alnum);
    CHECK_EQ(d.sender_toa, uint8_t(0xD0));
    CHECK_EQ(d.sender, std::string("CTExcel"));
    CHECK_EQ(d.text, std::string("Your balance is £5.00 [EUR €]"));  // 含扩展表字符
}

static void TestUkNumber() {
    sms::Deliver d;
    CHECK(sms::DecodePdu("00040C914477000910320000425060708090400AC834C82C7FB741D525", d));
    CHECK_EQ(d.sender, std::string("+447700900123"));
    CHECK_EQ(d.text, std::string("Hi from UK"));
}

static void TestSubmitToa() {
    std::vector<sms::SubmitPdu> out;
    CHECK(sms::EncodeSubmit("+86 138-0013-8000", "你好", 0, out));
    CHECK_EQ(out.size(), size_t(1));
    if (!out.empty()) {
        CHECK_EQ(out[0].hex, std::string("0011000D91683108108300F00008AA044F60597D"));
        CHECK_EQ(out[0].tpdu_length, 19);
    }
    CHECK(sms::EncodeSubmit("+447700900123", "hello", 0, out));
    if (!out.empty()) {
        CHECK_EQ(out[0].hex, std::string("0011000C914477000910320000AA05E8329BFD06"));
    }
    // 00 前缀转国际格式；本地号码 TOA 0x81
    std::string n;
    CHECK(sms::NormalizeNumber("008613800138000", n));
    CHECK_EQ(n, std::string("+8613800138000"));
    CHECK(sms::EncodeSubmit("13800138000", "a", 0, out));
    if (!out.empty()) {
        CHECK_EQ(out[0].hex.substr(6, 4), std::string("0B81"));
    }
    CHECK(!sms::EncodeSubmit("+44abc", "a", 0, out));
    CHECK(!sms::EncodeSubmit("+447700900123", "", 0, out));
}

static void TestSubmitLong() {
    const std::string text = std::string(160, 'x') + "yz";
    std::vector<sms::SubmitPdu> out;
    CHECK(sms::EncodeSubmit("+447700900123", text, 0x7F, out));
    CHECK_EQ(out.size(), size_t(2));
    if (out.size() == 2) {
        CHECK_EQ(out[0].hex,
                 std::string("0051000C914477000910320000AAA00500037F0201F0783C1E8FC7E3F1783C1E8FC7E3F1783C1E8FC7E3F1783C1E8FC7E3F1"
                             "783C1E8FC7E3F1783C1E8FC7E3F1783C1E8FC7E3F1783C1E8FC7E3F1783C1E8FC7E3F1783C1E8FC7E3F1783C1E8FC7E3F178"
                             "3C1E8FC7E3F1783C1E8FC7E3F1783C1E8FC7E3F1783C1E8FC7E3F1783C1E8FC7E3F1783C1E8FC7E3F1783C1E8FC7E3F1783C"
                             "1E8FC7E3F1"));
        CHECK_EQ(out[0].tpdu_length, 154);
        CHECK_EQ(out[1].hex, std::string("0051000C914477000910320000AA100500037F0202F0783C1E8FC7E7F5"));
    }
    // 分段规划：GSM7 160 / 153，UCS2 70 / 67，扩展字符计 2，不拆转义
    CHECK_EQ(sms::PlanText(std::string(160, 'a')).parts, size_t(1));
    CHECK_EQ(sms::PlanText(std::string(161, 'a')).parts, size_t(2));
    CHECK_EQ(sms::PlanText(std::string(306, 'a')).parts, size_t(2));
    CHECK_EQ(sms::PlanText(std::string(307, 'a')).parts, size_t(3));
    CHECK_EQ(sms::PlanText(std::string(80, '[')).units, size_t(160));
    CHECK_EQ(sms::PlanText(std::string(152, 'a') + "[").parts, size_t(1));  // 154 ≤ 160
    {
        std::string zh;
        for (int i = 0; i < 70; ++i) zh += "中";
        CHECK(sms::PlanText(zh).alphabet == sms::Alphabet::Ucs2);
        CHECK_EQ(sms::PlanText(zh).parts, size_t(1));
        CHECK_EQ(sms::PlanText(zh + "中").parts, size_t(2));
    }
    CHECK(sms::PlanText("a`b").alphabet == sms::Alphabet::Ucs2);  // 反引号不在 GSM 字母表
    CHECK(!sms::EncodeSubmit("+447700900123", std::string(153 * 10 + 1, 'a'), 1, out));  // 超过 10 段
}

static const char* kConcat8[] = {
    "00440ED0436A113F2EB301000042506070809040A005000342030182C16030180C0683C16030180C0683C16030180C0683C16030180C0683"
    "C16030180C0683C16030180C0683C16030180C0683C16030180C0683C16030180C0683C16030180C0683C16030180C0683C16030180C0683"
    "C16030180C0683C16030180C0683C16030180C0683C16030180C0683C16030180C0683C16030180C0683C16030180C0683",
    "00440ED0436A113F2EB301000042506070809040A00500034203028442A15028140A8542A15028140A8542A15028140A8542A15028140A85"
    "42A15028140A8542A15028140A8542A15028140A8542A15028140A8542A15028140A8542A15028140A8542A15028140A8542A15028140A85"
    "42A15028140A8542A15028140A8542A15028140A8542A15028140A8542A15028140A8542A15028140A8542A15028140A85",
    "00440ED0436A113F2EB3010000425060708090400D050003420303E8E134BB3503",
};

static const char* kConcat16[] = {
    "00440D91683108108300F000084250607080904011060804123403017B2C4E006BB551855BB9",
    "00440D91683108108300F00008425060708090400D060804123403027B2C4E8C6BB5",
    "00440D91683108108300F00008425060708090400F060804123403037B2C4E096BB55B8C",
};

static void TestConcat8ThreeParts() {
    std::vector<SmsMessage> messages;
    uint32_t next_id = 1;
    const int64_t now = 1714975700;
    // 乱序到达：3、1、2
    const int order[] = {2, 0, 1};
    for (int k = 0; k < 3; ++k) {
        const int i = order[k];
        sms::Deliver d;
        CHECK(sms::DecodePdu(kConcat8[i], d));
        CHECK(d.concat.present);
        CHECK_EQ(d.concat.ref, uint16_t(0x42));
        CHECK_EQ(d.concat.total, uint8_t(3));
        CHECK_EQ(d.concat.seq, uint8_t(i + 1));
        const SmsMergeResult r = SmsMergeIncoming(messages, d, sms::Fnv1a(kConcat8[i]), now + k, next_id);
        CHECK(r == (k == 0 ? SmsMergeResult::Added : SmsMergeResult::Merged));
        if (k == 1) {
            CHECK_EQ(SmsMessageText(messages[0]), std::string(153, 'A') + "…" + "tail-3");
            CHECK(SmsMessageCompleteness(messages[0], now + 10) == SmsCompleteness::Receiving);
            CHECK(SmsMessageCompleteness(messages[0], now + 1000) == SmsCompleteness::Incomplete);
        }
    }
    CHECK_EQ(messages.size(), size_t(1));
    CHECK_EQ(SmsMessageText(messages[0]), std::string(153, 'A') + std::string(153, 'B') + "tail-3");
    CHECK(SmsMessageCompleteness(messages[0], now + 1000) == SmsCompleteness::Complete);
    // 同一 PDU 再读一次（例如落盘后删除副本前掉电）：不重复
    sms::Deliver d;
    sms::DecodePdu(kConcat8[1], d);
    CHECK(SmsMergeIncoming(messages, d, sms::Fnv1a(kConcat8[1]), now, next_id) == SmsMergeResult::Duplicate);
}

static void TestConcat16() {
    std::vector<SmsMessage> messages;
    uint32_t next_id = 1;
    for (int i = 0; i < 3; ++i) {
        sms::Deliver d;
        CHECK(sms::DecodePdu(kConcat16[i], d));
        CHECK_EQ(d.concat.ref, uint16_t(0x1234));
        SmsMergeIncoming(messages, d, sms::Fnv1a(kConcat16[i]), 1714975700, next_id);
    }
    CHECK_EQ(messages.size(), size_t(1));
    CHECK_EQ(SmsMessageText(messages[0]), std::string("第一段内容第二段第三段完"));
    // 只收到 1、3 段且超时：展示已收部分并可判定为不完整
    std::vector<SmsMessage> partial;
    for (int i : {0, 2}) {
        sms::Deliver d;
        sms::DecodePdu(kConcat16[i], d);
        SmsMergeIncoming(partial, d, sms::Fnv1a(kConcat16[i]), 1714975700, next_id);
    }
    CHECK_EQ(SmsMessageText(partial[0]), std::string("第一段内容…第三段完"));
    CHECK_EQ(SmsMessageSegmentsHave(partial[0]), uint8_t(2));
    CHECK(SmsMessageCompleteness(partial[0], 1714975700 + 600) == SmsCompleteness::Incomplete);
}

static void TestThreadKey() {
    CHECK_EQ(SmsThreadKey("+8613800138000"), SmsThreadKey("13800138000"));
    CHECK_EQ(SmsThreadKey("+447700900123"), std::string("n47700900123"));
    CHECK_EQ(SmsThreadKey("CTExcel"), std::string("actexcel"));
    CHECK(SmsThreadKey("+447700900123") != SmsThreadKey("+8613800138000"));
}

static void TestAtParsers() {
    const std::string cmgl = std::string("\r\n+CMGL: 1,0,,30\r\n") + kUcs2Cn + "\r\n+CMGL: 4,1,,20\r\n" +
                             "00040C914477000910320000425060708090400AC834C82C7FB741D525\r\n\r\nOK\r\n";
    const auto list = sms::ParseCmgl(cmgl);
    CHECK_EQ(list.size(), size_t(2));
    if (list.size() == 2) {
        CHECK_EQ(list[0].index, 1);
        CHECK_EQ(list[0].stat, 0);
        CHECK_EQ(list[0].pdu, std::string(kUcs2Cn));
        CHECK_EQ(list[1].index, 4);
    }
    sms::StoredPdu one;
    CHECK(sms::ParseCmgr(std::string("\r\n+CMGR: 0,,30\r\n") + kUcs2Cn + "\r\n\r\nOK\r\n", one));
    CHECK_EQ(one.pdu, std::string(kUcs2Cn));
    CHECK(!sms::ParseCmgr("\r\nOK\r\n", one));
    std::string mem;
    int index = -1;
    CHECK(sms::ParseCmti("+CMTI: \"SM\",7", mem, index));
    CHECK_EQ(mem, std::string("SM"));
    CHECK_EQ(index, 7);
    std::string pdu;
    CHECK(sms::ParseCmt(std::string("+CMT: ,30\n") + kUcs2Cn, pdu));
    CHECK_EQ(pdu, std::string(kUcs2Cn));
    CHECK_EQ(sms::ParseCmsError("\r\n+CMS ERROR: 500\r\n"), 500);
    CHECK_EQ(sms::ParseCmsError("\r\nOK\r\n"), -1);
    CHECK_EQ(sms::ParseCmgsReference("\r\n+CMGS: 12\r\n\r\nOK\r\n"), 12);
}

static void TestAtPolicy() {
    using sms::AtVerdict;
    auto v = [](const char* line) { return sms::CheckDebugAt(line).verdict; };
    CHECK(v("AT+CLAC") == AtVerdict::Allow);
    CHECK(v("ATI") == AtVerdict::Allow);
    CHECK(v("AT+CGMR") == AtVerdict::Allow);
    CHECK(v("AT+CSMS?") == AtVerdict::Allow);
    CHECK(v("AT+CGSMS?") == AtVerdict::Allow);
    CHECK(v("AT+CPMS?") == AtVerdict::Allow);
    CHECK(v("AT+CSCA?") == AtVerdict::Allow);
    CHECK(v("AT+CNMI?") == AtVerdict::Allow);
    CHECK(v("AT+CNMI=2,1,0,0,0") == AtVerdict::Allow);
    CHECK(v("AT+CMGF=0") == AtVerdict::Allow);
    CHECK(v("AT+CPMS=\"SM\",\"SM\",\"SM\"") == AtVerdict::Allow);
    CHECK(v("AT+CMGL=4") == AtVerdict::Allow);
    CHECK(v("AT+CMGR=3") == AtVerdict::Allow);
    CHECK(v("AT+CSCA=\"+447\"") == AtVerdict::Deny);
    CHECK(v("AT+CFUN=0") == AtVerdict::Deny);
    CHECK(v("AT+CFUN?") == AtVerdict::Deny);
    CHECK(v("AT+ECRST") == AtVerdict::Deny);
    CHECK(v("AT+ECSIMCFG=\"SimSlot\",1") == AtVerdict::Deny);
    CHECK(v("AT+CLCK=\"SC\",2") == AtVerdict::Deny);
    CHECK(v("AT+CPWD=\"SC\",\"1\",\"2\"") == AtVerdict::Deny);
    CHECK(v("ATD10086;") == AtVerdict::Deny);
    CHECK(v("ATD10086") == AtVerdict::Deny);
    CHECK(v("AT+CMGD=1") == AtVerdict::Deny);
    CHECK(v("AT+CMGS=20") == AtVerdict::Deny);
    CHECK(v("AT+CSQ;+CFUN=0") == AtVerdict::Deny);
    CHECK(v("AT+CGSN") == AtVerdict::Deny);
    // SIM 访问
    CHECK(v("AT+CRSM=178,12032,1,4,0") == AtVerdict::Allow);
    CHECK(v("AT+CRSM=176,12258,0,0,10") == AtVerdict::Deny);  // 读 ICCID 不放行
    CHECK(v("AT+CRSM=178,12032,1,4,10") == AtVerdict::Deny);
    CHECK(v("AT+CCHO=\"A0000000871004\"") == AtVerdict::Allow);
    CHECK(v("AT+CCHC=1") == AtVerdict::Allow);
    CHECK(v("AT+CGLA=1,10,\"00C0000040\"") == AtVerdict::AllowRateLimited);
    CHECK(v("AT+CGLA=1,12,\"008800811022\"") == AtVerdict::AllowRateLimited);
    CHECK(v("AT+CGLA=1,10,\"00B0000040\"") == AtVerdict::Deny);  // READ BINARY 不放行
    CHECK(v("AT+CGLA=1,11,\"00C0000040\"") == AtVerdict::Deny);  // 长度不符
    CHECK(v("AT+CSIM=?") == AtVerdict::Allow);
    CHECK(v("AT+CSIM=10,\"00C0000040\"") == AtVerdict::Deny);
}

static void TestRedaction() {
    const std::string imsi = sms::RedactAtText("AT+CIMI?", "\r\n460011234567890\r\n\r\nOK\r\n");
    CHECK(imsi.find("460011234567890") == std::string::npos);
    CHECK(imsi.find("<15 digits>") != std::string::npos);
    const std::string csca = sms::RedactAtText("AT+CSCA?", "\r\n+CSCA: \"+447782000800\",145\r\n\r\nOK");
    CHECK(csca.find("447782000800") == std::string::npos);
    CHECK(csca.find("+44********00") != std::string::npos);
    const std::string cmgr =
        sms::RedactAtText("AT+CMGR=1", std::string("\r\n+CMGR: 0,,30\r\n") + kUcs2Cn + "\r\n\r\nOK\r\n");
    CHECK(cmgr.find(kUcs2Cn) == std::string::npos);
    CHECK(cmgr.find("13800138000") == std::string::npos);
    CHECK(cmgr.find("text_chars=5") != std::string::npos);
    CHECK(cmgr.find("from=+86*********00") != std::string::npos);
    const std::string text_mode =
        sms::RedactAtText("AT+CMGL", "+CMGL: 1,\"REC UNREAD\",\"+8613800138000\",,\"24/05/06\"\r\nsecret body\r\nOK");
    CHECK(text_mode.find("secret") == std::string::npos);
    CHECK(text_mode.find("<text chars=11>") != std::string::npos);
    const std::string cgla = sms::RedactAtText("AT+CGLA=1,12,\"008800811022\"", "\r\n+CGLA: 8,\"AABBCCDD9862\"\r\nOK");
    CHECK(cgla.find("AABBCCDD") == std::string::npos);
    CHECK(cgla.find("SW=9862") != std::string::npos);
    const std::string crsm = sms::RedactAtText("AT+CRSM=178,12032,1,4,0",
                                               "\r\n+CRSM: 144,0,\"61184F10A0000000871002FF33FF01890000010050045553494D\"\r\nOK");
    CHECK(crsm.find("A0000000871002FF33FF018900000100") != std::string::npos);
    const std::string urc = sms::RedactUrc(std::string("+CMT: ,30\n") + kUcs2Cn);
    CHECK(urc.find(kUcs2Cn) == std::string::npos);
    CHECK(urc.find("type=deliver") != std::string::npos);
    const std::string clip = sms::RedactUrc("+CLIP: \"13800138000\",129");
    CHECK(clip.find("13800138000") == std::string::npos);
}

static void TestOwnNumber() {
    std::string n;
    CHECK(sms::ParseCnum("\r\n+CNUM: \"\",\"+447700900123\",145\r\n\r\nOK\r\n", n));
    CHECK(n == "+447700900123");
    CHECK(sms::ParseCnum("+CNUM: \"Me\",\"447700900123\",145\r\nOK", n));
    CHECK(n == "+447700900123");
    CHECK(sms::ParseCnum("+CNUM: ,\"\",129\r\n+CNUM: \"Line2\",\"07700900123\",129\r\nOK", n));
    CHECK(n == "07700900123");
    CHECK(!sms::ParseCnum("\r\nOK\r\n", n));
    CHECK(!sms::ParseCnum("+CNUM: \"\",\"\",129\r\nOK", n));
    CHECK(!sms::ParseCnum("+CME ERROR: 10", n));
    CHECK(sms::CountryCodeFromIccid("8944110012345678901") == "44");
    CHECK(sms::CountryCodeFromIccid("89860012345678901234") == "86");
    CHECK(sms::CountryCodeFromIccid("89852001234567890") == "852");
    CHECK(sms::CountryCodeFromIccid("").empty());
    CHECK(sms::NormalizeOwnNumber("07700 900123", "44", n) && n == "+447700900123");
    CHECK(sms::NormalizeOwnNumber("0044 7700-900-123", "", n) && n == "+447700900123");
    CHECK(!sms::NormalizeOwnNumber("+44abc", "44", n));
    CHECK(!sms::NormalizeOwnNumber("123", "44", n));
    CHECK(sms::NormalizeOwnNumber("13800138000", "86", n) && n == "13800138000");
    CHECK(sms::FormatPhoneDisplay("+447700900123") == "+44 7700 900 123");
    CHECK(sms::FormatPhoneDisplay("+8613800138000") == "+86 138 0013 8000");
    CHECK(sms::FormatPhoneDisplay("+85291234567") == "+852 9123 4567");
    CHECK(sms::FormatPhoneDisplay("+14155550123") == "+1 415 555 0123");
    CHECK(sms::FormatPhoneDisplay("07700900123") == "07700900123");
    CHECK(sms::CheckDebugAt("AT+CNUM").verdict == sms::AtVerdict::Allow);
    const std::string cnum = sms::RedactAtText("AT+CNUM", "\r\n+CNUM: \"\",\"+447700900123\",145\r\n\r\nOK\r\n");
    CHECK(cnum.find("7700900123") == std::string::npos);
    CHECK(cnum.find("900") == std::string::npos);
}

int main() {
    TestDreamfabricDeliver();
    TestDreamfabricSubmit();
    TestUcs2Chinese();
    TestAlnumSender();
    TestUkNumber();
    TestSubmitToa();
    TestSubmitLong();
    TestConcat8ThreeParts();
    TestConcat16();
    TestThreadKey();
    TestAtParsers();
    TestAtPolicy();
    TestRedaction();
    TestOwnNumber();
    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
