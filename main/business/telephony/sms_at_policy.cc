#include "sms_at_policy.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "sms_pdu.h"

namespace sms {
namespace {

std::string Upper(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return out;
}

bool AllDigits(const std::string& s, size_t min_len, size_t max_len) {
    if (s.size() < min_len || s.size() > max_len) {
        return false;
    }
    for (char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

bool AllHex(const std::string& s) {
    for (char c : s) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    return true;
}

std::vector<std::string> SplitComma(const std::string& s) {
    std::vector<std::string> parts;
    std::string current;
    bool quoted = false;
    for (char c : s) {
        if (c == '"') {
            quoted = !quoted;
        }
        if (c == ',' && !quoted) {
            parts.push_back(current);
            current.clear();
            continue;
        }
        current.push_back(c);
    }
    parts.push_back(current);
    return parts;
}

bool Unquote(const std::string& s, std::string& out) {
    if (s.size() < 2 || s.front() != '"' || s.back() != '"') {
        return false;
    }
    out = s.substr(1, s.size() - 2);
    return true;
}

AtCheck Deny(const char* reason) {
    return {AtVerdict::Deny, reason};
}

AtCheck Allow() {
    return {AtVerdict::Allow, ""};
}

// 显式拒绝的命令名（不论查询或设置形式）
constexpr const char* kDenied[] = {"CFUN", "ECRST", "CLCK", "CPWD", "CMGD", "CMGS", "CMGW", "CMSS"};
// 只能执行、不带参数即可放行的查询命令
constexpr const char* kExecAllowed[] = {"CLAC", "CGMR", "CGMI", "CGMM", "CMGL"};
// 短信相关：允许带参数的设置/读取
constexpr const char* kSmsSettable[] = {"CMGF", "CNMI", "CPMS", "CSMS", "CGSMS", "CMGL", "CMGR"};

bool InList(const std::string& name, const char* const* list, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (name == list[i]) {
            return true;
        }
    }
    return false;
}

std::string SummarizePdu(const std::string& hex) {
    Deliver deliver;
    char buffer[200];
    if (!DecodePdu(hex, deliver)) {
        std::snprintf(buffer, sizeof(buffer), "<pdu bytes=%u undecodable>", static_cast<unsigned>(hex.size() / 2));
        return buffer;
    }
    if (deliver.type != PduType::Deliver) {
        std::snprintf(buffer, sizeof(buffer), "<pdu bytes=%u type=%s>", static_cast<unsigned>(hex.size() / 2),
                      deliver.type == PduType::Submit ? "submit" : "status_report");
        return buffer;
    }
    const char* alphabet = deliver.alphabet == Alphabet::Gsm7 ? "gsm7" : deliver.alphabet == Alphabet::Ucs2 ? "ucs2" : "8bit";
    std::string from = MaskNumber(deliver.sender);
    for (char& c : from) {
        if (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20) {
            c = '?';
        }
    }
    if (from.size() > 24) {
        from.resize(24);
    }
    char part[24] = "";
    if (deliver.concat.present) {
        std::snprintf(part, sizeof(part), " part=%u/%u", deliver.concat.seq, deliver.concat.total);
    }
    std::snprintf(buffer, sizeof(buffer), "<pdu bytes=%u type=deliver from=%s toa=%02X dcs=%02X alphabet=%s text_chars=%u%s>",
                  static_cast<unsigned>(hex.size() / 2), from.c_str(), deliver.sender_toa, deliver.dcs, alphabet,
                  static_cast<unsigned>(Utf8Length(deliver.text)), part);
    return buffer;
}

// 引号内看起来像号码的内容只保留首尾；再把 14 位及以上连续数字整体打码
std::string RedactGenericLine(const std::string& line) {
    std::string step;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] != '"') {
            step.push_back(line[i]);
            continue;
        }
        const size_t close = line.find('"', i + 1);
        if (close == std::string::npos) {
            step.append(line, i, std::string::npos);
            break;
        }
        const std::string inner = line.substr(i + 1, close - i - 1);
        size_t digits = 0;
        bool numeric = !inner.empty();
        for (char c : inner) {
            if (c >= '0' && c <= '9') {
                ++digits;
            } else if (c != '+' && c != ' ' && c != '-') {
                numeric = false;
            }
        }
        step.push_back('"');
        step += numeric && digits >= 5 ? MaskNumber(inner) : inner;
        step.push_back('"');
        i = close;
    }
    std::string out;
    for (size_t i = 0; i < step.size();) {
        if (step[i] >= '0' && step[i] <= '9') {
            size_t j = i;
            while (j < step.size() && step[j] >= '0' && step[j] <= '9') {
                ++j;
            }
            if (j - i >= 14) {
                char buffer[24];
                std::snprintf(buffer, sizeof(buffer), "<%u digits>", static_cast<unsigned>(j - i));
                out += buffer;
            } else {
                out.append(step, i, j - i);
            }
            i = j;
            continue;
        }
        const unsigned char c = static_cast<unsigned char>(step[i]);
        out.push_back(c < 0x20 && c != '\t' ? '?' : step[i]);
        ++i;
    }
    return out;
}

std::string RedactCgla(const std::string& line) {
    // +CGLA: <length>,"<response>"
    const size_t colon = line.find(':');
    const std::vector<std::string> parts = SplitComma(line.substr(colon + 1));
    const size_t quote = parts.size() == 2 ? parts[1].find('"') : std::string::npos;
    std::string data;
    if (!parts.empty()) {
        // 兼容不带引号、只有一个字段或带空白/回车的写法：取最后一个字段，只保留十六进制字符
        const std::string& last = parts.back();
        const size_t q = last.find('"');
        const std::string raw = q != std::string::npos ? last.substr(q) : last;
        if (!Unquote(raw, data)) {
            data.clear();
            for (char c : raw) {
                if (std::isxdigit(static_cast<unsigned char>(c))) data.push_back(c);
            }
        }
    }
    if (data.empty() || !AllHex(data)) {
        return "+CGLA: <redacted>";
    }
    char buffer[96];
    if (data.size() < 4) {
        std::snprintf(buffer, sizeof(buffer), "+CGLA: %s,\"<redacted>\"", parts[0].c_str());
        return buffer;
    }
    const std::string sw = Upper(data.substr(data.size() - 4));
    std::snprintf(buffer, sizeof(buffer), "+CGLA: %u,\"<%u data bytes redacted>%s\" SW=%s",
                  static_cast<unsigned>(data.size()), static_cast<unsigned>((data.size() - 4) / 2), sw.c_str(),
                  sw.c_str());
    return buffer;
}

std::string RedactLines(const std::string& text, bool cgla, bool crsm) {
    std::vector<std::string> lines;
    {
        std::string current;
        for (char c : text) {
            if (c == '\r' || c == '\n') {
                if (!current.empty()) {
                    lines.push_back(current);
                    current.clear();
                }
                continue;
            }
            current.push_back(c);
        }
        if (!current.empty()) {
            lines.push_back(current);
        }
    }
    std::string out;
    bool body_next = false;
    for (const std::string& raw : lines) {
        std::string line;
        if (body_next) {
            body_next = false;
            bool hex = raw.size() >= 2 && raw.size() % 2 == 0 && AllHex(raw);
            if (hex) {
                line = SummarizePdu(raw);
            } else {
                char buffer[48];
                std::snprintf(buffer, sizeof(buffer), "<text chars=%u>", static_cast<unsigned>(Utf8Length(raw)));
                line = buffer;
            }
        } else if (cgla && raw.compare(0, 6, "+CGLA:") == 0) {
            line = RedactCgla(raw);
        } else if (crsm && raw.compare(0, 6, "+CRSM:") == 0) {
            line = raw;  // EF_DIR 记录只含应用 AID 与标签，不含用户标识
        } else {
            for (const char* head : {"+CMGL:", "+CMGR:", "+CMT:", "+CDS:"}) {
                if (raw.compare(0, std::strlen(head), head) == 0) {
                    body_next = true;
                    break;
                }
            }
            line = RedactGenericLine(raw);
        }
        if (!out.empty()) {
            out.push_back('\n');
        }
        out += line;
    }
    return out;
}

}  // namespace

AtCheck CheckDebugAt(const std::string& input) {
    std::string line = input;
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.front()))) line.erase(line.begin());
    if (line.size() < 2 || line.size() > 600) {
        return Deny("bad_length");
    }
    for (char c : line) {
        if (static_cast<unsigned char>(c) < 0x20 || c == ';') {
            return Deny("control_or_chained");
        }
    }
    const std::string upper = Upper(line);
    if (upper.compare(0, 2, "AT") != 0) {
        return Deny("not_at");
    }
    if (upper == "ATI") {
        return Allow();
    }
    if (upper.compare(0, 3, "AT+") != 0) {
        return Deny(upper.compare(0, 3, "ATD") == 0 ? "dial_denied" : "not_whitelisted");
    }
    size_t end = 3;
    while (end < upper.size() && std::isalnum(static_cast<unsigned char>(upper[end]))) {
        ++end;
    }
    const std::string name = upper.substr(3, end - 3);
    const std::string tail = line.substr(end);  // 原始大小写，含 = / ? 与参数
    if (name.empty()) {
        return Deny("bad_command");
    }
    if (InList(name, kDenied, sizeof(kDenied) / sizeof(kDenied[0]))) {
        return Deny("denied_command");
    }
    if (name == "ECSIMCFG" && !tail.empty() && tail[0] == '=') {
        return Deny("denied_command");
    }
    // SIM 访问：严格限定参数
    if (name == "CRSM") {
        const std::vector<std::string> p = tail.size() > 1 && tail[0] == '=' ? SplitComma(tail.substr(1)) : std::vector<std::string>{};
        if (p.size() == 5 && p[0] == "178" && p[1] == "12032" && AllDigits(p[2], 1, 3) && p[3] == "4" && p[4] == "0") {
            const int record = std::atoi(p[2].c_str());
            if (record >= 1 && record <= 254) {
                return Allow();
            }
        }
        return Deny("crsm_restricted");
    }
    if (name == "CCHO") {
        std::string aid;
        if (tail.size() > 1 && tail[0] == '=' && Unquote(tail.substr(1), aid) && aid.size() >= 10 && aid.size() <= 32 &&
            aid.size() % 2 == 0 && AllHex(aid)) {
            return Allow();
        }
        return Deny("ccho_restricted");
    }
    if (name == "CCHC") {
        if (tail.size() > 1 && tail[0] == '=' && AllDigits(tail.substr(1), 1, 3)) {
            return Allow();
        }
        return Deny("cchc_restricted");
    }
    if (name == "CGLA") {
        const std::vector<std::string> p = tail.size() > 1 && tail[0] == '=' ? SplitComma(tail.substr(1)) : std::vector<std::string>{};
        std::string apdu;
        if (p.size() == 3 && AllDigits(p[0], 1, 3) && AllDigits(p[1], 1, 3) && Unquote(p[2], apdu) && AllHex(apdu) &&
            apdu.size() % 2 == 0 && apdu.size() >= 8 && apdu.size() <= 2 * 261 &&
            static_cast<size_t>(std::atoi(p[1].c_str())) == apdu.size()) {
            const std::string head = Upper(apdu.substr(0, 4));
            if (head == "0088" || head == "00C0") {
                return {AtVerdict::AllowRateLimited, ""};
            }
            return Deny("cgla_apdu_not_allowed");
        }
        return Deny("cgla_restricted");
    }
    if (name == "CSIM") {
        return tail == "=?" ? Allow() : Deny("csim_restricted");
    }
    // 通用查询：AT+XXX? 与 AT+XXX=?
    if (tail == "?" || tail == "=?") {
        return Allow();
    }
    if (tail.empty() && InList(name, kExecAllowed, sizeof(kExecAllowed) / sizeof(kExecAllowed[0]))) {
        return Allow();
    }
    if (!tail.empty() && tail[0] == '=' && InList(name, kSmsSettable, sizeof(kSmsSettable) / sizeof(kSmsSettable[0]))) {
        for (size_t i = 1; i < tail.size(); ++i) {
            const char c = tail[i];
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != ',' && c != '"' && c != ' ') {
                return Deny("bad_arguments");
            }
        }
        return Allow();
    }
    return Deny("not_whitelisted");
}

std::string RedactAtText(const std::string& command, const std::string& text) {
    const std::string upper = Upper(command);
    return RedactLines(text, upper.compare(0, 7, "AT+CGLA") == 0, upper.compare(0, 7, "AT+CRSM") == 0);
}

std::string RedactUrc(const std::string& urc) {
    return RedactLines(urc, false, false);
}

}  // namespace sms
