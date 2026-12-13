#pragma once
// VoWiFi「远程 SIM」设备端执行器的纯逻辑核心（不依赖 ESP-IDF，主机单测直接编译）：
//   - 协议 metalio-sim/1 的握手签名（HMAC-SHA256）与 JSON 帧编解码；
//   - 白名单 Classify 与限频 Limiter（与服务器 internal/remotesim/policy.go 逐条一致）；
//   - Executor：按序执行 at/open/close/apdu/reset，只操作本会话自己打开的逻辑通道；
//   - vowifi.txt 配置解析、鉴权结果归类 AuthTracker。
// 协议说明见 vohive 仓库 docs/remote-sim.md §3、§8。
// 安全约定：令牌、RAND/AUTN/RES/CK/IK、IMSI/号码都不进日志；本层不打日志。

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include "business/uicc/uicc_apdu.h"

namespace vowifi {

using Bytes = uicc::Bytes;

inline constexpr const char* kProto = "metalio-sim/1";
inline constexpr const char* kDefaultUrl = "wss://metalio.au56.com/sim";
inline constexpr uint32_t kAtTimeoutMs = 8000;     // 单条 AT 上限
inline constexpr uint32_t kRequestBudgetMs = 9500;  // 整条请求须在 10 s 内应答，留 0.5 s 给收发

// ---------- 握手签名 ----------

/** @brief HMAC-SHA256(key 的 ASCII 字节, msg)，小写 hex */
std::string HmacSha256Hex(const std::string& key, const std::string& msg);

/** @brief 设备签名 HMAC(T, "metalio-sim/1|auth|<device>|<nonce>|<cnonce>") */
std::string AuthMac(const std::string& token, const std::string& device, const std::string& nonce,
                    const std::string& cnonce);

/** @brief 中继签名 HMAC(T, "metalio-sim/1|ready|<device>|<nonce>|<cnonce>|<session>") */
std::string ServerProof(const std::string& token, const std::string& device, const std::string& nonce,
                        const std::string& cnonce, const std::string& session);

/** @brief 常量时间比较（长度不同直接不等） */
bool MacEqual(const std::string& a, const std::string& b);

// ---------- 请求 / 应答 ----------

// 错误码，与 proto.go 一致
inline constexpr const char* kErrForbidden = "forbidden";
inline constexpr const char* kErrBadRequest = "bad_request";
inline constexpr const char* kErrRateLimited = "rate_limited";
inline constexpr const char* kErrModem = "modem_error";

// 审计/限频类别，名称与 policy.go 一致
enum class Class : uint8_t {
    None,
    Authenticate,
    GetResponse,
    Open,
    Close,
    Reset,
    ReadEfDir,
    ReadImsi,
    ReadImei,
    ReadMsisdn,
    ReadSmsc,
};
const char* ClassName(Class c);

struct Request {
    uint64_t id = 0;
    std::string op;
    std::string cmd;   // at
    std::string aid;   // open
    std::string apdu;  // apdu
    int ch = 0;        // apdu / close
    bool malformed = false;  // 字段类型不对（如 ch 不是整数）
};

struct Response {
    uint64_t id = 0;
    bool ok = false;
    std::string sw;    // apdu
    std::string data;  // apdu（不含 SW）
    int ch = 0;        // open
    std::string resp;  // at
    std::string err;
    std::string msg;
};

struct Verdict {
    Class cls = Class::None;
    const char* err = nullptr;  // 非空表示拒绝
    const char* msg = "";
};

/** @brief 白名单检查（与 policy.go 的 Classify 一致），不在白名单内的一律拒绝 */
Verdict Classify(const Request& req);

/** @brief AT 命令规范化：去掉全部空白并转大写（白名单匹配与实际下发都用它） */
std::string NormalizeAt(const std::string& cmd);

// ---------- 限频（令牌桶，默认值同 policy.go DefaultLimits） ----------

struct LimitConfig {
    double auth_per_minute = 6;
    double auth_burst = 10;
    double ops_per_minute = 120;
    double ops_burst = 60;
};

class Limiter {
public:
    explicit Limiter(const LimitConfig& cfg = LimitConfig());
    /** @brief 放行即扣额度；先扣总量，AUTHENTICATE 再扣鉴权额度 */
    bool Allow(Class cls, uint64_t now_ms);

private:
    struct Bucket {
        double rate = 0;  // 每毫秒补充
        double burst = 0;
        double tokens = 0;
        uint64_t last = 0;
        bool started = false;
        bool Take(uint64_t now_ms);
    };
    Bucket auth_;
    Bucket ops_;
};

// ---------- 执行器 ----------

/** @brief 模组原语。每个调用都带超时；失败时 err 给出可回传的简短原文（如 "+CME ERROR: 4"） */
class Backend {
public:
    virtual ~Backend() = default;
    virtual bool At(const std::string& cmd, uint32_t timeout_ms, std::string& resp, std::string& err) = 0;
    virtual bool Open(const std::string& aid_hex, uint32_t timeout_ms, int& ch, std::string& err) = 0;
    virtual bool Close(int ch, uint32_t timeout_ms, std::string& err) = 0;
    virtual bool Transmit(int ch, const Bytes& apdu, uint32_t timeout_ms, Bytes& raw, std::string& err) = 0;
};

/** @brief 经 uicc::AtPort（AT+CCHO/CGLA/CCHC）实现的 Backend；不改写 CLA，不处理 61xx */
class AtBackend : public Backend {
public:
    explicit AtBackend(uicc::AtPort& port) : port_(port) {}
    bool At(const std::string& cmd, uint32_t timeout_ms, std::string& resp, std::string& err) override;
    bool Open(const std::string& aid_hex, uint32_t timeout_ms, int& ch, std::string& err) override;
    bool Close(int ch, uint32_t timeout_ms, std::string& err) override;
    bool Transmit(int ch, const Bytes& apdu, uint32_t timeout_ms, Bytes& raw, std::string& err) override;

private:
    uicc::AtPort& port_;
};

/** @brief 从失败的 AT 应答中取可回传的错误行（+CME ERROR: n / ERROR），找不到返回 fallback */
std::string AtErrorText(const std::string& response, const char* fallback);

class Executor {
public:
    explicit Executor(Backend& backend, const LimitConfig& limits = LimitConfig()) : b_(backend), lim_(limits) {}
    ~Executor() = default;
    Executor(const Executor&) = delete;
    Executor& operator=(const Executor&) = delete;

    /**
     * @brief 执行一条请求：白名单 → 限频 → 通道归属 → 模组
     * @param budget_ms 本条剩余时间预算（AT 超时取 min(8 s, 预算)）
     * @param cls 输出类别（被拒时为 None）
     */
    Response Handle(const Request& req, uint64_t now_ms, uint32_t budget_ms, Class& cls);

    /** @brief 关闭本会话打开过的全部逻辑通道（断线、reset 时调用） */
    void CloseAll(uint32_t timeout_ms = 3000);

    size_t open_count() const { return opened_.size(); }

private:
    Backend& b_;
    Limiter lim_;
    std::set<int> opened_;
};

// ---------- 帧编解码 ----------

enum class InKind : uint8_t { Invalid, Challenge, Ready, Error, Status, Request, Other };

struct Inbound {
    InKind kind = InKind::Invalid;
    std::string proto;
    std::string nonce;
    std::string session;
    std::string proof;
    std::string err;
    std::string state;  // status：服务器 VoWiFi 摘要（registered/unregistered/…）
    int ping_sec = 0;
    Request req;
};

/** @brief 解析一条入站文本帧（JSON）。有 type 的是握手/状态帧，有 op 的是请求 */
bool ParseInbound(const char* data, size_t len, Inbound& out);

std::string EncodeAuth(const std::string& device, const std::string& cnonce, const std::string& mac,
                       const std::string& fw, const std::string& sim);
std::string EncodeResponse(const Response& resp);

// ---------- 配置 ----------

struct Config {
    std::string device;
    std::string token;
    std::string host;
    std::string path;
    int port = 443;
};

/**
 * @brief 解析 vowifi.txt：第一行设备 ID，第二行令牌（hex，≥32 字符），可选第三行 wss:// 地址；
 *        空行与 # 开头的行忽略，容忍 UTF-8 BOM 与 CRLF
 */
bool ParseConfigText(const std::string& text, Config& out);

/** @brief 解析 wss://host[:port]/path（只接受 wss） */
bool ParseWssUrl(const std::string& url, std::string& host, int& port, std::string& path);

// ---------- 鉴权结果归类（只看状态字与响应首字节标签，不保留数据） ----------

enum class AuthResult : uint8_t {
    None,
    Success,      // 卡返回 DB 标签（RES/CK/IK）
    SyncFailure,  // 卡返回 DC 标签（AUTS，SQN 不同步）
    MacFailure,   // 9862：AUTN 校验失败（网络不可信或挑战非法）
    CardError,    // 其他状态字
    Failed,       // 被拒（白名单/限频）或模组错误
};
const char* AuthResultName(AuthResult r);

struct RequestLog {
    Class cls = Class::None;
    bool ok = false;
    uint16_t sw = 0;
    bool has_sw = false;
    uint8_t data0 = 0;     // 响应数据首字节（只用于判断 DB/DC 标签）
    bool has_data = false;
    uint32_t ms = 0;
    uint64_t end_ms = 0;
    const char* err = "";
};

/** @brief 由请求日志构造（Response 的 sw/data 为 hex 文本） */
RequestLog MakeRequestLog(Class cls, const Response& resp, uint64_t start_ms, uint64_t end_ms);

class AuthTracker {
public:
    struct Last {
        bool valid = false;
        AuthResult result = AuthResult::None;
        uint16_t sw = 0;       // 决定结果的状态字（Failed 时为 0）
        uint32_t ms = 0;       // 从 AUTHENTICATE 发出到结果确定（含 GET RESPONSE）
        uint64_t end_ms = 0;
    };
    /** @brief 喂一条请求日志；返回 true 表示本次产生了新的鉴权结果 */
    bool Feed(const RequestLog& log);
    bool pending() const { return pending_; }
    uint32_t count() const { return count_; }
    const Last& last() const { return last_; }

private:
    void Finish(AuthResult r, uint16_t sw, uint64_t end_ms);
    bool pending_ = false;
    uint64_t start_ms_ = 0;
    uint32_t count_ = 0;
    Last last_;
};

}  // namespace vowifi
