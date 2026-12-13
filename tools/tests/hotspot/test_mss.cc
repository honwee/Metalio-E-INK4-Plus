// 个人热点 MSS 钳制单测：构造以太网 + IPv4 + TCP 报文，钳制后整包重算校验和应与增量修正一致。
#include <cstdio>
#include <cstring>
#include <vector>
#include "business/network/hotspot_mss.h"

static int s_failed = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); \
            ++s_failed;                                                \
        }                                                              \
    } while (0)

static uint32_t Sum16(const uint8_t* p, size_t n, uint32_t sum = 0) {
    for (size_t i = 0; i + 1 < n; i += 2) {
        sum += static_cast<uint32_t>((p[i] << 8) | p[i + 1]);
    }
    if (n & 1) {
        sum += static_cast<uint32_t>(p[n - 1] << 8);
    }
    return sum;
}

static uint16_t Fold(uint32_t sum) {
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum);
}

// 按伪首部整包计算 TCP 校验和（校验和字段按零计）
static uint16_t TcpChecksum(const uint8_t* ip, size_t ip_header, size_t tcp_len) {
    std::vector<uint8_t> seg(ip + ip_header, ip + ip_header + tcp_len);
    seg[16] = seg[17] = 0;
    uint32_t sum = Sum16(ip + 12, 8);
    sum += 6;
    sum += static_cast<uint32_t>(tcp_len);
    return Fold(Sum16(seg.data(), seg.size(), sum));
}

static void StoreChecksum(std::vector<uint8_t>& f, size_t tcp_len) {
    uint8_t* ip = f.data() + 14;
    const uint16_t c = TcpChecksum(ip, 20, tcp_len);
    ip[36] = static_cast<uint8_t>(c >> 8);
    ip[37] = static_cast<uint8_t>(c);
}

static std::vector<uint8_t> BuildSegment(uint8_t flags, const std::vector<uint8_t>& options, size_t payload = 0) {
    const size_t tcp_header = 20 + options.size();
    const size_t total = 20 + tcp_header + payload;
    std::vector<uint8_t> f(14 + total, 0);
    f[12] = 0x08;
    f[13] = 0x00;
    uint8_t* ip = f.data() + 14;
    ip[0] = 0x45;
    ip[2] = static_cast<uint8_t>(total >> 8);
    ip[3] = static_cast<uint8_t>(total);
    ip[6] = 0x40;  // DF
    ip[8] = 64;
    ip[9] = 6;
    const uint8_t src[] = {192, 168, 43, 2};
    const uint8_t dst[] = {110, 242, 68, 66};
    std::memcpy(ip + 12, src, 4);
    std::memcpy(ip + 16, dst, 4);
    uint8_t* tcp = ip + 20;
    const uint8_t ports_seq[] = {0xC3, 0x50, 0x01, 0xBB, 0x12, 0x34, 0x56, 0x78};
    std::memcpy(tcp, ports_seq, sizeof(ports_seq));
    tcp[12] = static_cast<uint8_t>((tcp_header / 4) << 4);
    tcp[13] = flags;
    tcp[14] = 0xFF;
    tcp[15] = 0xFF;
    std::memcpy(tcp + 20, options.data(), options.size());
    for (size_t i = 0; i < payload; ++i) {
        tcp[tcp_header + i] = static_cast<uint8_t>(i * 7 + 1);
    }
    StoreChecksum(f, tcp_header + payload);
    return f;
}

static uint16_t Mss(const std::vector<uint8_t>& f, size_t option_at) {
    const uint8_t* p = f.data() + 14 + 20 + 20 + option_at + 2;
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

static bool ChecksumValid(const std::vector<uint8_t>& f) {
    const uint8_t* ip = f.data() + 14;
    const size_t total = static_cast<size_t>((ip[2] << 8) | ip[3]);
    const uint16_t stored = static_cast<uint16_t>((ip[36] << 8) | ip[37]);
    return stored == TcpChecksum(ip, 20, total - 20);
}

int main() {
    // macOS 典型 SYN：MSS 1460, NOP, WS, NOP, NOP, TS, SACK_PERM, EOL
    const std::vector<uint8_t> mac_opts = {2, 4, 0x05, 0xB4, 1, 3, 3, 6, 1, 1, 8, 10,
                                           0, 0, 0, 1, 0, 0, 0, 0, 4, 2, 0, 0};
    {
        auto f = BuildSegment(0x02, mac_opts);
        CHECK(ChecksumValid(f));
        CHECK(hotspot::ClampTcpMss(f.data(), f.size(), 1400));
        CHECK(Mss(f, 0) == 1400);
        CHECK(ChecksumValid(f));
    }
    {  // SYN-ACK，MSS 在两个 NOP 之后（选项偏移 2，仍在 16 位边界），带少量数据
        const std::vector<uint8_t> opts = {1, 1, 2, 4, 0x05, 0xAC, 4, 2};
        auto f = BuildSegment(0x12, opts, 3);
        CHECK(hotspot::ClampTcpMss(f.data(), f.size(), 1360));
        CHECK(Mss(f, 2) == 1360);
        CHECK(ChecksumValid(f));
    }
    {  // MSS 已经不大于上限：不改
        auto f = BuildSegment(0x02, mac_opts);
        const auto before = f;
        CHECK(!hotspot::ClampTcpMss(f.data(), f.size(), 1460));
        CHECK(f == before);
    }
    {  // 非 SYN：不改
        auto f = BuildSegment(0x10, mac_opts);
        const auto before = f;
        CHECK(!hotspot::ClampTcpMss(f.data(), f.size(), 1400));
        CHECK(f == before);
    }
    {  // 头部不全（链式 pbuf 首段过短）：不改
        auto f = BuildSegment(0x02, mac_opts);
        CHECK(!hotspot::ClampTcpMss(f.data(), 40, 1400));
        CHECK(!hotspot::ClampTcpMss(f.data(), 14 + 20 + 30, 1400));
    }
    {  // 选项长度非法：原样放行
        const std::vector<uint8_t> opts = {3, 0, 0, 0};
        auto f = BuildSegment(0x02, opts);
        const auto before = f;
        CHECK(!hotspot::ClampTcpMss(f.data(), f.size(), 1400));
        CHECK(f == before);
    }
    {  // 非 IPv4
        auto f = BuildSegment(0x02, mac_opts);
        f[12] = 0x86;
        f[13] = 0xDD;
        CHECK(!hotspot::ClampTcpMss(f.data(), f.size(), 1400));
    }
    {  // 上限为 0 表示关闭
        auto f = BuildSegment(0x02, mac_opts);
        CHECK(!hotspot::ClampTcpMss(f.data(), f.size(), 0));
    }
    {  // 遍历大量原始校验和与上限组合，增量修正都应与整包重算一致
        for (int port = 0; port < 8192; ++port) {
            auto f = BuildSegment(0x02, mac_opts);
            f[14 + 20] = static_cast<uint8_t>(port >> 8);
            f[14 + 21] = static_cast<uint8_t>(port);
            StoreChecksum(f, 20 + mac_opts.size());
            const auto limit = static_cast<uint16_t>(536 + port % 900);
            if (!hotspot::ClampTcpMss(f.data(), f.size(), limit) || Mss(f, 0) != limit || !ChecksumValid(f)) {
                std::printf("port=%d limit=%u\n", port, limit);
                CHECK(false);
                break;
            }
        }
    }
    if (s_failed) {
        std::printf("hotspot mss: %d check(s) failed\n", s_failed);
        return 1;
    }
    std::printf("hotspot mss: all tests passed\n");
    return 0;
}
