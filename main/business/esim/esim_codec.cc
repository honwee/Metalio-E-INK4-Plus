#include "business/esim/esim_codec.h"

#include <cstdio>
#include <cstring>

namespace esim {

// ---------- BER-TLV ----------

bool TlvRead(const uint8_t* data, size_t size, size_t& pos, Tlv& out) {
    size_t p = pos;
    if (data == nullptr || p >= size) {
        return false;
    }
    const uint8_t first = data[p++];
    uint32_t tag = first;
    if ((first & 0x1F) == 0x1F) {
        // 多字节标签：后续字节 bit8 为 1 表示还有下一字节；本实现最多 3 字节
        int extra = 0;
        while (true) {
            if (p >= size || ++extra > 2) {
                return false;
            }
            const uint8_t b = data[p++];
            tag = (tag << 8) | b;
            if ((b & 0x80) == 0) {
                break;
            }
        }
    }
    if (p >= size) {
        return false;
    }
    size_t length = data[p++];
    if (length & 0x80) {
        const size_t count = length & 0x7F;
        if (count == 0 || count > 3 || p + count > size) {
            return false;  // 不定长或过长
        }
        length = 0;
        for (size_t i = 0; i < count; ++i) {
            length = (length << 8) | data[p++];
        }
    }
    if (length > size - p) {
        return false;
    }
    out.tag = tag;
    out.constructed = (first & 0x20) != 0;
    out.value = data + p;
    out.length = length;
    pos = p + length;
    return true;
}

bool TlvFind(const uint8_t* data, size_t size, uint32_t tag, Tlv& out) {
    size_t pos = 0;
    Tlv item;
    while (pos < size) {
        if (!TlvRead(data, size, pos, item)) {
            return false;
        }
        if (item.tag == tag) {
            out = item;
            return true;
        }
    }
    return false;
}

bool TlvSplit(const uint8_t* data, size_t size, std::vector<Tlv>& out) {
    out.clear();
    size_t pos = 0;
    Tlv item;
    while (pos < size) {
        if (!TlvRead(data, size, pos, item)) {
            return false;
        }
        out.push_back(item);
    }
    return true;
}

void TlvAppendTag(Bytes& out, uint32_t tag) {
    if (tag > 0xFFFF) {
        out.push_back(static_cast<uint8_t>(tag >> 16));
    }
    if (tag > 0xFF) {
        out.push_back(static_cast<uint8_t>(tag >> 8));
    }
    out.push_back(static_cast<uint8_t>(tag));
}

void TlvAppendLength(Bytes& out, size_t length) {
    if (length < 0x80) {
        out.push_back(static_cast<uint8_t>(length));
    } else if (length <= 0xFF) {
        out.push_back(0x81);
        out.push_back(static_cast<uint8_t>(length));
    } else if (length <= 0xFFFF) {
        out.push_back(0x82);
        out.push_back(static_cast<uint8_t>(length >> 8));
        out.push_back(static_cast<uint8_t>(length));
    } else {
        out.push_back(0x83);
        out.push_back(static_cast<uint8_t>(length >> 16));
        out.push_back(static_cast<uint8_t>(length >> 8));
        out.push_back(static_cast<uint8_t>(length));
    }
}

void TlvAppend(Bytes& out, uint32_t tag, const uint8_t* value, size_t length) {
    TlvAppendTag(out, tag);
    TlvAppendLength(out, length);
    if (length > 0) {
        out.insert(out.end(), value, value + length);
    }
}

Bytes TlvWrap(uint32_t tag, const Bytes& value) {
    Bytes out;
    out.reserve(value.size() + 6);
    TlvAppend(out, tag, value);
    return out;
}

// ---------- 小工具 ----------

std::string HexEncode(const uint8_t* data, size_t size) {
    static const char kDigits[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        out.push_back(kDigits[data[i] >> 4]);
        out.push_back(kDigits[data[i] & 0x0F]);
    }
    return out;
}

static int HexValue(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

bool HexDecode(const std::string& hex, Bytes& out) {
    if (hex.size() % 2 != 0) {
        return false;
    }
    Bytes result;
    result.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = HexValue(hex[i]);
        const int lo = HexValue(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        result.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    out.swap(result);
    return true;
}

std::string IccidFromBcd(const uint8_t* data, size_t size) {
    std::string out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        const uint8_t lo = data[i] & 0x0F;
        const uint8_t hi = data[i] >> 4;
        if (lo > 9) {
            break;
        }
        out.push_back(static_cast<char>('0' + lo));
        if (hi > 9) {
            break;
        }
        out.push_back(static_cast<char>('0' + hi));
    }
    return out;
}

bool IccidToBcd(const std::string& digits, Bytes& out) {
    if (digits.size() < 18 || digits.size() > 20) {
        return false;
    }
    Bytes result(10, 0xFF);
    for (size_t i = 0; i < digits.size(); ++i) {
        if (digits[i] < '0' || digits[i] > '9') {
            return false;
        }
        const uint8_t v = static_cast<uint8_t>(digits[i] - '0');
        uint8_t& b = result[i / 2];
        b = (i % 2 == 0) ? static_cast<uint8_t>((b & 0xF0) | v) : static_cast<uint8_t>((b & 0x0F) | (v << 4));
    }
    out.swap(result);
    return true;
}

std::string MaskMiddle(const std::string& text, size_t head, size_t tail) {
    if (text.size() <= head + tail) {
        return text;
    }
    return text.substr(0, head) + "\xE2\x80\xA6" + text.substr(text.size() - tail);
}

std::string LastChars(const std::string& text, size_t n) {
    return text.size() <= n ? text : text.substr(text.size() - n);
}

bool Utf8Valid(const std::string& text) {
    const auto* s = reinterpret_cast<const unsigned char*>(text.data());
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = s[i];
        size_t len;
        uint32_t cp;
        if (c < 0x80) {
            ++i;
            continue;
        } else if ((c & 0xE0) == 0xC0) {
            len = 2;
            cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + len > n) {
            return false;
        }
        for (size_t k = 1; k < len; ++k) {
            if ((s[i + k] & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (s[i + k] & 0x3F);
        }
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) || cp > 0x10FFFF ||
            (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        i += len;
    }
    return true;
}

// 卡上的字符串可能不规范：非法 UTF-8 的高位字节换成「?」，控制字符去掉，避免界面乱码
static std::string CleanText(const uint8_t* data, size_t size) {
    std::string raw(reinterpret_cast<const char*>(data), size);
    if (!Utf8Valid(raw)) {
        for (char& c : raw) {
            if (static_cast<unsigned char>(c) >= 0x80) {
                c = '?';
            }
        }
    }
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7F) {
            out.push_back(c);
        }
    }
    return out;
}

static std::string VersionText(const Tlv& t) {
    if (t.length != 3) {
        return {};
    }
    char text[16];
    std::snprintf(text, sizeof(text), "%u.%u.%u", t.value[0], t.value[1], t.value[2]);
    return text;
}

static uint32_t UnsignedValue(const Tlv& t) {
    uint32_t v = 0;
    const size_t n = t.length > 4 ? 4 : t.length;
    for (size_t i = t.length - n; i < t.length; ++i) {
        v = (v << 8) | t.value[i];
    }
    return v;
}

static int SmallInt(const Tlv& t) {
    if (t.length == 0 || t.length > 2) {
        return -1;
    }
    int v = static_cast<int8_t>(t.value[0]);  // INTEGER 为有符号
    if (t.length == 2) {
        v = (v << 8) | t.value[1];
    }
    return v;
}

// ---------- ES10 请求 ----------

Bytes Es10GetEidRequest() {
    const uint8_t tag_list[] = {0x5A};
    Bytes inner;
    TlvAppend(inner, 0x5C, tag_list, sizeof(tag_list));
    return TlvWrap(0xBF3E, inner);
}

Bytes Es10GetEuiccInfo1Request() {
    return TlvWrap(0xBF20, {});
}

Bytes Es10GetEuiccInfo2Request() {
    return TlvWrap(0xBF22, {});
}

Bytes Es10GetProfilesInfoRequest() {
    // 只取界面需要的字段，不要图标（94）以免响应过大
    const uint8_t tag_list[] = {0x5A, 0x4F, 0x9F, 0x70, 0x90, 0x91, 0x92, 0x95};
    Bytes inner;
    TlvAppend(inner, 0x5C, tag_list, sizeof(tag_list));
    return TlvWrap(0xBF2D, inner);
}

Bytes Es10ListNotificationRequest() {
    return TlvWrap(0xBF28, {});
}

bool Es10EnableProfileRequest(const Bytes& iccid_bcd, bool refresh, Bytes& out) {
    if (iccid_bcd.size() != 10) {
        return false;
    }
    Bytes id;
    TlvAppend(id, 0x5A, iccid_bcd);
    Bytes inner;
    TlvAppend(inner, 0xA0, id);  // profileIdentifier CHOICE，用 iccid
    const uint8_t flag = refresh ? 0xFF : 0x00;
    TlvAppend(inner, 0x81, &flag, 1);
    out = TlvWrap(0xBF31, inner);
    return true;
}

bool Es10SetNicknameRequest(const Bytes& iccid_bcd, const std::string& nickname, Bytes& out) {
    if (iccid_bcd.size() != 10 || nickname.size() > kNicknameMaxBytes || !Utf8Valid(nickname)) {
        return false;
    }
    Bytes inner;
    TlvAppend(inner, 0x5A, iccid_bcd);
    TlvAppend(inner, 0x90, reinterpret_cast<const uint8_t*>(nickname.data()), nickname.size());
    out = TlvWrap(0xBF29, inner);
    return true;
}

// ---------- ES10 响应 ----------

// 响应须恰好是一个指定标签的 TLV（末尾不允许多余数据）
static bool Outer(const Bytes& response, uint32_t tag, Tlv& out) {
    size_t pos = 0;
    return TlvRead(response.data(), response.size(), pos, out) && out.tag == tag && pos == response.size();
}

bool Es10ParseEid(const Bytes& response, std::string& eid) {
    Tlv outer, item;
    if (!Outer(response, 0xBF3E, outer) || !TlvFind(outer.value, outer.length, 0x5A, item) || item.length != 16) {
        return false;
    }
    eid = HexEncode(item.value, item.length);
    return true;
}

bool Es10ParseEuiccInfo1(const Bytes& response, EuiccInfo& info) {
    Tlv outer, item;
    if (!Outer(response, 0xBF20, outer)) {
        return false;
    }
    if (TlvFind(outer.value, outer.length, 0x82, item)) {
        info.svn = VersionText(item);
    }
    return true;
}

bool Es10ParseEuiccInfo2(const Bytes& response, EuiccInfo& info) {
    Tlv outer;
    std::vector<Tlv> items;
    if (!Outer(response, 0xBF22, outer) || !TlvSplit(outer.value, outer.length, items)) {
        return false;
    }
    for (const auto& t : items) {
        switch (t.tag) {
            case 0x81:
                info.profile_version = VersionText(t);
                break;
            case 0x82:
                info.svn = VersionText(t);
                break;
            case 0x83:
                info.firmware = VersionText(t);
                break;
            case 0x84: {
                // extCardResource：ETSI TS 102 226 的 81 已装应用数、82 剩余非易失、83 剩余易失
                std::vector<Tlv> res;
                if (TlvSplit(t.value, t.length, res)) {
                    info.has_resource = true;
                    for (const auto& r : res) {
                        if (r.tag == 0x81) {
                            info.installed_apps = UnsignedValue(r);
                        } else if (r.tag == 0x82) {
                            info.free_nvm = UnsignedValue(r);
                        } else if (r.tag == 0x83) {
                            info.free_vm = UnsignedValue(r);
                        }
                    }
                }
                break;
            }
            case 0x0C:
                info.sas_accreditation = CleanText(t.value, t.length);
                break;
            default:
                break;
        }
    }
    return true;
}

static bool ParseProfile(const Tlv& e3, ProfileInfo& p) {
    std::vector<Tlv> items;
    if (!TlvSplit(e3.value, e3.length, items)) {
        return false;
    }
    for (const auto& t : items) {
        switch (t.tag) {
            case 0x5A:
                p.iccid_bcd.assign(t.value, t.value + t.length);
                p.iccid = IccidFromBcd(t.value, t.length);
                break;
            case 0x4F:
                p.isdp_aid.assign(t.value, t.value + t.length);
                break;
            case 0x9F70: {
                const int v = SmallInt(t);
                p.state = v == 0 ? ProfileState::Disabled : v == 1 ? ProfileState::Enabled : ProfileState::Unknown;
                break;
            }
            case 0x90:
                p.nickname = CleanText(t.value, t.length);
                break;
            case 0x91:
                p.provider = CleanText(t.value, t.length);
                break;
            case 0x92:
                p.name = CleanText(t.value, t.length);
                break;
            case 0x95: {
                const int v = SmallInt(t);
                p.profile_class = v >= 0 && v <= 2 ? static_cast<ProfileClass>(v) : ProfileClass::Unknown;
                break;
            }
            default:
                break;
        }
    }
    return true;
}

int Es10ParseProfilesInfo(const Bytes& response, std::vector<ProfileInfo>& profiles) {
    profiles.clear();
    Tlv outer, item;
    if (!Outer(response, 0xBF2D, outer)) {
        return -1;
    }
    if (TlvFind(outer.value, outer.length, 0x81, item)) {
        const int code = SmallInt(item);
        return code > 0 ? code : 127;
    }
    if (!TlvFind(outer.value, outer.length, 0xA0, item)) {
        return outer.length == 0 ? 0 : -1;
    }
    std::vector<Tlv> list;
    if (!TlvSplit(item.value, item.length, list)) {
        return -1;
    }
    for (const auto& e3 : list) {
        if (e3.tag != 0xE3) {
            continue;
        }
        ProfileInfo p;
        if (!ParseProfile(e3, p)) {
            return -1;
        }
        profiles.push_back(std::move(p));
    }
    return 0;
}

int Es10ParseListNotification(const Bytes& response, std::vector<NotificationMeta>& list) {
    list.clear();
    Tlv outer, item;
    if (!Outer(response, 0xBF28, outer)) {
        return -1;
    }
    if (TlvFind(outer.value, outer.length, 0x81, item)) {
        const int code = SmallInt(item);
        return code > 0 ? code : 127;
    }
    if (!TlvFind(outer.value, outer.length, 0xA0, item)) {
        return outer.length == 0 ? 0 : -1;
    }
    std::vector<Tlv> entries;
    if (!TlvSplit(item.value, item.length, entries)) {
        return -1;
    }
    for (const auto& e : entries) {
        if (e.tag != 0xBF2F) {
            continue;
        }
        NotificationMeta m;
        std::vector<Tlv> fields;
        if (!TlvSplit(e.value, e.length, fields)) {
            return -1;
        }
        for (const auto& f : fields) {
            if (f.tag == 0x80) {
                m.seq = UnsignedValue(f);
            } else if (f.tag == 0x81 && f.length >= 2) {
                // BIT STRING：首字节为未用位数，其后第一个置位的位序即操作类型
                for (uint8_t bit = 0; bit < 8; ++bit) {
                    if (f.value[1] & (0x80 >> bit)) {
                        m.operation = bit;
                        break;
                    }
                }
            } else if (f.tag == 0x5A) {
                m.has_iccid = true;
            }
        }
        list.push_back(m);
    }
    return 0;
}

int Es10ParseResultCode(const Bytes& response, uint32_t expected_tag) {
    Tlv outer, item;
    if (!Outer(response, expected_tag, outer) || !TlvFind(outer.value, outer.length, 0x80, item)) {
        return -1;
    }
    const int code = SmallInt(item);
    return code < 0 ? -1 : code;
}

const char* Es10EnableResultName(int code) {
    switch (code) {
        case 0:
            return "ok";
        case 1:
            return "iccid_or_aid_not_found";
        case 2:
            return "profile_not_in_disabled_state";
        case 3:
            return "disallowed_by_policy";
        case 4:
            return "wrong_profile_reenabling";
        case 5:
            return "cat_busy";
        case 127:
            return "undefined_error";
        default:
            return "unknown";
    }
}

}  // namespace esim
