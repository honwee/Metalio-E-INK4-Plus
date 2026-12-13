#pragma once
// 把 Nt26Board 的 AT 收集接口适配成 uicc::AtPort（设备专用）。eSIM 与 VoWiFi 远程 SIM 执行器共用。
// 调用方负责持有 NetworkModemSession；本类不打日志（命令与应答可能含 APDU 或标识）。

#include <esp_err.h>
#include "business/uicc/uicc_apdu.h"

class Nt26Board;

namespace uicc {

/** @brief 当前活动的蜂窝板（Wi-Fi 模式或无蜂窝硬件时为空） */
Nt26Board* CurrentCellularBoard();

class ModemAtPort : public AtPort {
public:
    explicit ModemAtPort(Nt26Board& board) : board_(board) {}

    /** @brief 中间行（+CCHO/+CGLA）随应答一起收集；ERROR/+CME ERROR/超时返回 false */
    bool Exec(const std::string& command, std::string& response, uint32_t timeout_ms) override;

    /** @brief 曾遇到模组未实例化或已停止（ESP_ERR_INVALID_STATE） */
    bool modem_gone() const { return modem_gone_; }
    esp_err_t last_error() const { return last_; }

private:
    Nt26Board& board_;
    esp_err_t last_ = ESP_OK;
    bool modem_gone_ = false;
};

}  // namespace uicc
