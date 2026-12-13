#include "hotspot_mss.h"

namespace hotspot {

static constexpr size_t kEthHeader = 14;
static constexpr uint16_t kEthTypeIpv4 = 0x0800;
static constexpr uint8_t kProtoTcp = 6;
static constexpr uint8_t kTcpFlagSyn = 0x02;
static constexpr uint8_t kOptEnd = 0;
static constexpr uint8_t kOptNop = 1;
static constexpr uint8_t kOptMss = 2;

static uint16_t ReadBe16(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

static void WriteBe16(uint8_t* p, uint16_t value) {
    p[0] = static_cast<uint8_t>(value >> 8);
    p[1] = static_cast<uint8_t>(value);
}

// RFC 1624 式 3：HC' = ~(~HC + ~m + m')，反码加法
static uint16_t AdjustChecksum(uint16_t checksum, uint16_t old_word, uint16_t new_word) {
    uint32_t sum = static_cast<uint16_t>(~checksum) + static_cast<uint16_t>(~old_word) + static_cast<uint32_t>(new_word);
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum);
}

bool ClampTcpMss(uint8_t* frame, size_t length, uint16_t max_mss) {
    if (frame == nullptr || max_mss == 0 || length < kEthHeader + 20 + 20) {
        return false;
    }
    if (ReadBe16(frame + 12) != kEthTypeIpv4) {
        return false;  // 不处理 VLAN 等其他类型
    }
    uint8_t* ip = frame + kEthHeader;
    if ((ip[0] >> 4) != 4 || ip[9] != kProtoTcp) {
        return false;
    }
    const size_t ip_header = static_cast<size_t>(ip[0] & 0x0F) * 4;
    // 分片（非首片或有后续分片）不处理：SYN 不会被分片，避免误读
    if (ip_header < 20 || (ReadBe16(ip + 6) & 0x3FFF) != 0) {
        return false;
    }
    const size_t ip_total = ReadBe16(ip + 2);
    if (kEthHeader + ip_header + 20 > length || ip_total < ip_header + 20) {
        return false;
    }
    uint8_t* tcp = ip + ip_header;
    if ((tcp[13] & kTcpFlagSyn) == 0) {
        return false;
    }
    const size_t tcp_header = static_cast<size_t>(tcp[12] >> 4) * 4;
    if (tcp_header < 20 || kEthHeader + ip_header + tcp_header > length || ip_header + tcp_header > ip_total) {
        return false;
    }
    size_t offset = 20;
    while (offset < tcp_header) {
        const uint8_t kind = tcp[offset];
        if (kind == kOptEnd) {
            break;
        }
        if (kind == kOptNop) {
            ++offset;
            continue;
        }
        if (offset + 1 >= tcp_header) {
            break;
        }
        const uint8_t option_length = tcp[offset + 1];
        if (option_length < 2 || offset + option_length > tcp_header) {
            break;  // 选项格式错误，原样放行
        }
        if (kind == kOptMss && option_length == 4) {
            const size_t value_at = offset + 2;
            if (value_at % 2 != 0) {
                return false;  // MSS 不在 16 位边界上（实际不会出现），不做增量修正
            }
            const uint16_t mss = ReadBe16(tcp + value_at);
            if (mss <= max_mss) {
                return false;
            }
            WriteBe16(tcp + value_at, max_mss);
            WriteBe16(tcp + 16, AdjustChecksum(ReadBe16(tcp + 16), mss, max_mss));
            return true;
        }
        offset += option_length;
    }
    return false;
}

}  // namespace hotspot
