#pragma once
// UICC 逻辑通道的公共 AT 层：AT+CCHO / AT+CGLA / AT+CCHC 的命令拼装与应答解析。
// eSIM（ES10，esim_apdu）与 VoWiFi 远程 SIM 执行器（vowifi）共用。纯 C++：AT 发送由 AtPort 注入
// （设备上接 uicc_modem_port 的 ModemAtPort，单测接模拟卡）。
// 本层不打日志，也不缓存任何 APDU 内容；调用方负责持有 NetworkModemSession、只关闭自己打开的通道。

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace uicc {

using Bytes = std::vector<uint8_t>;

/** @brief 字节转大写十六进制 */
std::string HexEncode(const uint8_t* data, size_t size);
inline std::string HexEncode(const Bytes& data) { return HexEncode(data.data(), data.size()); }

/** @brief 十六进制转字节（大小写均可），长度为奇数或含非十六进制字符返回 false */
bool HexDecode(const std::string& hex, Bytes& out);

class AtPort {
public:
    virtual ~AtPort() = default;
    /**
     * @brief 发送一条 AT 命令并收集到 OK/ERROR 为止
     * @param response 原始应答文本（含 +CGLA 等中间行）
     * @return 以 OK 结束返回 true；ERROR/+CME ERROR/超时/模组不可用返回 false
     */
    virtual bool Exec(const std::string& command, std::string& response, uint32_t timeout_ms) = 0;
};

/** @brief 从 AT 应答中取 +CME ERROR 的数字码；没有返回 -1 */
int ParseCmeError(const std::string& response);

/** @brief 解析 AT+CCHO 应答（"+CCHO: <n>" 或单独一行数字），失败返回 -1 */
int ParseCcho(const std::string& response);

/** @brief 解析 "+CGLA: <len>,\"<hex>\""（引号可省略）为字节，含状态字 */
bool ParseCgla(const std::string& response, Bytes& out);

/** @brief 按 ISO 7816-4 把逻辑通道号写进 CLA（0–3 基本格式，4–19 扩展格式） */
uint8_t ClaWithChannel(uint8_t cla, int channel);

enum class AtResult : uint8_t {
    Ok,
    AtFailed,     // AT 返回 ERROR / +CME ERROR / 超时 / 模组不可用
    BadResponse,  // 应答格式无法解析，或通道号越界
    BadArgument,  // 参数超出短 APDU / AID 长度
};

/**
 * @brief AT+CCHO="<aid>" 打开逻辑通道
 * @param channel 成功时输出通道号（1–19）
 * @param cme 失败时输出 +CME ERROR 码（没有为 -1）
 */
AtResult OpenLogicalChannel(AtPort& port, const Bytes& aid, uint32_t timeout_ms, int& channel, int& cme);

/** @brief AT+CCHC=<ch> 关闭逻辑通道；只应关闭调用方自己打开的通道 */
bool CloseLogicalChannel(AtPort& port, int channel, uint32_t timeout_ms);

/**
 * @brief AT+CGLA=<ch>,<hex 字符数>,"<apdu>" 原样透传一条 APDU（不改写 CLA，不处理 61xx/6Cxx）
 * @param raw 成功时输出卡的完整响应（含末尾 2 字节状态字）
 */
AtResult TransmitLogical(AtPort& port, int channel, const Bytes& apdu, uint32_t timeout_ms, Bytes& raw, int& cme);

}  // namespace uicc
