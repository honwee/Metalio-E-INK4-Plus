#pragma once
// 经模组 AT 命令（AT+CCHO / AT+CGLA / AT+CCHC）访问 UICC 逻辑通道的 APDU 通道（ES10 用：自动续取 61xx、按 6Cxx 重发）。
// 纯 C++：AT 发送由 AtPort 注入（设备上接 uicc::ModemAtPort，单测接模拟卡）。
// 只关闭自己打开的逻辑通道；日志由调用方负责，本层不输出 APDU 内容。

#include <cstdint>
#include <string>
#include "business/esim/esim_codec.h"
#include "business/uicc/uicc_apdu.h"

namespace esim {

// AT 层与解析函数在 business/uicc/uicc_apdu.h（与 VoWiFi 远程 SIM 执行器共用）
using uicc::AtPort;
using uicc::ClaWithChannel;
using uicc::ParseCcho;
using uicc::ParseCgla;
using uicc::ParseCmeError;

enum class ApduError : uint8_t {
    None,
    AtFailed,       // AT 命令失败（ERROR / +CME ERROR / 超时）
    BadResponse,    // 应答格式无法解析
    NotOpen,        // 通道未打开
    TooLong,        // 命令超出短 APDU 上限
    Status,         // 卡返回非 9000 状态字
};

class ApduChannel {
public:
    static constexpr size_t kStoreDataChunk = 120;    // STORE DATA 单段数据上限（与参考实现一致）
    static constexpr uint32_t kApduTimeoutMs = 15000;  // 单条 APDU（EnableProfile 可能较慢）
    static constexpr uint32_t kOpenTimeoutMs = 8000;

    explicit ApduChannel(AtPort& port) : port_(port) {}
    ~ApduChannel() { Close(); }
    ApduChannel(const ApduChannel&) = delete;
    ApduChannel& operator=(const ApduChannel&) = delete;

    /** @brief AT+CCHO 选中 AID 并打开逻辑通道；已打开时先关闭原通道 */
    bool Open(const Bytes& aid);

    /** @brief 关闭本实例打开的通道（AT+CCHC），未打开时直接返回 true */
    bool Close();

    /**
     * @brief 发一条 APDU：自动写入通道号，处理 61xx（GET RESPONSE 续取）与 6Cxx（按卡给的 Le 重发）
     * @param data 输出响应数据（不含状态字）
     * @param sw 输出最终状态字
     * @return AT 与格式层面成功返回 true（状态字由调用方判断）
     */
    bool Transmit(const Bytes& apdu, Bytes& data, uint16_t& sw);

    /**
     * @brief 把 ES10 请求按 STORE DATA（80 E2 11/91 块号）分块发送，返回最后一块的响应
     * @return 每段状态字均为 9000（中间段）且最终为 9000 时返回 true
     */
    bool StoreData(const Bytes& request, Bytes& response);

    int channel() const { return channel_; }
    ApduError last_error() const { return error_; }
    int last_cme() const { return cme_; }
    uint16_t last_sw() const { return sw_; }

private:
    bool Send(const Bytes& apdu, Bytes& raw);

    AtPort& port_;
    int channel_ = -1;
    ApduError error_ = ApduError::None;
    int cme_ = -1;
    uint16_t sw_ = 0;
};

}  // namespace esim
