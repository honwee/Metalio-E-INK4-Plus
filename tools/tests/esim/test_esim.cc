// eSIM（ES10）编解码、APDU 通道与探测流程的主机单测。
// 运行：tools/tests/esim/run.sh
// 样例来源：
//  - EnableProfile 的 A0 包装结构、GetEuiccData 的 EID 样例取自 euicc-go（MIT，github.com/damonto/euicc-go）
//    v2/es10c_test.go 的测试数据（EID 为其中的假值 8910123456789012…）；
//  - 其余（BF2D/BF22/BF28 响应）按 SGP.22 v2.x ASN.1 手工构造，ICCID/EID 均为不存在的假号；
//  - 模拟模组按 3GPP TS 27.007（+CCHO/+CGLA/+CCHC）与 ISO 7816-4（61xx/6Cxx、STORE DATA 块号）实现。

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "business/esim/esim_apdu.h"
#include "business/esim/esim_codec.h"
#include "business/esim/esim_euicc.h"

using namespace esim;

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
            std::printf("FAIL %s:%d  %s == %s\n", __FILE__, __LINE__, #a, #b);  \
        }                                                                       \
    } while (0)

static Bytes H(const char* hex) {
    Bytes out;
    std::string s;
    for (const char* p = hex; *p; ++p) {
        if (*p != ' ') {
            s.push_back(*p);
        }
    }
    if (!HexDecode(s, out)) {
        std::printf("bad hex in test: %s\n", hex);
    }
    return out;
}

// ---------------- BER-TLV ----------------

static void TestTlvBasics() {
    // 多字节标签 + 短长度
    Bytes b = H("9F7001 01");
    size_t pos = 0;
    Tlv t;
    CHECK(TlvRead(b.data(), b.size(), pos, t));
    CHECK_EQ(t.tag, uint32_t(0x9F70));
    CHECK_EQ(t.length, size_t(1));
    CHECK(!t.constructed);
    CHECK_EQ(pos, b.size());

    // 长格式 0x81 / 0x82
    Bytes v200(200, 0xAB);
    Bytes enc = TlvWrap(0xBF2D, v200);
    CHECK_EQ(enc.size(), size_t(2 + 2 + 200));
    CHECK_EQ(enc[2], uint8_t(0x81));
    CHECK_EQ(enc[3], uint8_t(200));
    pos = 0;
    CHECK(TlvRead(enc.data(), enc.size(), pos, t));
    CHECK(t.constructed);
    CHECK_EQ(t.length, size_t(200));

    Bytes v300(300, 0x01);
    enc = TlvWrap(0x5A, v300);
    CHECK_EQ(enc[1], uint8_t(0x82));
    CHECK_EQ(enc[2], uint8_t(0x01));
    CHECK_EQ(enc[3], uint8_t(0x2C));
    pos = 0;
    CHECK(TlvRead(enc.data(), enc.size(), pos, t));
    CHECK_EQ(t.length, size_t(300));

    // 拒绝：不定长、截断、长度越界、4 字节标签
    Bytes bad1 = H("A0 80 00 00");
    pos = 0;
    CHECK(!TlvRead(bad1.data(), bad1.size(), pos, t));
    Bytes bad2 = H("5A 05 01 02");
    pos = 0;
    CHECK(!TlvRead(bad2.data(), bad2.size(), pos, t));
    CHECK_EQ(pos, size_t(0));
    Bytes bad3 = H("BF");
    pos = 0;
    CHECK(!TlvRead(bad3.data(), bad3.size(), pos, t));
    Bytes bad4 = H("BF 81 82 03 00");
    pos = 0;
    CHECK(!TlvRead(bad4.data(), bad4.size(), pos, t));

    // TlvFind / TlvSplit
    Bytes seq = H("80 01 05 5A 02 12 34 90 00");
    CHECK(TlvFind(seq.data(), seq.size(), 0x5A, t));
    CHECK_EQ(t.length, size_t(2));
    std::vector<Tlv> parts;
    CHECK(TlvSplit(seq.data(), seq.size(), parts));
    CHECK_EQ(parts.size(), size_t(3));
    CHECK_EQ(parts[2].length, size_t(0));
}

static void TestHelpers() {
    Bytes bcd;
    CHECK(IccidToBcd("8900000000000000012", bcd));  // 19 位，末字节补 F
    CHECK_EQ(HexEncode(bcd), std::string("980000000000000010F2"));
    CHECK_EQ(IccidFromBcd(bcd.data(), bcd.size()), std::string("8900000000000000012"));
    CHECK(IccidToBcd("89000000000000000034", bcd));
    CHECK_EQ(HexEncode(bcd), std::string("98000000000000000043"));
    CHECK(!IccidToBcd("8900000000000000A34", bcd));
    CHECK(!IccidToBcd("12345", bcd));
    CHECK_EQ(MaskMiddle("89049032000000000000000000001234", 6, 4), std::string("890490\xE2\x80\xA6" "1234"));
    CHECK_EQ(LastChars("89000000000000000034", 4), std::string("0034"));
    CHECK(Utf8Valid("工作卡 Work"));
    CHECK(!Utf8Valid(std::string("\xC0\xAF")));      // 过长编码
    CHECK(!Utf8Valid(std::string("\xED\xA0\x80")));  // 代理区
    CHECK(!Utf8Valid(std::string("\xE5\xB7")));      // 截断
}

// ---------------- ES10 请求 ----------------

static void TestRequests() {
    CHECK_EQ(HexEncode(Es10GetEidRequest()), std::string("BF3E035C015A"));
    CHECK_EQ(HexEncode(Es10GetEuiccInfo1Request()), std::string("BF2000"));
    CHECK_EQ(HexEncode(Es10GetEuiccInfo2Request()), std::string("BF2200"));
    CHECK_EQ(HexEncode(Es10ListNotificationRequest()), std::string("BF2800"));
    CHECK_EQ(HexEncode(Es10GetProfilesInfoRequest()), std::string("BF2D0A5C085A4F9F7090919295"));

    Bytes iccid;
    CHECK(IccidToBcd("89000000000000000034", iccid));
    Bytes req;
    CHECK(Es10EnableProfileRequest(iccid, false, req));
    CHECK_EQ(HexEncode(req), std::string("BF3111A00C5A0A98000000000000000043810100"));
    CHECK(Es10EnableProfileRequest(iccid, true, req));
    CHECK_EQ(req.back(), uint8_t(0xFF));
    CHECK(!Es10EnableProfileRequest(Bytes(9, 0), false, req));

    // 与 euicc-go TestProfileOperationRequestWrapsIdentifierChoice 同一结构（那边用 ISD-P AID）：
    // bf31 08 a0 03 4f 01 01 81 01 ff ——这里核对 A0 包装与 81 布尔的编码方式一致
    Bytes id;
    TlvAppend(id, 0x4F, H("01"));
    Bytes inner;
    TlvAppend(inner, 0xA0, id);
    const uint8_t flag = 0xFF;
    TlvAppend(inner, 0x81, &flag, 1);
    CHECK_EQ(HexEncode(TlvWrap(0xBF31, inner)), std::string("BF3108A0034F01018101FF"));

    CHECK(Es10SetNicknameRequest(iccid, "Work", req));
    CHECK_EQ(HexEncode(req), std::string("BF29125A0A98000000000000000043900457" "6F726B"));
    CHECK(Es10SetNicknameRequest(iccid, "", req));
    CHECK_EQ(HexEncode(req), std::string("BF290E5A0A980000000000000000439000"));
    const std::string zh = "工作卡";  // 9 字节 UTF-8
    CHECK(Es10SetNicknameRequest(iccid, zh, req));
    CHECK_EQ(req[2], uint8_t(12 + 2 + 9));
    CHECK(!Es10SetNicknameRequest(iccid, std::string(65, 'a'), req));
    CHECK(Es10SetNicknameRequest(iccid, std::string(64, 'a'), req));
    CHECK(!Es10SetNicknameRequest(iccid, std::string("\xFF\xFE"), req));
}

// ---------------- ES10 响应 ----------------

static const char* kEid = "89101234567890123456789012345678";  // euicc-go 测试里的假 EID

static Bytes EidResponse(const std::string& eid) {
    Bytes e;
    HexDecode(eid, e);
    Bytes inner;
    TlvAppend(inner, 0x5A, e);
    return TlvWrap(0xBF3E, inner);
}

static Bytes ProfileTlv(const char* iccid, int state, const std::string& nick, const std::string& sp,
                        const std::string& name, int cls) {
    Bytes bcd;
    IccidToBcd(iccid, bcd);
    Bytes p;
    TlvAppend(p, 0x5A, bcd);
    TlvAppend(p, 0x4F, H("A0000005591010FFFFFFFF8900001000"));
    const uint8_t st = static_cast<uint8_t>(state);
    TlvAppend(p, 0x9F70, &st, 1);
    if (!nick.empty()) {
        TlvAppend(p, 0x90, reinterpret_cast<const uint8_t*>(nick.data()), nick.size());
    }
    TlvAppend(p, 0x91, reinterpret_cast<const uint8_t*>(sp.data()), sp.size());
    TlvAppend(p, 0x92, reinterpret_cast<const uint8_t*>(name.data()), name.size());
    const uint8_t c = static_cast<uint8_t>(cls);
    TlvAppend(p, 0x95, &c, 1);
    return TlvWrap(0xE3, p);
}

static Bytes ProfilesResponse(const std::vector<Bytes>& profiles) {
    Bytes list;
    for (const auto& p : profiles) {
        list.insert(list.end(), p.begin(), p.end());
    }
    Bytes inner;
    TlvAppend(inner, 0xA0, list);
    return TlvWrap(0xBF2D, inner);
}

static Bytes Info2Response() {
    // 81 profileVersion 2.3.1 / 82 svn 2.2.2 / 83 固件 4.6.0 / 84 extCardResource（已装 3、剩余 NVM 0x01E240=123456、VM 0x1000）
    // 85 uiccCapability（略） 88 rspCapability（略） A9/AA CI 列表（空） 04 ppVersion 0C SAS 编号
    return TlvWrap(0xBF22, H("810302030182030202028303040600"
                             "840C8101038203 01E240 83021000"
                             "8502 0000 8802 0000 A900 AA00 0403 000100 0C05 5341 532D 31"));
}

static void TestResponses() {
    std::string eid;
    CHECK(Es10ParseEid(EidResponse(kEid), eid));
    CHECK_EQ(eid, std::string(kEid));
    CHECK(!Es10ParseEid(H("BF3E035A0101"), eid));        // EID 长度不对
    CHECK(!Es10ParseEid(H("BF2D035A0101"), eid));        // 标签不对
    CHECK(!Es10ParseEid(H("BF3E00 00"), eid));           // 尾随多余字节

    EuiccInfo info;
    CHECK(Es10ParseEuiccInfo2(Info2Response(), info));
    CHECK_EQ(info.profile_version, std::string("2.3.1"));
    CHECK_EQ(info.svn, std::string("2.2.2"));
    CHECK_EQ(info.firmware, std::string("4.6.0"));
    CHECK(info.has_resource);
    CHECK_EQ(info.installed_apps, uint32_t(3));
    CHECK_EQ(info.free_nvm, uint32_t(123456));
    CHECK_EQ(info.free_vm, uint32_t(4096));
    CHECK_EQ(info.sas_accreditation, std::string("SAS-1"));

    EuiccInfo info1;
    CHECK(Es10ParseEuiccInfo1(H("BF2009 8203020201 A900 AA00"), info1));
    CHECK_EQ(info1.svn, std::string("2.2.1"));

    std::vector<ProfileInfo> profiles;
    const Bytes resp = ProfilesResponse({
        ProfileTlv("89000000000000000012", 1, "工作卡", "Carrier A", "Plan A", 2),
        ProfileTlv("8900000000000000034", 0, "", "Carrier B", "Travel", 2),
        ProfileTlv("89000000000000000056", 0, "", "Test SP", "Test", 0),
    });
    CHECK_EQ(Es10ParseProfilesInfo(resp, profiles), 0);
    CHECK_EQ(profiles.size(), size_t(3));
    if (profiles.size() == 3) {
        CHECK_EQ(profiles[0].iccid, std::string("89000000000000000012"));
        CHECK(profiles[0].state == ProfileState::Enabled);
        CHECK_EQ(profiles[0].nickname, std::string("工作卡"));
        CHECK_EQ(profiles[0].provider, std::string("Carrier A"));
        CHECK_EQ(profiles[0].name, std::string("Plan A"));
        CHECK(profiles[0].profile_class == ProfileClass::Operational);
        CHECK_EQ(profiles[0].iccid_bcd.size(), size_t(10));
        CHECK_EQ(profiles[0].isdp_aid.size(), size_t(16));
        CHECK_EQ(profiles[1].iccid, std::string("8900000000000000034"));
        CHECK(profiles[1].state == ProfileState::Disabled);
        CHECK(profiles[1].nickname.empty());
        CHECK(profiles[2].profile_class == ProfileClass::Test);
    }
    // 空列表、错误码、损坏数据
    CHECK_EQ(Es10ParseProfilesInfo(H("BF2D02A000"), profiles), 0);
    CHECK(profiles.empty());
    CHECK_EQ(Es10ParseProfilesInfo(H("BF2D03810101"), profiles), 1);
    CHECK_EQ(Es10ParseProfilesInfo(H("BF2D05A003E30500"), profiles), -1);
    // 非法 UTF-8 与控制字符被清理
    {
        Bytes p;
        TlvAppend(p, 0x92, H("41FF420A43"));
        Bytes list = TlvWrap(0xE3, p);
        Bytes inner;
        TlvAppend(inner, 0xA0, list);
        CHECK_EQ(Es10ParseProfilesInfo(TlvWrap(0xBF2D, inner), profiles), 0);
        CHECK_EQ(profiles.size(), size_t(1));
        if (!profiles.empty()) {
            CHECK_EQ(profiles[0].name, std::string("A?BC"));
        }
    }

    // BF28：两条通知（启用、删除），一条无 ICCID
    std::vector<NotificationMeta> notes;
    const Bytes n1 = H("BF2F 11 800101 81020640 0C 06 736D2E6578 2E 5A00");
    const Bytes n2 = H("BF2F 0F 800102 81020410 0C 06 736D2E6578 2E");
    Bytes list = n1;
    list.insert(list.end(), n2.begin(), n2.end());
    Bytes inner;
    TlvAppend(inner, 0xA0, list);
    CHECK_EQ(Es10ParseListNotification(TlvWrap(0xBF28, inner), notes), 0);
    CHECK_EQ(notes.size(), size_t(2));
    if (notes.size() == 2) {
        CHECK_EQ(notes[0].seq, uint32_t(1));
        CHECK_EQ(int(notes[0].operation), 1);
        CHECK(notes[0].has_iccid);
        CHECK_EQ(int(notes[1].operation), 3);
        CHECK(!notes[1].has_iccid);
    }
    CHECK_EQ(Es10ParseListNotification(H("BF2802A000"), notes), 0);
    CHECK(notes.empty());
    CHECK_EQ(Es10ParseListNotification(H("BF2803810101"), notes), 1);

    CHECK_EQ(Es10ParseResultCode(H("BF3103800100"), 0xBF31), 0);
    CHECK_EQ(Es10ParseResultCode(H("BF3103800105"), 0xBF31), 5);
    CHECK_EQ(Es10ParseResultCode(H("BF2903800101"), 0xBF29), 1);
    CHECK_EQ(Es10ParseResultCode(H("BF2903800100"), 0xBF31), -1);
    CHECK_EQ(std::string(Es10EnableResultName(2)), std::string("profile_not_in_disabled_state"));
}

// ---------------- AT 应答解析 ----------------

static void TestAtParsing() {
    CHECK_EQ(ParseCcho("\r\n+CCHO: 1\r\n\r\nOK\r\n"), 1);
    CHECK_EQ(ParseCcho("\r\n2\r\n\r\nOK\r\n"), 2);
    CHECK_EQ(ParseCcho("\r\nOK\r\n"), -1);
    CHECK_EQ(ParseCmeError("\r\n+CME ERROR: 10\r\n"), 10);
    CHECK_EQ(ParseCmeError("\r\nERROR\r\n"), -1);
    Bytes out;
    CHECK(ParseCgla("\r\n+CGLA: 4,\"9862\"\r\n\r\nOK\r\n", out));
    CHECK_EQ(HexEncode(out), std::string("9862"));
    CHECK(ParseCgla("+CGLA: 8,BF3E9000\r\nOK", out));  // 无引号
    CHECK_EQ(HexEncode(out), std::string("BF3E9000"));
    CHECK(!ParseCgla("+CGLA: 2,\"90\"", out));         // 少于状态字
    CHECK(!ParseCgla("+CGLA: ,\"9000\"", out));
    CHECK(!ParseCgla("\r\nOK\r\n", out));
    CHECK_EQ(ClaWithChannel(0x80, 1), uint8_t(0x81));
    CHECK_EQ(ClaWithChannel(0x00, 3), uint8_t(0x03));
    CHECK_EQ(ClaWithChannel(0x80, 4), uint8_t(0xC0));
    CHECK_EQ(ClaWithChannel(0x80, 19), uint8_t(0xCF));
    CHECK_EQ(ClaWithChannel(0x00, 5), uint8_t(0x41));
}

// ---------------- 模拟模组 + 卡 ----------------

struct FakeSe {
    Bytes aid;
    std::string eid;
    std::vector<Bytes> profile_tlvs;
    std::map<std::string, int> enable_results;  // ICCID -> 依次返回的结果码（catBusy 测试用）
    std::vector<int> enable_queue;
};

class FakeModem : public AtPort {
public:
    bool sim_present = true;
    bool reject_all_ccho = false;    // 模组不支持逻辑通道
    bool usim_present = true;
    size_t max_chunk = 64;           // 每次最多回多少数据字节，其余用 61xx 续取
    bool cla_must_carry_channel = true;
    std::vector<FakeSe> ses;
    std::vector<std::string> log;    // 收到的 AT 命令
    std::vector<int> opened, closed;
    std::vector<Bytes> store_data_apdus;  // 收到的 STORE DATA 原始 APDU
    bool estk_product = false;
    uint16_t force_sw = 0;           // 非零时 STORE DATA 直接回这个状态字
    int next_channel = 1;

    bool Exec(const std::string& cmd, std::string& resp, uint32_t) override {
        log.push_back(cmd);
        resp.clear();
        if (cmd == "AT+CPIN?") {
            if (!sim_present) {
                resp = "\r\n+CME ERROR: 10\r\n";
                return false;
            }
            resp = "\r\n+CPIN: READY\r\n\r\nOK\r\n";
            return true;
        }
        if (cmd.rfind("AT+CCHO=\"", 0) == 0) {
            const std::string hex = cmd.substr(9, cmd.size() - 10);
            Bytes aid;
            HexDecode(hex, aid);
            int se = -1;
            for (size_t i = 0; i < ses.size(); ++i) {
                if (ses[i].aid == aid) {
                    se = static_cast<int>(i);
                }
            }
            const bool usim = hex == "A0000000871002";
            const bool product = hex == "A06573746B6D65FFFFFFFFFFFF6D6774";
            if (reject_all_ccho || (se < 0 && !(usim && usim_present) && !(product && estk_product))) {
                resp = "\r\n+CME ERROR: 50\r\n";
                return false;
            }
            const int ch = next_channel++;
            channels_[ch] = Chan{se, product, {}, -1, {}};
            opened.push_back(ch);
            resp = "\r\n+CCHO: " + std::to_string(ch) + "\r\n\r\nOK\r\n";
            return true;
        }
        if (cmd.rfind("AT+CCHC=", 0) == 0) {
            const int ch = std::atoi(cmd.c_str() + 8);
            closed.push_back(ch);
            channels_.erase(ch);
            resp = "\r\nOK\r\n";
            return true;
        }
        if (cmd.rfind("AT+CGLA=", 0) == 0) {
            int ch = 0;
            unsigned len = 0;
            char hex[600] = {};
            if (std::sscanf(cmd.c_str(), "AT+CGLA=%d,%u,\"%599[0-9A-F]\"", &ch, &len, hex) != 3 ||
                len != std::strlen(hex)) {
                resp = "\r\nERROR\r\n";
                return false;
            }
            auto it = channels_.find(ch);
            if (it == channels_.end()) {
                resp = "\r\n+CME ERROR: 21\r\n";
                return false;
            }
            Bytes apdu;
            HexDecode(hex, apdu);
            const Bytes out = Apdu(it->second, ch, apdu);
            resp = "\r\n+CGLA: " + std::to_string(out.size() * 2) + ",\"" + HexEncode(out) + "\"\r\n\r\nOK\r\n";
            return true;
        }
        resp = "\r\nERROR\r\n";
        return false;
    }

private:
    struct Chan {
        int se;
        bool product;
        Bytes assembling;
        int expect_block;
        Bytes pending;  // 待 GET RESPONSE 取走的数据
    };
    std::map<int, Chan> channels_;

    Bytes Reply(Chan& c, Bytes data) {
        // 先给一部分，其余挂起并回 61xx
        if (data.size() > max_chunk) {
            c.pending.assign(data.begin() + max_chunk, data.end());
            data.resize(max_chunk);
            const size_t left = c.pending.size();
            data.push_back(0x61);
            data.push_back(static_cast<uint8_t>(left >= 256 ? 0 : left));
            return data;
        }
        data.push_back(0x90);
        data.push_back(0x00);
        return data;
    }

    Bytes Apdu(Chan& c, int ch, const Bytes& apdu) {
        if (cla_must_carry_channel && (apdu[0] & 0x03) != (ch & 0x03)) {
            return {0x68, 0x81};  // 逻辑通道不支持（CLA 未写通道号）
        }
        const uint8_t ins = apdu[1];
        if (ins == 0xC0) {
            const size_t want = apdu[4] == 0 ? 256 : apdu[4];
            const size_t take = std::min(std::min(want, max_chunk), c.pending.size());
            Bytes out(c.pending.begin(), c.pending.begin() + take);
            c.pending.erase(c.pending.begin(), c.pending.begin() + take);
            if (c.pending.empty()) {
                out.push_back(0x90);
                out.push_back(0x00);
            } else {
                out.push_back(0x61);
                out.push_back(static_cast<uint8_t>(c.pending.size() >= 256 ? 0 : c.pending.size()));
            }
            return out;
        }
        if (c.product && ins == 0x00) {
            // eSTK 产品信息：Le 给 00 时先要求 6C 修正长度
            const std::string text = apdu[2] == 0x03 ? "ESTKme Max" : apdu[2] == 0x02 ? "3.1" : "1.0";
            if (apdu.size() == 5 && apdu[4] != text.size()) {
                return {0x6C, static_cast<uint8_t>(text.size())};
            }
            Bytes out(text.begin(), text.end());
            out.push_back(0x90);
            out.push_back(0x00);
            return out;
        }
        if (ins != 0xE2 || c.se < 0) {
            return {0x6D, 0x00};
        }
        if (force_sw != 0) {
            return {static_cast<uint8_t>(force_sw >> 8), static_cast<uint8_t>(force_sw)};
        }
        store_data_apdus.push_back(apdu);
        const uint8_t p1 = apdu[2], p2 = apdu[3];
        if (p2 != static_cast<uint8_t>(c.expect_block + 1)) {
            return {0x6A, 0x86};
        }
        c.expect_block = p2;
        c.assembling.insert(c.assembling.end(), apdu.begin() + 5, apdu.begin() + 5 + apdu[4]);
        if (p1 == 0x11) {
            return {0x90, 0x00};
        }
        if (p1 != 0x91) {
            return {0x6A, 0x86};
        }
        Bytes request;
        request.swap(c.assembling);
        c.expect_block = -1;
        return Reply(c, Es10(ses[c.se], request));
    }

    Bytes Es10(FakeSe& se, const Bytes& req) {
        size_t pos = 0;
        Tlv t;
        if (!TlvRead(req.data(), req.size(), pos, t)) {
            return {};
        }
        switch (t.tag) {
            case 0xBF3E:
                return EidResponse(se.eid);
            case 0xBF22:
                return Info2Response();
            case 0xBF2D:
                return ProfilesResponse(se.profile_tlvs);
            case 0xBF28:
                return H("BF2802A000");
            case 0xBF31: {
                int code = 0;
                if (!se.enable_queue.empty()) {
                    code = se.enable_queue.front();
                    se.enable_queue.erase(se.enable_queue.begin());
                }
                Bytes inner = {0x80, 0x01, static_cast<uint8_t>(code)};
                return TlvWrap(0xBF31, inner);
            }
            case 0xBF29:
                return H("BF2903800100");
            default:
                return {};
        }
    }
};

static Bytes AidOf(int index) {
    size_t count = 0;
    const IsdrAid* table = IsdrAidTable(count);
    return Bytes(table[index].aid, table[index].aid + 16);
}

static void TestStoreDataChunking() {
    FakeModem m;
    FakeSe se;
    se.aid = AidOf(2);
    se.eid = kEid;
    m.ses.push_back(se);
    ApduChannel ch(m);
    CHECK(ch.Open(se.aid));
    CHECK_EQ(ch.channel(), 1);
    // 250 字节请求（BF29 昵称超长不合法，这里直接发一个 BF3E 头 + 填充，卡侧只看外层标签）
    Bytes payload(246, 0x00);
    Bytes req = TlvWrap(0xBF3E, payload);  // 250 字节
    CHECK_EQ(req.size(), size_t(250));
    Bytes resp;
    CHECK(ch.StoreData(req, resp));
    CHECK_EQ(m.store_data_apdus.size(), size_t(3));
    if (m.store_data_apdus.size() == 3) {
        CHECK_EQ(HexEncode(Bytes(m.store_data_apdus[0].begin(), m.store_data_apdus[0].begin() + 5)), std::string("81E2110078"));
        CHECK_EQ(HexEncode(Bytes(m.store_data_apdus[1].begin(), m.store_data_apdus[1].begin() + 5)), std::string("81E2110178"));
        CHECK_EQ(HexEncode(Bytes(m.store_data_apdus[2].begin(), m.store_data_apdus[2].begin() + 5)), std::string("81E291020A"));
    }
    // 恰好 120 字节：只有一段且为最后一段（参考实现在整倍数时会漏标 91，这里确认没有）
    m.store_data_apdus.clear();
    Bytes req120 = TlvWrap(0xBF3E, Bytes(117, 0x00));
    CHECK_EQ(req120.size(), size_t(120));
    CHECK(ch.StoreData(req120, resp));
    CHECK_EQ(m.store_data_apdus.size(), size_t(1));
    if (!m.store_data_apdus.empty()) {
        CHECK_EQ(m.store_data_apdus[0][2], uint8_t(0x91));
        CHECK_EQ(m.store_data_apdus[0][3], uint8_t(0x00));
    }
    m.store_data_apdus.clear();
    Bytes req240 = TlvWrap(0xBF3E, Bytes(236, 0x00));
    CHECK_EQ(req240.size(), size_t(240));
    CHECK(ch.StoreData(req240, resp));
    CHECK_EQ(m.store_data_apdus.size(), size_t(2));
    if (m.store_data_apdus.size() == 2) {
        CHECK_EQ(m.store_data_apdus[1][2], uint8_t(0x91));
        CHECK_EQ(m.store_data_apdus[1][3], uint8_t(0x01));
    }
    CHECK(ch.Close());
    CHECK_EQ(m.closed.size(), size_t(1));
    CHECK(ch.Close());  // 重复关闭不再发 CCHC
    CHECK_EQ(m.closed.size(), size_t(1));
}

static void TestGetResponseChaining() {
    FakeModem m;
    m.max_chunk = 20;  // 强制多轮 61xx
    FakeSe se;
    se.aid = AidOf(2);
    se.eid = kEid;
    for (int i = 0; i < 6; ++i) {
        char iccid[24];
        std::snprintf(iccid, sizeof(iccid), "890000000000000000%02d", i);
        se.profile_tlvs.push_back(ProfileTlv(iccid, i == 0, "", "Provider name long enough", "Profile", 2));
    }
    m.ses.push_back(se);
    ApduChannel ch(m);
    CHECK(ch.Open(se.aid));
    std::vector<ProfileInfo> profiles;
    CHECK_EQ(ReadProfiles(ch, profiles), 0);
    CHECK_EQ(profiles.size(), size_t(6));
    size_t get_responses = 0;
    for (const auto& cmd : m.log) {
        get_responses += cmd.find("\"01C00000") != std::string::npos;
    }
    CHECK(get_responses >= 10);
    // 6Cxx：产品 AID 上的 00 00 03 00 00 被要求按 Le=0A 重发
    m.estk_product = true;
    ApduChannel product(m);
    CHECK(product.Open(H("A06573746B6D65FFFFFFFFFFFF6D6774")));
    Bytes data;
    uint16_t sw = 0;
    CHECK(product.Transmit(H("0000030000"), data, sw));
    CHECK_EQ(sw, uint16_t(0x9000));
    CHECK_EQ(std::string(data.begin(), data.end()), std::string("ESTKme Max"));
}

static void TestScanEstkDual() {
    FakeModem m;
    m.estk_product = true;
    FakeSe se0, se1;
    se0.aid = AidOf(0);
    se0.eid = "89049032000000000000000000000001";
    se0.profile_tlvs = {ProfileTlv("89000000000000000012", 1, "", "A", "a", 2)};
    se1.aid = AidOf(1);
    se1.eid = "89049032000000000000000000000002";
    se1.profile_tlvs = {ProfileTlv("89000000000000000034", 0, "", "B", "b", 2),
                        ProfileTlv("89000000000000000056", 1, "", "C", "c", 2)};
    m.ses = {se0, se1};
    // 若扫描继续到 GSMA，也能选中（验证命中 eSTK 后不会再试非 eSTK AID）
    FakeSe gsma = se0;
    gsma.aid = AidOf(2);
    gsma.eid = "89049032000000000000000000000003";
    m.ses.push_back(gsma);
    const ScanResult r = Scan(m);
    CHECK(r.fail == ScanFail::None);
    CHECK_EQ(r.domains.size(), size_t(2));
    CHECK_EQ(r.tried, 2);
    if (r.domains.size() == 2) {
        CHECK_EQ(r.domains[0].aid_index, 0);
        CHECK_EQ(r.domains[1].aid_index, 1);
        CHECK_EQ(r.domains[0].profiles.size(), size_t(1));
        CHECK_EQ(r.domains[1].profiles.size(), size_t(2));
        CHECK_EQ(r.domains[0].notifications, 0);
        CHECK_EQ(r.domains[0].info.free_nvm, uint32_t(123456));
    }
    CHECK_EQ(r.estk_sku, std::string("ESTKme Max"));
    CHECK_EQ(r.estk_firmware, std::string("1.0-3.1"));
    // 打开的通道全部由自己关闭，且不多关
    CHECK_EQ(m.opened, m.closed);
}

static void TestScanSameEidDedup() {
    FakeModem m;
    FakeSe se0;
    se0.aid = AidOf(0);
    se0.eid = kEid;
    FakeSe se1 = se0;
    se1.aid = AidOf(1);
    m.ses = {se0, se1};
    const ScanResult r = Scan(m);
    CHECK_EQ(r.domains.size(), size_t(1));
}

static void TestScanGsmaOnly() {
    FakeModem m;
    FakeSe se;
    se.aid = AidOf(2);
    se.eid = kEid;
    FakeSe other = se;
    other.aid = AidOf(5);  // 5ber：不应被试到
    other.eid = "89000000000000000000000000000099";
    m.ses = {se, other};
    const ScanResult r = Scan(m);
    CHECK(r.fail == ScanFail::None);
    CHECK_EQ(r.domains.size(), size_t(1));
    CHECK_EQ(r.tried, 3);
    CHECK(r.estk_sku.empty());
    CHECK_EQ(m.opened, m.closed);
}

static void TestScanFailures() {
    {
        FakeModem m;
        m.sim_present = false;
        const ScanResult r = Scan(m);
        CHECK(r.fail == ScanFail::NoSim);
        CHECK_EQ(r.last_cme, 10);
        CHECK(m.opened.empty());
    }
    {
        FakeModem m;  // 普通 USIM 卡：ISD-R 全部选不中，USIM 能开
        const ScanResult r = Scan(m);
        CHECK(r.fail == ScanFail::NotEuicc);
        size_t count = 0;
        IsdrAidTable(count);
        CHECK_EQ(r.tried, int(count));
        CHECK_EQ(r.last_cme, 50);
        CHECK_EQ(m.opened, m.closed);
    }
    {
        FakeModem m;
        m.reject_all_ccho = true;
        const ScanResult r = Scan(m);
        CHECK(r.fail == ScanFail::ModemRejected);
    }
}

static int g_slept = 0;
static void FakeSleep(uint32_t ms) {
    g_slept += static_cast<int>(ms);
}

static void TestEnableAndNickname() {
    FakeModem m;
    FakeSe se;
    se.aid = AidOf(2);
    se.eid = kEid;
    se.enable_queue = {5, 5, 0};  // 两次 catBusy 后成功
    m.ses = {se};
    ApduChannel ch(m);
    CHECK(OpenIsdr(ch, 2));
    Bytes iccid;
    IccidToBcd("89000000000000000034", iccid);
    int attempts = 0;
    g_slept = 0;
    CHECK_EQ(EnableProfileWithRetry(ch, iccid, FakeSleep, attempts), 0);
    CHECK_EQ(attempts, 3);
    CHECK_EQ(g_slept, 1600);
    // 最多重试 3 次（共 4 次发送），仍 catBusy 则返回 5
    m.ses[0].enable_queue = {5, 5, 5, 5, 5};
    CHECK_EQ(EnableProfileWithRetry(ch, iccid, FakeSleep, attempts), 5);
    CHECK_EQ(attempts, 4);
    m.ses[0].enable_queue = {2};
    CHECK_EQ(EnableProfileWithRetry(ch, iccid, nullptr, attempts), 2);
    CHECK_EQ(SetNickname(ch, iccid, "旅行"), 0);
    CHECK_EQ(SetNickname(ch, iccid, std::string(80, 'x')), -1);
    // 最后一次 BF31 请求的 refreshFlag 必须为 false
    bool saw_enable = false;
    for (const auto& apdu : m.store_data_apdus) {
        if (apdu.size() > 7 && apdu[5] == 0xBF && apdu[6] == 0x31) {
            saw_enable = true;
            CHECK_EQ(apdu.back(), uint8_t(0x00));
        }
    }
    CHECK(saw_enable);
    CHECK(ch.Close());
    CHECK_EQ(m.opened, m.closed);
}

static void TestChannelErrors() {
    FakeModem m;
    ApduChannel ch(m);
    Bytes data;
    uint16_t sw = 0;
    CHECK(!ch.Transmit(H("80E2910000"), data, sw));
    CHECK(ch.last_error() == ApduError::NotOpen);
    CHECK(!ch.Open(AidOf(2)));
    CHECK(ch.last_error() == ApduError::AtFailed);
    CHECK_EQ(ch.last_cme(), 50);
    // 卡返回非 9000：StoreData 失败并记录状态字
    FakeSe se;
    se.aid = AidOf(2);
    se.eid = kEid;
    m.ses = {se};
    CHECK(ch.Open(se.aid));
    Bytes bad = H("8000 0000");  // INS 00 → 6D00
    CHECK(ch.Transmit(bad, data, sw));
    CHECK_EQ(sw, uint16_t(0x6D00));
    Bytes resp;
    CHECK(ch.StoreData(Es10GetEidRequest(), resp));
    CHECK_EQ(resp.size(), size_t(21));
    // 卡对 STORE DATA 回非 9000：失败并记录状态字
    m.force_sw = 0x6A88;
    CHECK(!ch.StoreData(Es10GetEidRequest(), resp));
    CHECK(ch.last_error() == ApduError::Status);
    CHECK_EQ(ch.last_sw(), uint16_t(0x6A88));
}

int main() {
    TestTlvBasics();
    TestHelpers();
    TestRequests();
    TestResponses();
    TestAtParsing();
    TestStoreDataChunking();
    TestGetResponseChaining();
    TestScanEstkDual();
    TestScanSameEidDedup();
    TestScanGsmaOnly();
    TestScanFailures();
    TestEnableAndNickname();
    TestChannelErrors();
    std::printf("esim tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
