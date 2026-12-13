#pragma once
// 远程 SIM 执行器的一次 WebSocket 会话：升级 → 双向 HMAC 握手 → 按序执行请求，直到断开。
// 与传输无关（设备上是 esp_tls，主机自测是明文 TCP 或内存脚本）；WebSocket 编解码复用 muse_link 的 ml_ws。
// 协议见 vohive 仓库 docs/remote-sim.md §3.1、§3.5、§8。

#include <cstddef>
#include <cstdint>
#include <string>
#include "business/vowifi/vowifi_core.h"

namespace vowifi {

/** @brief 一条字节流连接 */
class Link {
public:
    virtual ~Link() = default;
    /** @return >0 读到的字节数；0 超时；<0 对端关闭或出错 */
    virtual int Read(uint8_t* buf, size_t cap, int timeout_ms) = 0;
    virtual bool Write(const uint8_t* buf, size_t len) = 0;
};

enum class Phase : uint8_t { Upgrading, Handshaking, Ready };

/** @brief 会话向中继发帧的出口（通话控制与上行媒体）；只在会话任务里、Pump 回调期间使用 */
class FrameSink {
public:
    virtual ~FrameSink() = default;
    virtual bool SendText(const std::string& text) = 0;
    virtual bool SendBinary(const uint8_t* data, size_t len) = 0;
    /**
     * @brief 开始合并：之后发的帧先攒在内存里，EndBatch 时一次写出（一条 TLS 记录、通常一个 TCP 段）。
     *        只合并「此刻已经排队」的帧，不为凑批等待，所以不增加时延。
     */
    virtual void BeginBatch() {}
    /** @return false 表示写出失败 */
    virtual bool EndBatch() { return true; }
};

/** @brief 会话的外部环境：时钟、随机数、停止条件与事件回调（回调在会话所在任务里同步调用） */
class SessionHost {
public:
    virtual ~SessionHost() = default;
    virtual uint64_t NowMs() = 0;
    /** @brief 安全随机数（cnonce 用硬件 RNG）；也用于 WebSocket 掩码 */
    virtual void Random(void* out, size_t n) = 0;
    /** @brief 每个读等待片（≤500 ms）检查一次；返回 true 时发 Close 帧并结束 */
    virtual bool ShouldStop() = 0;
    virtual void OnPhase(Phase) {}
    virtual void OnReady(int /*ping_sec*/) {}
    virtual void OnStatus(const std::string& /*state*/) {}
    virtual void OnRequest(const RequestLog& /*log*/, size_t /*open_channels*/) {}
    // ---- 通话通道（vohive docs/remote-sim.md §11），握手完成后才会调用 ----
    /** @brief 带 type 的其他文本帧（通话控制等）；text 只在回调内有效 */
    virtual void OnTyped(const char* /*text*/, size_t /*len*/) {}
    /** @brief 二进制帧（通话媒体）；data 只在回调内有效 */
    virtual void OnBinary(const uint8_t* /*data*/, size_t /*len*/) {}
    /**
     * @brief 每个读等待片之前调用：把待发的通话帧经 sink 发出
     * @return 本片最长等待毫秒（通话中应很短，如 10）；<0 表示发送失败，会话以 TransportError 结束
     */
    virtual int Pump(FrameSink& /*sink*/) { return 500; }
};

struct SessionParams {
    std::string host;   // Host 头
    std::string path;   // 如 /sim
    std::string device;
    std::string token;  // 只用于本地 HMAC，从不发送
    std::string fw;
    std::string sim = "unknown";  // ready / absent / unknown
    uint32_t handshake_ms = 10000;
    uint32_t request_budget_ms = kRequestBudgetMs;
};

enum class SessionEnd : uint8_t {
    None,
    Stopped,          // 本地要求停止（关闭开关、待机、断网、重连命令）
    ConnectFailed,    // TCP/TLS 建连失败（由调用方填写）
    UpgradeFailed,    // HTTP 升级被拒（如 403/404/502）
    HandshakeTimeout, // 10 s 内没完成握手
    BadChallenge,     // challenge 帧不合法
    AuthRejected,     // 中继拒绝设备签名（令牌不对或设备未登记）
    ProofMismatch,    // 中继签名不符：可能是假中继，未执行任何命令
    IdleTimeout,      // 3 × ping_sec 内没有任何入站数据
    PeerClosed,       // 中继发了 Close（如被新连接顶替）
    TransportError,   // 读写失败
    ProtocolError,    // WebSocket 帧格式错误
};
const char* SessionEndName(SessionEnd e);

/** @brief 握手失败（应退避 60 s）的结束原因 */
inline bool IsAuthFailure(SessionEnd e) {
    return e == SessionEnd::AuthRejected || e == SessionEnd::ProofMismatch;
}

/**
 * @brief 跑一次会话直到断开。返回前不会关闭逻辑通道——调用方须随后 executor.CloseAll()。
 * @note 校验中继 proof 之前不会执行任何请求；proof 不符立即返回 ProofMismatch。
 */
SessionEnd RunSession(Link& link, Executor& executor, SessionHost& host, const SessionParams& params);

}  // namespace vowifi
