#include "business/vowifi/vowifi_core.h"

#include <cJSON.h>
#include <mbedtls/md.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>

namespace vowifi {

// ---------- 握手签名 ----------

static bool Sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
    const mbedtls_md_info_t* info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return info != nullptr && mbedtls_md(info, data, len, out) == 0;
}

// RFC 2104：只用一次性哈希接口，主机（mbedTLS 3.x）与设备（TF-PSA-Crypto）都可用
std::string HmacSha256Hex(const std::string& key, const std::string& msg) {
    constexpr size_t kBlock = 64;
    uint8_t k0[kBlock] = {};
    if (key.size() > kBlock) {
        if (!Sha256(reinterpret_cast<const uint8_t*>(key.data()), key.size(), k0)) {
            return std::string();
        }
    } else {
        std::memcpy(k0, key.data(), key.size());
    }
    std::string inner(kBlock + msg.size(), '\0');
    for (size_t i = 0; i < kBlock; ++i) {
        inner[i] = static_cast<char>(k0[i] ^ 0x36);
    }
    std::memcpy(&inner[kBlock], msg.data(), msg.size());
    uint8_t outer[kBlock + 32];
    for (size_t i = 0; i < kBlock; ++i) {
        outer[i] = static_cast<uint8_t>(k0[i] ^ 0x5C);
    }
    uint8_t mac[32];
    const bool ok = Sha256(reinterpret_cast<const uint8_t*>(inner.data()), inner.size(), outer + kBlock) &&
                    Sha256(outer, sizeof(outer), mac);
    // 清掉栈上与堆上的密钥派生材料
    std::memset(k0, 0, sizeof(k0));
    std::memset(outer, 0, sizeof(outer));
    std::fill(inner.begin(), inner.end(), '\0');
    if (!ok) {
        return std::string();
    }
    static const char kHex[] = "0123456789abcdef";
    std::string hex(64, '0');
    for (size_t i = 0; i < 32; ++i) {
        hex[2 * i] = kHex[mac[i] >> 4];
        hex[2 * i + 1] = kHex[mac[i] & 15];
    }
    return hex;
}

std::string AuthMac(const std::string& token, const std::string& device, const std::string& nonce,
                    const std::string& cnonce) {
    return HmacSha256Hex(token, std::string(kProto) + "|auth|" + device + "|" + nonce + "|" + cnonce);
}

std::string ServerProof(const std::string& token, const std::string& device, const std::string& nonce,
                        const std::string& cnonce, const std::string& session) {
    return HmacSha256Hex(token,
                         std::string(kProto) + "|ready|" + device + "|" + nonce + "|" + cnonce + "|" + session);
}

bool MacEqual(const std::string& a, const std::string& b) {
    if (a.size() != b.size() || a.empty()) {
        return false;
    }
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

// ---------- 白名单 ----------

const char* ClassName(Class c) {
    switch (c) {
        case Class::Authenticate: return "AUTHENTICATE";
        case Class::GetResponse: return "GET_RESPONSE";
        case Class::Open: return "OPEN_CHANNEL";
        case Class::Close: return "CLOSE_CHANNEL";
        case Class::Reset: return "RESET";
        case Class::ReadEfDir: return "READ_EF_DIR";
        case Class::ReadImsi: return "AT+CIMI";
        case Class::ReadImei: return "AT+CGSN";
        case Class::ReadMsisdn: return "AT+CNUM";
        case Class::ReadSmsc: return "AT+CSCA?";
        default: return "DENIED";
    }
}

static bool IsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

static std::string TrimSpace(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && IsSpace(s[a])) {
        ++a;
    }
    while (b > a && IsSpace(s[b - 1])) {
        --b;
    }
    return s.substr(a, b - a);
}

static std::string Upper(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string NormalizeAt(const std::string& cmd) {
    std::string out;
    out.reserve(cmd.size());
    for (char c : cmd) {
        if (!IsSpace(c)) {
            out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
    }
    return out;
}

// AT+CRSM=178(READ RECORD),12032(EF_DIR 0x2F00),<rec 1..16>,4(绝对),0(整条)
static bool IsReadEfDir(const std::string& cmd) {
    static const char kPrefix[] = "AT+CRSM=178,12032,";
    static const char kSuffix[] = ",4,0";
    const size_t np = sizeof(kPrefix) - 1;
    const size_t ns = sizeof(kSuffix) - 1;
    if (cmd.size() <= np + ns || cmd.compare(0, np, kPrefix) != 0 ||
        cmd.compare(cmd.size() - ns, ns, kSuffix) != 0) {
        return false;
    }
    const std::string rec = cmd.substr(np, cmd.size() - np - ns);
    if (rec.size() == 1) {
        return rec[0] >= '1' && rec[0] <= '9';
    }
    return rec.size() == 2 && rec[0] == '1' && rec[1] >= '0' && rec[1] <= '6';
}

static Verdict Deny(const char* err, const char* msg) {
    Verdict v;
    v.err = err;
    v.msg = msg;
    return v;
}

static Verdict Allow(Class c) {
    Verdict v;
    v.cls = c;
    return v;
}

// 只放行 AUTHENTICATE（P2=81，3G/IMS 上下文，数据 10‖RAND‖10‖AUTN，可选 Le=00）与 GET RESPONSE（00 C0 00 00 xx）。
// CLA 允许 00–03、40–4F（部分模组要求 APDU 自带通道位）。
static Verdict ClassifyApdu(const Bytes& a) {
    if (a.size() < 5) {
        return Deny(kErrForbidden, "APDU 过短");
    }
    const uint8_t cla = a[0], ins = a[1], p1 = a[2], p2 = a[3], p3 = a[4];
    if (!(cla <= 0x03 || (cla >= 0x40 && cla <= 0x4F))) {
        return Deny(kErrForbidden, "CLA 不允许");
    }
    switch (ins) {
        case 0x88:
            if (p1 != 0x00 || p2 != 0x81) {
                return Deny(kErrForbidden, "AUTHENTICATE 只允许 P1=00 P2=81");
            }
            if (p3 != 0x22 || (a.size() != 5 + 0x22 && a.size() != 5 + 0x22 + 1)) {
                return Deny(kErrForbidden, "AUTHENTICATE 长度不符");
            }
            if (a[5] != 0x10 || a[5 + 17] != 0x10) {
                return Deny(kErrForbidden, "AUTHENTICATE 数据体格式不符");
            }
            if (a.size() == 5 + 0x22 + 1 && a.back() != 0x00) {
                return Deny(kErrForbidden, "AUTHENTICATE Le 只允许 00");
            }
            return Allow(Class::Authenticate);
        case 0xC0:
            if (p1 != 0x00 || p2 != 0x00 || a.size() != 5) {
                return Deny(kErrForbidden, "GET RESPONSE 格式不符");
            }
            return Allow(Class::GetResponse);
        default:
            return Deny(kErrForbidden, "INS 不在白名单");
    }
}

Verdict Classify(const Request& req) {
    if (req.malformed) {
        return Deny(kErrBadRequest, "字段格式错误");
    }
    if (req.op == "at") {
        const std::string cmd = NormalizeAt(req.cmd);
        if (cmd == "AT+CIMI") {
            return Allow(Class::ReadImsi);
        }
        if (cmd == "AT+CGSN") {
            return Allow(Class::ReadImei);
        }
        if (cmd == "AT+CNUM") {
            return Allow(Class::ReadMsisdn);
        }
        if (cmd == "AT+CSCA?") {
            return Allow(Class::ReadSmsc);
        }
        if (IsReadEfDir(cmd)) {
            return Allow(Class::ReadEfDir);
        }
        return Deny(kErrForbidden, "AT 命令不在白名单");
    }
    if (req.op == "open") {
        const std::string aid = Upper(TrimSpace(req.aid));
        Bytes bytes;
        if (!uicc::HexDecode(aid, bytes) || aid.size() < 16 || aid.size() > 32) {
            return Deny(kErrForbidden, "AID 格式不合法");
        }
        if (aid.compare(0, 14, "A0000000871002") != 0 && aid.compare(0, 14, "A0000000871004") != 0) {
            return Deny(kErrForbidden, "只允许 USIM/ISIM 应用");
        }
        return Allow(Class::Open);
    }
    if (req.op == "close") {
        if (req.ch < 1 || req.ch > 19) {
            return Deny(kErrBadRequest, "通道号越界");
        }
        return Allow(Class::Close);
    }
    if (req.op == "reset") {
        return Allow(Class::Reset);
    }
    if (req.op == "apdu") {
        if (req.ch < 1 || req.ch > 19) {
            return Deny(kErrBadRequest, "通道号越界");
        }
        Bytes apdu;
        if (!uicc::HexDecode(TrimSpace(req.apdu), apdu)) {
            return Deny(kErrBadRequest, "APDU 不是合法 hex");
        }
        return ClassifyApdu(apdu);
    }
    return Deny(kErrForbidden, "未知操作");
}

// ---------- 限频 ----------

Limiter::Limiter(const LimitConfig& cfg) {
    const LimitConfig d;
    auth_.rate = (cfg.auth_per_minute > 0 ? cfg.auth_per_minute : d.auth_per_minute) / 60000.0;
    auth_.burst = cfg.auth_burst > 0 ? cfg.auth_burst : d.auth_burst;
    ops_.rate = (cfg.ops_per_minute > 0 ? cfg.ops_per_minute : d.ops_per_minute) / 60000.0;
    ops_.burst = cfg.ops_burst > 0 ? cfg.ops_burst : d.ops_burst;
}

bool Limiter::Bucket::Take(uint64_t now_ms) {
    if (!started) {
        started = true;
        tokens = burst;
    } else if (now_ms > last) {
        tokens += static_cast<double>(now_ms - last) * rate;
        if (tokens > burst) {
            tokens = burst;
        }
    }
    last = now_ms;
    if (tokens >= 1) {
        tokens -= 1;
        return true;
    }
    return false;
}

bool Limiter::Allow(Class cls, uint64_t now_ms) {
    if (!ops_.Take(now_ms)) {
        return false;
    }
    return cls != Class::Authenticate || auth_.Take(now_ms);
}

// ---------- AT 后端 ----------

std::string AtErrorText(const std::string& response, const char* fallback) {
    size_t pos = response.find("+CME ERROR");
    if (pos == std::string::npos) {
        pos = response.find("+CMS ERROR");
    }
    if (pos == std::string::npos) {
        pos = response.find("ERROR");
    }
    if (pos == std::string::npos) {
        return fallback;
    }
    size_t end = response.find_first_of("\r\n", pos);
    if (end == std::string::npos) {
        end = response.size();
    }
    return response.substr(pos, std::min<size_t>(end - pos, 48));
}

bool AtBackend::At(const std::string& cmd, uint32_t timeout_ms, std::string& resp, std::string& err) {
    if (port_.Exec(cmd, resp, timeout_ms)) {
        return true;
    }
    err = AtErrorText(resp, "timeout");
    return false;
}

bool AtBackend::Open(const std::string& aid_hex, uint32_t timeout_ms, int& ch, std::string& err) {
    Bytes aid;
    if (!uicc::HexDecode(aid_hex, aid)) {
        err = "bad aid";
        return false;
    }
    int cme = -1;
    switch (uicc::OpenLogicalChannel(port_, aid, timeout_ms, ch, cme)) {
        case uicc::AtResult::Ok:
            return true;
        case uicc::AtResult::AtFailed:
            err = cme >= 0 ? "+CME ERROR: " + std::to_string(cme) : "ERROR";
            return false;
        default:
            err = "bad response";
            return false;
    }
}

bool AtBackend::Close(int ch, uint32_t timeout_ms, std::string& err) {
    if (uicc::CloseLogicalChannel(port_, ch, timeout_ms)) {
        return true;
    }
    err = "ERROR";
    return false;
}

bool AtBackend::Transmit(int ch, const Bytes& apdu, uint32_t timeout_ms, Bytes& raw, std::string& err) {
    int cme = -1;
    switch (uicc::TransmitLogical(port_, ch, apdu, timeout_ms, raw, cme)) {
        case uicc::AtResult::Ok:
            return true;
        case uicc::AtResult::AtFailed:
            err = cme >= 0 ? "+CME ERROR: " + std::to_string(cme) : "ERROR";
            return false;
        default:
            err = "bad response";
            return false;
    }
}

// ---------- 执行器 ----------

static Response Fail(uint64_t id, const char* code, const std::string& msg) {
    Response r;
    r.id = id;
    r.ok = false;
    r.err = code;
    r.msg = msg;
    return r;
}

Response Executor::Handle(const Request& req, uint64_t now_ms, uint32_t budget_ms, Class& cls) {
    cls = Class::None;
    const Verdict v = Classify(req);
    if (v.err != nullptr) {
        return Fail(req.id, v.err, v.msg);
    }
    if (!lim_.Allow(v.cls, now_ms)) {
        return Fail(req.id, kErrRateLimited, ClassName(v.cls));
    }
    cls = v.cls;
    const uint32_t timeout = budget_ms < kAtTimeoutMs ? budget_ms : kAtTimeoutMs;
    if (timeout < 200) {
        return Fail(req.id, kErrModem, "timeout");
    }
    std::string err;
    Response r;
    r.id = req.id;
    if (req.op == "at") {
        if (!b_.At(NormalizeAt(req.cmd), timeout, r.resp, err)) {
            return Fail(req.id, kErrModem, err);
        }
        r.ok = true;
        return r;
    }
    if (req.op == "open") {
        int ch = -1;
        if (!b_.Open(Upper(TrimSpace(req.aid)), timeout, ch, err)) {
            return Fail(req.id, kErrModem, err);
        }
        opened_.insert(ch);
        r.ok = true;
        r.ch = ch;
        return r;
    }
    if (req.op == "close") {
        if (opened_.count(req.ch) == 0) {
            return Fail(req.id, kErrForbidden, "通道不是本会话打开的");
        }
        opened_.erase(req.ch);
        if (!b_.Close(req.ch, timeout, err)) {
            return Fail(req.id, kErrModem, err);
        }
        r.ok = true;
        return r;
    }
    if (req.op == "reset") {
        CloseAll(timeout < 3000 ? timeout : 3000);
        r.ok = true;
        return r;
    }
    // apdu
    if (opened_.count(req.ch) == 0) {
        return Fail(req.id, kErrForbidden, "通道不是本会话打开的");
    }
    Bytes apdu;
    uicc::HexDecode(TrimSpace(req.apdu), apdu);  // Classify 已校验
    Bytes raw;
    if (!b_.Transmit(req.ch, apdu, timeout, raw, err)) {
        return Fail(req.id, kErrModem, err);
    }
    if (raw.size() < 2) {
        return Fail(req.id, kErrModem, "响应短于 2 字节");
    }
    r.ok = true;
    r.sw = uicc::HexEncode(raw.data() + raw.size() - 2, 2);
    r.data = uicc::HexEncode(raw.data(), raw.size() - 2);
    return r;
}

void Executor::CloseAll(uint32_t timeout_ms) {
    std::set<int> channels;
    channels.swap(opened_);
    for (int ch : channels) {
        std::string err;
        b_.Close(ch, timeout_ms, err);
    }
}

// ---------- 帧编解码 ----------

static std::string JsonString(const cJSON* obj, const char* key, bool& bad) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (item == nullptr || cJSON_IsNull(item)) {
        return std::string();
    }
    if (!cJSON_IsString(item) || item->valuestring == nullptr) {
        bad = true;
        return std::string();
    }
    return item->valuestring;
}

static bool JsonInt(const cJSON* obj, const char* key, double max, double& out, bool& bad) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (item == nullptr || cJSON_IsNull(item)) {
        return false;
    }
    if (!cJSON_IsNumber(item) || item->valuedouble < 0 || item->valuedouble > max ||
        std::floor(item->valuedouble) != item->valuedouble) {
        bad = true;
        return false;
    }
    out = item->valuedouble;
    return true;
}

bool ParseInbound(const char* data, size_t len, Inbound& out) {
    out = Inbound();
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_ParseWithLength(data, len), cJSON_Delete);
    if (!root || !cJSON_IsObject(root.get())) {
        return false;
    }
    const cJSON* obj = root.get();
    bool bad = false;
    const std::string type = JsonString(obj, "type", bad);
    if (!type.empty()) {
        out.proto = JsonString(obj, "proto", bad);
        if (type == "challenge") {
            out.kind = InKind::Challenge;
            out.nonce = JsonString(obj, "nonce", bad);
        } else if (type == "ready") {
            out.kind = InKind::Ready;
            out.session = JsonString(obj, "session", bad);
            out.proof = JsonString(obj, "proof", bad);
            double ping = 0;
            if (JsonInt(obj, "ping_sec", 3600, ping, bad)) {
                out.ping_sec = static_cast<int>(ping);
            }
        } else if (type == "error") {
            out.kind = InKind::Error;
            out.err = JsonString(obj, "err", bad);
        } else if (type == "status") {
            out.kind = InKind::Status;
            out.state = JsonString(obj, "state", bad);
        } else {
            out.kind = InKind::Other;
        }
        if (bad && out.kind != InKind::Status && out.kind != InKind::Other) {
            out.kind = InKind::Invalid;
            return false;
        }
        return true;
    }
    const cJSON* op = cJSON_GetObjectItemCaseSensitive(obj, "op");
    if (!cJSON_IsString(op) || op->valuestring == nullptr) {
        return false;
    }
    out.kind = InKind::Request;
    Request& req = out.req;
    req.op = op->valuestring;
    double id = 0;
    if (JsonInt(obj, "id", 9007199254740991.0, id, bad)) {
        req.id = static_cast<uint64_t>(id);
    }
    const cJSON* args = cJSON_GetObjectItemCaseSensitive(obj, "args");
    if (cJSON_IsObject(args)) {
        req.cmd = JsonString(args, "cmd", bad);
        req.aid = JsonString(args, "aid", bad);
        req.apdu = JsonString(args, "apdu", bad);
        double ch = 0;
        if (JsonInt(args, "ch", 255, ch, bad)) {
            req.ch = static_cast<int>(ch);
        }
    } else if (args != nullptr && !cJSON_IsNull(args)) {
        bad = true;
    }
    req.malformed = bad;
    return true;
}

static std::string PrintAndFree(cJSON* obj) {
    std::string out;
    if (obj == nullptr) {
        return out;
    }
    char* printed = cJSON_PrintUnformatted(obj);
    if (printed != nullptr) {
        out = printed;
        cJSON_free(printed);
    }
    cJSON_Delete(obj);
    return out;
}

std::string EncodeAuth(const std::string& device, const std::string& cnonce, const std::string& mac,
                       const std::string& fw, const std::string& sim) {
    cJSON* obj = cJSON_CreateObject();
    if (obj == nullptr) {
        return std::string();
    }
    cJSON_AddStringToObject(obj, "type", "auth");
    cJSON_AddStringToObject(obj, "device", device.c_str());
    cJSON_AddStringToObject(obj, "cnonce", cnonce.c_str());
    cJSON_AddStringToObject(obj, "mac", mac.c_str());
    cJSON_AddStringToObject(obj, "fw", fw.c_str());
    cJSON_AddStringToObject(obj, "sim", sim.c_str());
    return PrintAndFree(obj);
}

std::string EncodeResponse(const Response& resp) {
    cJSON* obj = cJSON_CreateObject();
    if (obj == nullptr) {
        return std::string();
    }
    cJSON_AddNumberToObject(obj, "id", static_cast<double>(resp.id));
    cJSON_AddBoolToObject(obj, "ok", resp.ok);
    if (!resp.sw.empty()) {
        cJSON_AddStringToObject(obj, "sw", resp.sw.c_str());
    }
    if (!resp.data.empty()) {
        cJSON_AddStringToObject(obj, "data", resp.data.c_str());
    }
    if (resp.ch != 0) {
        cJSON_AddNumberToObject(obj, "ch", resp.ch);
    }
    if (!resp.resp.empty()) {
        cJSON_AddStringToObject(obj, "resp", resp.resp.c_str());
    }
    if (!resp.err.empty()) {
        cJSON_AddStringToObject(obj, "err", resp.err.c_str());
    }
    if (!resp.msg.empty()) {
        cJSON_AddStringToObject(obj, "msg", resp.msg.c_str());
    }
    return PrintAndFree(obj);
}

// ---------- 配置 ----------

bool ParseWssUrl(const std::string& url, std::string& host, int& port, std::string& path) {
    static const char kScheme[] = "wss://";
    if (url.compare(0, sizeof(kScheme) - 1, kScheme) != 0) {
        return false;
    }
    const size_t start = sizeof(kScheme) - 1;
    size_t slash = url.find('/', start);
    const std::string authority = url.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
    path = slash == std::string::npos ? "/" : url.substr(slash);
    const size_t colon = authority.find(':');
    host = authority.substr(0, colon);
    port = 443;
    if (colon != std::string::npos) {
        const std::string p = authority.substr(colon + 1);
        if (p.empty() || p.size() > 5) {
            return false;
        }
        port = 0;
        for (char c : p) {
            if (c < '0' || c > '9') {
                return false;
            }
            port = port * 10 + (c - '0');
        }
        if (port < 1 || port > 65535) {
            return false;
        }
    }
    if (host.empty() || host.size() > 128) {
        return false;
    }
    for (char c : host) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '.')) {
            return false;
        }
    }
    for (char c : path) {
        if (static_cast<unsigned char>(c) <= ' ' || c == '"' || c == 0x7F) {
            return false;
        }
    }
    return path.size() <= 128;
}

bool ParseConfigText(const std::string& text, Config& out) {
    std::string content = text;
    if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB && static_cast<unsigned char>(content[2]) == 0xBF) {
        content.erase(0, 3);  // Windows 记事本的 BOM
    }
    std::string lines[3];
    int count = 0;
    size_t at = 0;
    while (at <= content.size() && count < 3) {
        size_t end = content.find_first_of("\r\n", at);
        if (end == std::string::npos) {
            end = content.size();
        }
        const std::string line = TrimSpace(content.substr(at, end - at));
        if (!line.empty() && line[0] != '#') {
            lines[count++] = line;
        }
        at = end + 1;
    }
    if (count < 2) {
        return false;
    }
    Config cfg;
    cfg.device = lines[0];
    cfg.token = lines[1];
    if (cfg.device.size() > 64) {
        return false;
    }
    for (char c : cfg.device) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.')) {
            return false;
        }
    }
    Bytes token;
    if (cfg.token.size() < 32 || cfg.token.size() > 128 || !uicc::HexDecode(cfg.token, token)) {
        return false;
    }
    if (!ParseWssUrl(count >= 3 ? lines[2] : std::string(kDefaultUrl), cfg.host, cfg.port, cfg.path)) {
        return false;
    }
    out = cfg;
    return true;
}

// ---------- 鉴权结果归类 ----------

const char* AuthResultName(AuthResult r) {
    switch (r) {
        case AuthResult::Success: return "success";
        case AuthResult::SyncFailure: return "sync_failure";
        case AuthResult::MacFailure: return "mac_failure";
        case AuthResult::CardError: return "card_error";
        case AuthResult::Failed: return "failed";
        default: return "none";
    }
}

RequestLog MakeRequestLog(Class cls, const Response& resp, uint64_t start_ms, uint64_t end_ms) {
    RequestLog log;
    log.cls = cls;
    log.ok = resp.ok;
    log.ms = static_cast<uint32_t>(end_ms > start_ms ? end_ms - start_ms : 0);
    log.end_ms = end_ms;
    Bytes sw;
    if (resp.sw.size() == 4 && uicc::HexDecode(resp.sw, sw)) {
        log.sw = static_cast<uint16_t>((sw[0] << 8) | sw[1]);
        log.has_sw = true;
    }
    Bytes head;
    if (resp.data.size() >= 2 && uicc::HexDecode(resp.data.substr(0, 2), head)) {
        log.data0 = head[0];
        log.has_data = true;
    }
    if (resp.err == kErrForbidden) {
        log.err = kErrForbidden;
    } else if (resp.err == kErrBadRequest) {
        log.err = kErrBadRequest;
    } else if (resp.err == kErrRateLimited) {
        log.err = kErrRateLimited;
    } else if (resp.err == kErrModem) {
        log.err = kErrModem;
    }
    return log;
}

static AuthResult ByTag(const RequestLog& log) {
    if (log.has_data && log.data0 == 0xDB) {
        return AuthResult::Success;
    }
    if (log.has_data && log.data0 == 0xDC) {
        return AuthResult::SyncFailure;
    }
    return AuthResult::CardError;
}

void AuthTracker::Finish(AuthResult r, uint16_t sw, uint64_t end_ms) {
    pending_ = false;
    last_.valid = true;
    last_.result = r;
    last_.sw = sw;
    last_.ms = static_cast<uint32_t>(end_ms > start_ms_ ? end_ms - start_ms_ : 0);
    last_.end_ms = end_ms;
}

bool AuthTracker::Feed(const RequestLog& log) {
    if (log.cls == Class::Authenticate) {
        ++count_;
        start_ms_ = log.end_ms - log.ms;
        if (!log.ok || !log.has_sw) {
            Finish(AuthResult::Failed, 0, log.end_ms);
            return true;
        }
        if ((log.sw >> 8) == 0x61) {
            pending_ = true;  // T=0 卡：等服务器续取 GET RESPONSE
            return false;
        }
        if (log.sw == 0x9000) {
            Finish(ByTag(log), log.sw, log.end_ms);
        } else if (log.sw == 0x9862) {
            Finish(AuthResult::MacFailure, log.sw, log.end_ms);
        } else {
            Finish(AuthResult::CardError, log.sw, log.end_ms);
        }
        return true;
    }
    if (log.cls == Class::GetResponse && pending_) {
        if (!log.ok || !log.has_sw) {
            Finish(AuthResult::Failed, 0, log.end_ms);
        } else if (log.sw == 0x9000) {
            Finish(ByTag(log), log.sw, log.end_ms);
        } else if ((log.sw >> 8) == 0x61) {
            return false;  // 还有数据要续取
        } else {
            Finish(AuthResult::CardError, log.sw, log.end_ms);
        }
        return true;
    }
    if (log.cls == Class::Close || log.cls == Class::Reset) {
        pending_ = false;  // 通道已关，结果不会再来
    }
    return false;
}

}  // namespace vowifi
