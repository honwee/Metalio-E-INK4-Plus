#pragma once

#include <cstdint>
#include <esp_netif.h>

// 个人热点网卡旁路：接管热点 lwIP 网卡的收（netif->input）与发（netif->linkoutput），
// 统计电脑侧收发字节，并对经过的 TCP SYN / SYN-ACK 钳制 MSS（见 hotspot_mss.h）。
// 热点每次启动 esp-netif 都会重新 netif_add，收发函数会被复位，所以启动后及定时检查时都要调用安装。

/** @brief 在 lwIP 线程里给热点网卡装上旁路；已装好时什么也不做。网卡未启动返回 false。 */
bool HotspotNetifInstall(esp_netif_t* ap_netif);

/** @brief 旁路是否已在当前网卡实例上生效（只读指针比较，可在任意任务调用）。 */
bool HotspotNetifInstalled(esp_netif_t* ap_netif);

/** @brief 设置 MSS 上限，0 表示不钳制。 */
void HotspotNetifSetMssClamp(uint16_t mss);

/** @brief 清零本次热点的流量计数。 */
void HotspotNetifResetCounters();

/**
 * @brief 读取本次热点的流量（含以太网帧头，近似值）
 * @param uplink 电脑发往热点的字节（上行）
 * @param downlink 热点发给电脑的字节（下行）
 */
void HotspotNetifCounters(uint64_t& uplink, uint64_t& downlink);
