#pragma once

#include <cstddef>
#include <cstdint>

// 个人热点的 TCP MSS 钳制：lwIP 的 NAPT 不改 MSS，上行（4G）MTU 小于电脑的 1500 时，
// 电脑按 1460 发的整段会在设备上分片或因 DF 被丢弃。热点网卡收发的 SYN / SYN-ACK 经过这里，
// 把 MSS 选项压到上限并按 RFC 1624 增量修正 TCP 校验和。纯函数，不依赖 ESP-IDF，主机可单测。

namespace hotspot {

/**
 * @brief 检查一帧以太网报文，是 IPv4 TCP SYN 且 MSS 选项大于上限时就地改小
 * @param frame 以太网帧起始（目的 MAC 开始），须可写
 * @param length 本段连续可访问的字节数（链式 pbuf 只传首段，头部不全时不处理）
 * @param max_mss MSS 上限，0 表示不钳制
 * @return 实际改写了 MSS 时返回 true
 */
bool ClampTcpMss(uint8_t* frame, size_t length, uint16_t max_mss);

}  // namespace hotspot
