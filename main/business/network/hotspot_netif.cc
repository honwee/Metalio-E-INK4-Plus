#include "hotspot_netif.h"

#include <atomic>
#include <esp_netif_net_stack.h>
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include "hotspot_mss.h"

// 原收发函数：先写原函数再替换网卡指针，Wi-Fi 任务读到新指针时原函数一定已就绪
static std::atomic<netif_input_fn> s_original_input{nullptr};
static std::atomic<netif_linkoutput_fn> s_original_output{nullptr};
static std::atomic<uint16_t> s_mss_clamp{0};
static std::atomic<uint64_t> s_uplink{0};
static std::atomic<uint64_t> s_downlink{0};

static void ClampFirstSegment(struct pbuf* p) {
    const uint16_t mss = s_mss_clamp.load(std::memory_order_relaxed);
    if (mss != 0 && p != nullptr && p->payload != nullptr) {
        hotspot::ClampTcpMss(static_cast<uint8_t*>(p->payload), p->len, mss);
    }
}

// Wi-Fi 驱动任务调用：电脑发来的整帧（以太网帧），之后交给原函数（tcpip_input）排队
static err_t HotspotInput(struct pbuf* p, struct netif* inp) {
    if (p != nullptr) {
        s_uplink.fetch_add(p->tot_len, std::memory_order_relaxed);
        ClampFirstSegment(p);
    }
    const auto original = s_original_input.load(std::memory_order_acquire);
    if (original == nullptr) {
        return ERR_IF;  // 调用方会释放 pbuf
    }
    return original(p, inp);
}

// lwIP 线程调用：发往电脑的整帧
static err_t HotspotLinkOutput(struct netif* netif, struct pbuf* p) {
    if (p != nullptr) {
        s_downlink.fetch_add(p->tot_len, std::memory_order_relaxed);
        ClampFirstSegment(p);
    }
    const auto original = s_original_output.load(std::memory_order_acquire);
    return original != nullptr ? original(netif, p) : ERR_IF;
}

static esp_err_t InstallInLwip(void* ctx) {
    auto* lwip = static_cast<struct netif*>(ctx);
    if (!netif_is_up(lwip)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (lwip->input != HotspotInput && lwip->input != nullptr) {
        s_original_input.store(lwip->input, std::memory_order_release);
        lwip->input = HotspotInput;
    }
    if (lwip->linkoutput != HotspotLinkOutput && lwip->linkoutput != nullptr) {
        s_original_output.store(lwip->linkoutput, std::memory_order_release);
        lwip->linkoutput = HotspotLinkOutput;
    }
    return ESP_OK;
}

bool HotspotNetifInstall(esp_netif_t* ap_netif) {
    auto* lwip = ap_netif ? static_cast<struct netif*>(esp_netif_get_netif_impl(ap_netif)) : nullptr;
    if (lwip == nullptr) {
        return false;
    }
    return esp_netif_tcpip_exec(InstallInLwip, lwip) == ESP_OK;
}

bool HotspotNetifInstalled(esp_netif_t* ap_netif) {
    auto* lwip = ap_netif ? static_cast<struct netif*>(esp_netif_get_netif_impl(ap_netif)) : nullptr;
    return lwip != nullptr && lwip->input == HotspotInput && lwip->linkoutput == HotspotLinkOutput;
}

void HotspotNetifSetMssClamp(uint16_t mss) {
    s_mss_clamp.store(mss, std::memory_order_relaxed);
}

void HotspotNetifResetCounters() {
    s_uplink.store(0, std::memory_order_relaxed);
    s_downlink.store(0, std::memory_order_relaxed);
}

void HotspotNetifCounters(uint64_t& uplink, uint64_t& downlink) {
    uplink = s_uplink.load(std::memory_order_relaxed);
    downlink = s_downlink.load(std::memory_order_relaxed);
}
