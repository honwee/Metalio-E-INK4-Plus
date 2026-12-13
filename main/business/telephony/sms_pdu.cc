#include "sms_pdu.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace sms {
namespace {

// GSM 7 位默认字母表 -> Unicode（23.038 6.2.1）
constexpr uint16_t kGsmBasic[128] = {
    0x0040, 0x00A3, 0x0024, 0x00A5, 0x00E8, 0x00E9, 0x00F9, 0x00EC, 0x00F2, 0x00C7, 0x000A, 0x00D8, 0x00F8, 0x000D,
    0x00C5, 0x00E5, 0x0394, 0x005F, 0x03A6, 0x0393, 0x039B, 0x03A9, 0x03A0, 0x03A8, 0x03A3, 0x0398, 0x039E, 0x00A0,
    0x00C6, 0x00E6, 0x00DF, 0x00C9, 0x0020, 0x0021, 0x0022, 0x0023, 0x00A4, 0x0025, 0x0026, 0x0027, 0x0028, 0x0029,
    0x002A, 0x002B, 0x002C, 0x002D, 0x002E, 0x002F, 0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
    0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F, 0x00A1, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045,
    0x0046, 0x0047, 0x0048, 0x0049, 0x004A, 0x004B, 0x004C, 0x004D, 0x004E, 0x004F, 0x0050, 0x0051, 0x0052, 0x0053,
    0x0054, 0x0055, 0x0056, 0x0057, 0x0058, 0x0059, 0x005A, 0x00C4, 0x00D6, 0x00D1, 0x00DC, 0x00A7, 0x00BF, 0x0061,
    0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067, 0x0068, 0x0069, 0x006A, 0x006B, 0x006C, 0x006D, 0x006E, 0x006F,
    0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077, 0x0078, 0x0079, 0x007A, 0x00E4, 0x00F6, 0x00F1,
    0x00FC, 0x00E0,
};

// 扩展表（前缀 0x1B）
struct GsmExt {
    uint8_t code;
    uint16_t unicode;
};
constexpr GsmExt kGsmExt[] = {
    {0x0A, 0x000C}, {0x14, 0x005E}, {0x28, 0x007B}, {0x29, 0x007D}, {0x2F, 0x005C},
    {0x3C, 0x005B}, {0x3D, 0x007E}, {0x3E, 0x005D}, {0x40, 0x007C}, {0x65, 0x20AC},
};

constexpr uint8_t kGsmEscape = 0x1B;
constexpr size_t kGsmSingle = 160;
constexpr size_t kGsmMulti = 153;  // 6 字节 UDH 占 7 个七位组
constexpr size_t kUcs2Single = 70;
constexpr size_t kUcs2Multi = 67;  // 6 字节 UDH 占 3 个 16 位单元

void SetError(std::string* error, const char* text) {
    if (error != nullptr) {
        *error = text;
    }
}

int HexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

bool HexToBytes(const std::string& hex, std::vector<uint8_t>& out) {
    if (hex.empty() || hex.size() % 2 != 0) {
        return false;
    }
    out.resize(hex.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) {
        const int hi = HexValue(hex[2 * i]);
        const int lo = HexValue(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = static_cast<uint8_t>(hi << 4 | lo);
    }
    return true;
}

void AppendHex(std::string& out, uint8_t value) {
    static const char kDigits[] = "0123456789ABCDEF";
    out.push_back(kDigits[value >> 4]);
    out.push_back(kDigits[value & 0x0F]);
}

void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// 非法序列按 U+FFFD 处理，不中断
std::vector<uint32_t> DecodeUtf8(const std::string& text) {
    std::vector<uint32_t> cps;
    cps.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        const uint8_t lead = static_cast<uint8_t>(text[i]);
        size_t len = 0;
        uint32_t cp = 0;
        if (lead < 0x80) {
            len = 1;
            cp = lead;
        } else if ((lead & 0xE0) == 0xC0) {
            len = 2;
            cp = lead & 0x1F;
        } else if ((lead & 0xF0) == 0xE0) {
            len = 3;
            cp = lead & 0x0F;
        } else if ((lead & 0xF8) == 0xF0) {
            len = 4;
            cp = lead & 0x07;
        } else {
            cps.push_back(0xFFFD);
            ++i;
            continue;
        }
        if (i + len > text.size()) {
            cps.push_back(0xFFFD);
            break;
        }
        bool ok = true;
        for (size_t k = 1; k < len; ++k) {
            const uint8_t c = static_cast<uint8_t>(text[i + k]);
            if ((c & 0xC0) != 0x80) {
                ok = false;
                break;
            }
            cp = cp << 6 | (c & 0x3F);
        }
        if (!ok || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            cps.push_back(0xFFFD);
            ++i;
            continue;
        }
        cps.push_back(cp);
        i += len;
    }
    return cps;
}

// 返回该字符需要的七位组数（0 表示 GSM 字母表无法表示）
int GsmEncodeChar(uint32_t cp, uint8_t out[2]) {
    if (cp == 0x00A0) {
        return 0;  // 0x1B 位置的不间断空格不作为可编码字符
    }
    for (uint8_t i = 0; i < 128; ++i) {
        if (i != kGsmEscape && kGsmBasic[i] == cp) {
            out[0] = i;
            return 1;
        }
    }
    for (const auto& ext : kGsmExt) {
        if (ext.unicode == cp) {
            out[0] = kGsmEscape;
            out[1] = ext.code;
            return 2;
        }
    }
    return 0;
}

void AppendGsmSeptets(std::string& out, const std::vector<uint8_t>& septets) {
    for (size_t i = 0; i < septets.size(); ++i) {
        const uint8_t s = septets[i];
        if (s == kGsmEscape) {
            if (i + 1 < septets.size()) {
                const uint8_t code = septets[++i];
                uint32_t cp = 0;
                for (const auto& ext : kGsmExt) {
                    if (ext.code == code) {
                        cp = ext.unicode;
                        break;
                    }
                }
                // 未定义的扩展码按基本表字符显示（23.038 要求）
                AppendUtf8(out, cp != 0 ? cp : kGsmBasic[code & 0x7F]);
            }
            continue;
        }
        AppendUtf8(out, kGsmBasic[s & 0x7F]);
    }
}

// 从 data 的 start_bit 起解包 count 个七位组
std::vector<uint8_t> UnpackSeptets(const uint8_t* data, size_t bytes, size_t start_bit, size_t count) {
    std::vector<uint8_t> out;
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const size_t bit = start_bit + i * 7;
        const size_t byte = bit / 8;
        const unsigned shift = bit % 8;
        if (byte >= bytes) {
            break;
        }
        unsigned value = data[byte] >> shift;
        if (shift > 1 && byte + 1 < bytes) {
            value |= static_cast<unsigned>(data[byte + 1]) << (8 - shift);
        }
        out.push_back(static_cast<uint8_t>(value & 0x7F));
    }
    return out;
}

void PackSeptets(std::vector<uint8_t>& buffer, size_t start_bit, const std::vector<uint8_t>& septets) {
    const size_t total_bits = start_bit + septets.size() * 7;
    buffer.resize((total_bits + 7) / 8, 0);
    for (size_t i = 0; i < septets.size(); ++i) {
        const size_t bit = start_bit + i * 7;
        const size_t byte = bit / 8;
        const unsigned shift = bit % 8;
        const unsigned value = septets[i] & 0x7F;
        buffer[byte] |= static_cast<uint8_t>(value << shift);
        if (shift > 1) {
            buffer[byte + 1] |= static_cast<uint8_t>(value >> (8 - shift));
        }
    }
}

std::string DecodeSemiOctets(const uint8_t* data, size_t digits) {
    static const char kChars[] = "0123456789*#abc";
    std::string out;
    for (size_t i = 0; i < digits; ++i) {
        const uint8_t octet = data[i / 2];
        const uint8_t nibble = (i % 2 == 0) ? (octet & 0x0F) : (octet >> 4);
        if (nibble == 0x0F) {
            break;
        }
        out.push_back(kChars[nibble]);
    }
    return out;
}

int Bcd(uint8_t octet) {
    return (octet & 0x0F) * 10 + (octet >> 4);
}

int64_t DaysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

// 服务中心时间戳：7 个半字节交换的 BCD，末字节为时区（15 分钟为单位，bit3 为负号）
int64_t DecodeScts(const uint8_t* t) {
    const int yy = Bcd(t[0]);
    const int month = Bcd(t[1]);
    const int day = Bcd(t[2]);
    const int hour = Bcd(t[3]);
    const int minute = Bcd(t[4]);
    const int second = Bcd(t[5]);
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 59) {
        return 0;
    }
    int quarters = (t[6] & 0x07) * 10 + (t[6] >> 4);
    if (t[6] & 0x08) {
        quarters = -quarters;
    }
    const int year = yy < 70 ? 2000 + yy : 1900 + yy;
    const int64_t local = DaysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day)) * 86400 +
                          hour * 3600 + minute * 60 + second;
    return local - static_cast<int64_t>(quarters) * 15 * 60;
}

Alphabet AlphabetFromDcs(uint8_t dcs, bool& compressed) {
    compressed = false;
    if ((dcs & 0x80) == 0) {  // 00xx / 01xx 通用编码组
        compressed = (dcs & 0x20) != 0;
        switch ((dcs >> 2) & 0x03) {
            case 1:
                return Alphabet::Data8;
            case 2:
                return Alphabet::Ucs2;
            default:
                return Alphabet::Gsm7;
        }
    }
    const uint8_t group = dcs >> 4;
    if (group == 0x0F) {
        return (dcs & 0x04) ? Alphabet::Data8 : Alphabet::Gsm7;
    }
    if (group == 0x0E) {
        return Alphabet::Ucs2;
    }
    return Alphabet::Gsm7;  // 1100/1101 消息等待组及保留组按 GSM7
}

void ParseUdh(const uint8_t* udh, size_t length, ConcatInfo& concat) {
    size_t pos = 0;
    while (pos + 2 <= length) {
        const uint8_t id = udh[pos];
        const uint8_t len = udh[pos + 1];
        if (pos + 2 + len > length) {
            break;
        }
        const uint8_t* data = udh + pos + 2;
        if (id == 0x00 && len == 3 && data[1] != 0 && data[2] != 0 && data[2] <= data[1]) {
            concat.present = true;
            concat.ref = data[0];
            concat.total = data[1];
            concat.seq = data[2];
        } else if (id == 0x08 && len == 4 && data[2] != 0 && data[3] != 0 && data[3] <= data[2]) {
            concat.present = true;
            concat.ref = static_cast<uint16_t>(data[0] << 8 | data[1]);
            concat.total = data[2];
            concat.seq = data[3];
        }
        pos += 2 + len;
    }
}

struct CodedText {
    Alphabet alphabet = Alphabet::Gsm7;
    std::vector<std::vector<uint8_t>> units;  // 每个字符的编码：GSM7 为 1-2 个七位组，UCS2 为 2 或 4 字节
    size_t unit_count = 0;                    // GSM7 七位组 / UCS2 16 位单元总数
};

CodedText CodeText(const std::string& utf8) {
    const std::vector<uint32_t> cps = DecodeUtf8(utf8);
    CodedText coded;
    bool gsm = true;
    for (uint32_t cp : cps) {
        uint8_t tmp[2];
        if (GsmEncodeChar(cp, tmp) == 0) {
            gsm = false;
            break;
        }
    }
    coded.alphabet = gsm ? Alphabet::Gsm7 : Alphabet::Ucs2;
    coded.units.reserve(cps.size());
    for (uint32_t cp : cps) {
        if (gsm) {
            uint8_t tmp[2];
            const int n = GsmEncodeChar(cp, tmp);
            coded.units.emplace_back(tmp, tmp + n);
            coded.unit_count += static_cast<size_t>(n);
        } else if (cp >= 0x10000) {
            const uint32_t v = cp - 0x10000;
            const uint16_t hi = static_cast<uint16_t>(0xD800 | (v >> 10));
            const uint16_t lo = static_cast<uint16_t>(0xDC00 | (v & 0x3FF));
            coded.units.push_back({static_cast<uint8_t>(hi >> 8), static_cast<uint8_t>(hi), static_cast<uint8_t>(lo >> 8),
                                   static_cast<uint8_t>(lo)});
            coded.unit_count += 2;
        } else {
            coded.units.push_back({static_cast<uint8_t>(cp >> 8), static_cast<uint8_t>(cp)});
            coded.unit_count += 1;
        }
    }
    return coded;
}

size_t UnitsOf(const CodedText& coded, size_t index) {
    return coded.alphabet == Alphabet::Gsm7 ? coded.units[index].size() : coded.units[index].size() / 2;
}

// 按字符边界分段：转义字符与代理对不拆开；返回每段的 [起, 止) 字符下标
std::vector<std::pair<size_t, size_t>> SplitParts(const CodedText& coded) {
    std::vector<std::pair<size_t, size_t>> parts;
    if (coded.units.empty()) {
        return parts;
    }
    const bool gsm = coded.alphabet == Alphabet::Gsm7;
    const size_t single = gsm ? kGsmSingle : kUcs2Single;
    if (coded.unit_count <= single) {
        parts.emplace_back(0, coded.units.size());
        return parts;
    }
    const size_t capacity = gsm ? kGsmMulti : kUcs2Multi;
    size_t begin = 0;
    size_t used = 0;
    for (size_t i = 0; i < coded.units.size(); ++i) {
        const size_t n = UnitsOf(coded, i);
        if (used + n > capacity) {
            parts.emplace_back(begin, i);
            begin = i;
            used = 0;
        }
        used += n;
    }
    parts.emplace_back(begin, coded.units.size());
    return parts;
}

bool IsHexLine(const std::string& line) {
    if (line.size() < 2 || line.size() % 2 != 0) {
        return false;
    }
    for (char c : line) {
        if (HexValue(c) < 0) {
            return false;
        }
    }
    return true;
}

std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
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
    return lines;
}

std::string Trim(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

}  // namespace

bool DecodePdu(const std::string& hex_in, Deliver& out, std::string* error) {
    out = Deliver{};
    std::vector<uint8_t> b;
    if (!HexToBytes(Trim(hex_in), b)) {
        SetError(error, "bad_hex");
        return false;
    }
    size_t pos = 0;
    const size_t smsc_len = b[pos++];
    if (pos + smsc_len > b.size()) {
        SetError(error, "short_smsc");
        return false;
    }
    if (smsc_len > 1) {
        const uint8_t toa = b[pos];
        out.smsc = DecodeSemiOctets(&b[pos + 1], (smsc_len - 1) * 2);
        if (((toa >> 4) & 0x07) == 1 && !out.smsc.empty()) {
            out.smsc.insert(out.smsc.begin(), '+');
        }
    }
    pos += smsc_len;
    if (pos >= b.size()) {
        SetError(error, "short_tpdu");
        return false;
    }
    const uint8_t first = b[pos++];
    switch (first & 0x03) {
        case 0:
            out.type = PduType::Deliver;
            break;
        case 1:
            out.type = PduType::Submit;
            return true;
        case 2:
            out.type = PduType::StatusReport;
            return true;
        default:
            out.type = PduType::Unknown;
            SetError(error, "unknown_mti");
            return false;
    }
    const bool udhi = (first & 0x40) != 0;
    // 发件方地址：长度为半字节数（字母数字时为已用半字节数）
    if (pos + 2 > b.size()) {
        SetError(error, "short_oa");
        return false;
    }
    const size_t oa_digits = b[pos++];
    const uint8_t oa_toa = b[pos++];
    const size_t oa_bytes = (oa_digits + 1) / 2;
    if (pos + oa_bytes > b.size()) {
        SetError(error, "short_oa");
        return false;
    }
    out.sender_toa = oa_toa;
    const uint8_t ton = (oa_toa >> 4) & 0x07;
    if (ton == 5) {
        // 字母数字发件方：GSM 7 位打包
        out.sender_alnum = true;
        const std::vector<uint8_t> septets = UnpackSeptets(&b[pos], oa_bytes, 0, oa_digits * 4 / 7);
        AppendGsmSeptets(out.sender, septets);
        while (!out.sender.empty() && (out.sender.back() == '@' || out.sender.back() == ' ')) {
            out.sender.pop_back();  // 末尾填充位解出的 @ 去掉
        }
    } else {
        out.sender = DecodeSemiOctets(&b[pos], oa_digits);
        if (ton == 1 && !out.sender.empty()) {
            out.sender.insert(out.sender.begin(), '+');
        }
    }
    pos += oa_bytes;
    if (pos + 2 + 7 + 1 > b.size()) {
        SetError(error, "short_header");
        return false;
    }
    out.pid = b[pos++];
    out.dcs = b[pos++];
    out.timestamp = DecodeScts(&b[pos]);
    pos += 7;
    const size_t udl = b[pos++];
    const uint8_t* ud = b.data() + pos;
    const size_t ud_bytes = b.size() - pos;

    bool compressed = false;
    out.alphabet = AlphabetFromDcs(out.dcs, compressed);
    if (compressed) {
        SetError(error, "compressed");
        return false;
    }
    size_t header_bytes = 0;  // 含 UDHL 本身
    if (udhi) {
        if (ud_bytes < 1 || static_cast<size_t>(ud[0]) + 1 > ud_bytes) {
            SetError(error, "bad_udh");
            return false;
        }
        header_bytes = static_cast<size_t>(ud[0]) + 1;
        ParseUdh(ud + 1, ud[0], out.concat);
    }
    if (out.alphabet == Alphabet::Gsm7) {
        const size_t need = (udl * 7 + 7) / 8;
        if (ud_bytes < need) {
            SetError(error, "short_ud");
            return false;
        }
        const size_t header_septets = (header_bytes * 8 + 6) / 7;
        if (header_septets > udl) {
            SetError(error, "bad_udl");
            return false;
        }
        const std::vector<uint8_t> septets =
            UnpackSeptets(ud, ud_bytes, header_septets * 7, udl - header_septets);
        AppendGsmSeptets(out.text, septets);
        return true;
    }
    if (udl > ud_bytes || header_bytes > udl) {
        SetError(error, "short_ud");
        return false;
    }
    const uint8_t* text = ud + header_bytes;
    const size_t text_bytes = udl - header_bytes;
    if (out.alphabet == Alphabet::Data8) {
        for (size_t i = 0; i < text_bytes; ++i) {
            AppendUtf8(out.text, text[i]);  // 按 Latin-1 显示
        }
        return true;
    }
    for (size_t i = 0; i + 1 < text_bytes; i += 2) {
        uint32_t unit = static_cast<uint32_t>(text[i] << 8 | text[i + 1]);
        if (unit >= 0xD800 && unit <= 0xDBFF && i + 3 < text_bytes) {
            const uint32_t low = static_cast<uint32_t>(text[i + 2] << 8 | text[i + 3]);
            if (low >= 0xDC00 && low <= 0xDFFF) {
                AppendUtf8(out.text, 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
                i += 2;
                continue;
            }
        }
        if (unit >= 0xD800 && unit <= 0xDFFF) {
            unit = 0xFFFD;  // 跨段被拆开的代理对
        }
        AppendUtf8(out.text, unit);
    }
    return true;
}

TextPlan PlanText(const std::string& utf8) {
    const CodedText coded = CodeText(utf8);
    TextPlan plan;
    plan.alphabet = coded.alphabet;
    plan.chars = coded.units.size();
    plan.units = coded.unit_count;
    plan.parts = SplitParts(coded).size();
    const bool gsm = coded.alphabet == Alphabet::Gsm7;
    plan.part_capacity = plan.parts > 1 ? (gsm ? kGsmMulti : kUcs2Multi) : (gsm ? kGsmSingle : kUcs2Single);
    return plan;
}

bool NormalizeNumber(const std::string& number, std::string& out) {
    std::string cleaned;
    for (char c : number) {
        if (c == ' ' || c == '-' || c == '(' || c == ')' || c == '.') {
            continue;
        }
        cleaned.push_back(c);
    }
    if (cleaned.size() > 2 && cleaned[0] == '0' && cleaned[1] == '0') {
        cleaned = "+" + cleaned.substr(2);
    }
    const size_t start = (!cleaned.empty() && cleaned[0] == '+') ? 1 : 0;
    const size_t digits = cleaned.size() - start;
    if (digits == 0 || digits > 20) {
        return false;
    }
    for (size_t i = start; i < cleaned.size(); ++i) {
        const char c = cleaned[i];
        if (!(c >= '0' && c <= '9') && c != '*' && c != '#') {
            return false;
        }
    }
    out = cleaned;
    return true;
}

bool EncodeSubmit(const std::string& number, const std::string& utf8, uint8_t ref, std::vector<SubmitPdu>& out,
                  std::string* error, const SubmitOptions& options) {
    out.clear();
    std::string normalized;
    if (!NormalizeNumber(number, normalized)) {
        SetError(error, "bad_number");
        return false;
    }
    const CodedText coded = CodeText(utf8);
    if (coded.units.empty()) {
        SetError(error, "empty_text");
        return false;
    }
    const auto parts = SplitParts(coded);
    if (parts.size() > kMaxSubmitParts) {
        SetError(error, "too_long");
        return false;
    }
    const bool international = normalized[0] == '+';
    const std::string digits = international ? normalized.substr(1) : normalized;
    std::vector<uint8_t> address;
    address.push_back(static_cast<uint8_t>(digits.size()));
    address.push_back(international ? 0x91 : 0x81);
    for (size_t i = 0; i < digits.size(); i += 2) {
        auto nibble = [](char c) -> uint8_t {
            return c == '*' ? 0x0A : c == '#' ? 0x0B : static_cast<uint8_t>(c - '0');
        };
        const uint8_t low = nibble(digits[i]);
        const uint8_t high = i + 1 < digits.size() ? nibble(digits[i + 1]) : 0x0F;
        address.push_back(static_cast<uint8_t>(high << 4 | low));
    }
    const bool multi = parts.size() > 1;
    const bool gsm = coded.alphabet == Alphabet::Gsm7;
    for (size_t p = 0; p < parts.size(); ++p) {
        std::vector<uint8_t> tpdu;
        uint8_t first = 0x01 | 0x10;  // SMS-SUBMIT，相对有效期
        if (multi) first |= 0x40;
        if (options.status_report) first |= 0x20;
        tpdu.push_back(first);
        tpdu.push_back(0x00);  // 消息引用号由模组填写
        tpdu.insert(tpdu.end(), address.begin(), address.end());
        tpdu.push_back(0x00);  // PID
        tpdu.push_back(gsm ? 0x00 : 0x08);
        tpdu.push_back(options.validity);
        std::vector<uint8_t> header;
        if (multi) {
            header = {0x05, 0x00, 0x03, ref, static_cast<uint8_t>(parts.size()), static_cast<uint8_t>(p + 1)};
        }
        std::vector<uint8_t> ud;
        size_t udl = 0;
        if (gsm) {
            std::vector<uint8_t> septets;
            for (size_t i = parts[p].first; i < parts[p].second; ++i) {
                septets.insert(septets.end(), coded.units[i].begin(), coded.units[i].end());
            }
            const size_t header_septets = (header.size() * 8 + 6) / 7;
            ud = header;
            PackSeptets(ud, header_septets * 7, septets);
            udl = header_septets + septets.size();
        } else {
            ud = header;
            for (size_t i = parts[p].first; i < parts[p].second; ++i) {
                ud.insert(ud.end(), coded.units[i].begin(), coded.units[i].end());
            }
            udl = ud.size();
        }
        tpdu.push_back(static_cast<uint8_t>(udl));
        tpdu.insert(tpdu.end(), ud.begin(), ud.end());
        SubmitPdu pdu;
        pdu.hex = "00";
        for (uint8_t byte : tpdu) {
            AppendHex(pdu.hex, byte);
        }
        pdu.tpdu_length = static_cast<int>(tpdu.size());
        out.push_back(std::move(pdu));
    }
    return true;
}

std::vector<StoredPdu> ParseCmgl(const std::string& response) {
    std::vector<StoredPdu> list;
    const std::vector<std::string> lines = SplitLines(response);
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string line = Trim(lines[i]);
        if (line.compare(0, 6, "+CMGL:") != 0) {
            continue;
        }
        StoredPdu item;
        if (std::sscanf(line.c_str() + 6, " %d , %d", &item.index, &item.stat) != 2) {
            continue;
        }
        if (i + 1 < lines.size()) {
            const std::string pdu = Trim(lines[i + 1]);
            if (IsHexLine(pdu)) {
                item.pdu = pdu;
                ++i;
                list.push_back(std::move(item));
            }
        }
    }
    return list;
}

bool ParseCmgr(const std::string& response, StoredPdu& out) {
    const std::vector<std::string> lines = SplitLines(response);
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string line = Trim(lines[i]);
        if (line.compare(0, 6, "+CMGR:") != 0) {
            continue;
        }
        out = StoredPdu{};
        if (std::sscanf(line.c_str() + 6, " %d", &out.stat) != 1) {
            return false;
        }
        if (i + 1 < lines.size()) {
            const std::string pdu = Trim(lines[i + 1]);
            if (IsHexLine(pdu)) {
                out.pdu = pdu;
                return true;
            }
        }
        return false;
    }
    return false;
}

bool ParseCmti(const std::string& line, std::string& mem, int& index) {
    const size_t pos = line.find("+CMTI:");
    if (pos == std::string::npos) {
        return false;
    }
    const size_t open = line.find('"', pos);
    const size_t close = open == std::string::npos ? std::string::npos : line.find('"', open + 1);
    if (close == std::string::npos) {
        return false;
    }
    mem = line.substr(open + 1, close - open - 1);
    const size_t comma = line.find(',', close);
    if (comma == std::string::npos) {
        return false;
    }
    char* end = nullptr;
    const long value = std::strtol(line.c_str() + comma + 1, &end, 10);
    if (end == line.c_str() + comma + 1 || value < 0 || value > 65535) {
        return false;
    }
    index = static_cast<int>(value);
    return true;
}

bool ParseCmt(const std::string& urc, std::string& pdu) {
    const std::vector<std::string> lines = SplitLines(urc);
    for (size_t i = 0; i + 1 < lines.size(); ++i) {
        if (Trim(lines[i]).compare(0, 5, "+CMT:") == 0) {
            const std::string candidate = Trim(lines[i + 1]);
            if (IsHexLine(candidate)) {
                pdu = candidate;
                return true;
            }
        }
    }
    return false;
}

int ParseCmsError(const std::string& response) {
    for (const char* tag : {"+CMS ERROR:", "+CME ERROR:"}) {
        const size_t pos = response.find(tag);
        if (pos != std::string::npos) {
            return std::atoi(response.c_str() + pos + std::strlen(tag));
        }
    }
    return -1;
}

int ParseCmgsReference(const std::string& response) {
    const size_t pos = response.find("+CMGS:");
    if (pos == std::string::npos) {
        return -1;
    }
    return std::atoi(response.c_str() + pos + 6);
}

uint32_t Fnv1a(const std::string& data) {
    uint32_t hash = 2166136261u;
    for (char c : data) {
        hash ^= static_cast<uint8_t>(std::toupper(static_cast<unsigned char>(c)));
        hash *= 16777619u;
    }
    return hash;
}

size_t Utf8Length(const std::string& text) {
    size_t count = 0;
    for (char c : text) {
        if ((static_cast<uint8_t>(c) & 0xC0) != 0x80) {
            ++count;
        }
    }
    return count;
}

std::string Utf8Prefix(const std::string& text, size_t max_chars) {
    size_t count = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if ((static_cast<uint8_t>(text[i]) & 0xC0) != 0x80) {
            if (count == max_chars) {
                return text.substr(0, i);
            }
            ++count;
        }
    }
    return text;
}

std::string MaskNumber(const std::string& number) {
    size_t digits = 0;
    for (char c : number) {
        if (c >= '0' && c <= '9') {
            ++digits;
        } else if (c != '+' && c != '*' && c != '#' && c != ' ') {
            return number;  // 字母数字发件方不是个人号码
        }
    }
    if (digits < 5) {
        return std::string(number.size(), '*');
    }
    std::string out;
    size_t seen = 0;
    for (char c : number) {
        if (c < '0' || c > '9') {
            out.push_back(c);
            continue;
        }
        ++seen;
        out.push_back(seen <= 2 || seen > digits - 2 ? c : '*');
    }
    return out;
}

// ---- 本机号码 ----

namespace {

bool IsDigitString(const std::string& s, size_t start) {
    if (s.size() <= start) {
        return false;
    }
    for (size_t i = start; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    return true;
}

std::string TrimSpaces(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
    return s.substr(a, b - a);
}

// 按引号外的逗号切分
std::vector<std::string> SplitFields(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    bool quoted = false;
    for (char c : s) {
        if (c == '"') {
            quoted = !quoted;
        } else if (c == ',' && !quoted) {
            out.push_back(TrimSpaces(cur));
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    out.push_back(TrimSpaces(cur));
    return out;
}

std::string Group(const std::string& digits, std::initializer_list<size_t> sizes) {
    std::string out;
    size_t pos = 0;
    for (size_t n : sizes) {
        if (pos >= digits.size()) {
            break;
        }
        if (!out.empty()) {
            out.push_back(' ');
        }
        out += digits.substr(pos, n);
        pos += n;
    }
    if (pos < digits.size()) {
        out.push_back(' ');
        out += digits.substr(pos);
    }
    return out;
}

}  // namespace

bool ParseCnum(const std::string& response, std::string& number) {
    size_t pos = 0;
    while ((pos = response.find("+CNUM:", pos)) != std::string::npos) {
        size_t end = response.find_first_of("\r\n", pos);
        if (end == std::string::npos) {
            end = response.size();
        }
        const std::vector<std::string> fields = SplitFields(response.substr(pos + 6, end - pos - 6));
        pos = end;
        if (fields.size() < 2) {
            continue;
        }
        std::string value = fields[1];
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            value = value.substr(1, value.size() - 2);
        }
        value = TrimSpaces(value);
        if (value.empty()) {
            continue;
        }
        const bool international = fields.size() >= 3 && fields[2] == "145";
        if (value[0] != '+' && international) {
            value = "+" + value;
        }
        const size_t start = value[0] == '+' ? 1 : 0;
        if (!IsDigitString(value, start) || value.size() - start < 3 || value.size() - start > 20) {
            continue;
        }
        number = value;
        return true;
    }
    return false;
}

bool NormalizeOwnNumber(const std::string& input, const std::string& country_code, std::string& out) {
    std::string cleaned;
    for (char c : input) {
        if (c == ' ' || c == '-' || c == '(' || c == ')' || c == '.' || c == '\t') {
            continue;
        }
        cleaned.push_back(c);
    }
    if (cleaned.size() > 2 && cleaned[0] == '0' && cleaned[1] == '0') {
        cleaned = "+" + cleaned.substr(2);
    } else if (cleaned.size() > 1 && cleaned[0] == '0' && !country_code.empty()) {
        cleaned = "+" + country_code + cleaned.substr(1);
    }
    const size_t start = !cleaned.empty() && cleaned[0] == '+' ? 1 : 0;
    if (!IsDigitString(cleaned, start)) {
        return false;
    }
    const size_t digits = cleaned.size() - start;
    if (digits < 6 || digits > 15) {
        return false;
    }
    out = cleaned;
    return true;
}

std::string CountryCodeFromIccid(const std::string& iccid) {
    if (iccid.size() < 6 || iccid.compare(0, 2, "89") != 0) {
        return {};
    }
    if (iccid.compare(2, 3, "852") == 0) {
        return "852";
    }
    if (iccid.compare(2, 2, "44") == 0) {
        return "44";
    }
    if (iccid.compare(2, 2, "86") == 0) {
        return "86";
    }
    if (iccid.compare(2, 2, "01") == 0) {
        return "1";
    }
    return {};
}

std::string FormatPhoneDisplay(const std::string& number) {
    if (number.size() < 2 || number[0] != '+' || !IsDigitString(number, 1)) {
        return number;
    }
    const std::string digits = number.substr(1);
    if (digits.compare(0, 2, "44") == 0 && digits.size() > 2) {
        return "+44 " + Group(digits.substr(2), {4, 3, 3});
    }
    if (digits.compare(0, 2, "86") == 0 && digits.size() > 2) {
        return "+86 " + Group(digits.substr(2), {3, 4, 4});
    }
    if (digits.compare(0, 3, "852") == 0 && digits.size() > 3) {
        return "+852 " + Group(digits.substr(3), {4, 4});
    }
    if (digits[0] == '1' && digits.size() == 11) {
        return "+1 " + Group(digits.substr(1), {3, 3, 4});
    }
    return number;
}

}  // namespace sms
