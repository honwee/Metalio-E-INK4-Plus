#include "business/vowifi/vowifi_session.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <vector>
#include "ml_ws.h"

namespace vowifi {

const char* SessionEndName(SessionEnd e) {
    switch (e) {
        case SessionEnd::Stopped: return "stopped";
        case SessionEnd::ConnectFailed: return "connect_failed";
        case SessionEnd::UpgradeFailed: return "upgrade_failed";
        case SessionEnd::HandshakeTimeout: return "handshake_timeout";
        case SessionEnd::BadChallenge: return "bad_challenge";
        case SessionEnd::AuthRejected: return "auth_rejected";
        case SessionEnd::ProofMismatch: return "proof_mismatch";
        case SessionEnd::IdleTimeout: return "idle_timeout";
        case SessionEnd::PeerClosed: return "peer_closed";
        case SessionEnd::TransportError: return "transport_error";
        case SessionEnd::ProtocolError: return "protocol_error";
        default: return "none";
    }
}

namespace {

constexpr size_t kMessageCap = 4096;  // 中继发来的请求都很短（<1 KB）
constexpr int kSliceMs = 500;
constexpr size_t kBatchMax = 4096;    // 合并发送的上限

std::string LowerHex(const uint8_t* data, size_t n) {
    static const char kHex[] = "0123456789abcdef";
    std::string out(n * 2, '0');
    for (size_t i = 0; i < n; ++i) {
        out[2 * i] = kHex[data[i] >> 4];
        out[2 * i + 1] = kHex[data[i] & 15];
    }
    return out;
}

// 缓冲较大（约 6 KB），放在堆上，不占调用任务的栈
class Runner : public FrameSink {
public:
    enum class Got : uint8_t { Text, Timeout, Stop, End };

    Runner(Link& link, SessionHost& host) : link_(link), host_(host) { decoder_.Reset(message_, sizeof(message_)); }

    const char* text() const { return reinterpret_cast<const char*>(message_); }
    size_t text_len() const { return text_len_; }
    void set_idle(uint32_t ms) {
        idle_ms_ = ms;
        last_in_ = host_.NowMs();
    }
    // 握手完成后才分发通话帧、调用 Pump
    void set_ready() { ready_ = true; }

    bool Upgrade(const SessionParams& p, uint64_t deadline, SessionEnd& end) {
        uint8_t random[16];
        host_.Random(random, sizeof(random));
        char key[25];
        ml::WsMakeKey(random, key);
        // 不带 Origin（中继对带 Origin 的升级一律 403）
        const std::string request = "GET " + p.path + " HTTP/1.1\r\nHost: " + p.host +
                                    "\r\nUser-Agent: metalio-vowifi/1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                    "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " +
                                    key + "\r\n\r\n";
        if (!link_.Write(reinterpret_cast<const uint8_t*>(request.data()), request.size())) {
            end = SessionEnd::TransportError;
            return false;
        }
        char head[1024];
        size_t have = 0;
        for (;;) {
            if (host_.ShouldStop()) {
                end = SessionEnd::Stopped;
                return false;
            }
            const uint64_t now = host_.NowMs();
            if (now >= deadline) {
                end = SessionEnd::HandshakeTimeout;
                return false;
            }
            const int wait = static_cast<int>(deadline - now < kSliceMs ? deadline - now : kSliceMs);
            const int n = link_.Read(reinterpret_cast<uint8_t*>(head) + have, sizeof(head) - have, wait);
            if (n < 0) {
                end = SessionEnd::TransportError;
                return false;
            }
            have += static_cast<size_t>(n);
            const size_t body = ml::WsFindHeadEnd(head, have);
            if (body == 0) {
                if (have == sizeof(head)) {
                    end = SessionEnd::UpgradeFailed;
                    return false;
                }
                continue;
            }
            if (ml::WsHttpStatus(head, have) != 101) {
                end = SessionEnd::UpgradeFailed;
                return false;
            }
            // 响应头之后可能紧跟着第一帧（challenge）
            rlen_ = have - body;
            std::memcpy(rbuf_, head + body, rlen_);
            rpos_ = 0;
            return true;
        }
    }

    // 等下一条文本消息；deadline 为 0 表示不限时（但受空闲上限约束）
    Got NextText(uint64_t deadline, SessionEnd& end) {
        for (;;) {
            while (rpos_ < rlen_) {
                ml::WsEvent ev;
                rpos_ += decoder_.Feed(rbuf_ + rpos_, rlen_ - rpos_, ev);
                switch (ev.kind) {
                    case ml::WsEvent::kNone:
                        break;
                    case ml::WsEvent::kText:
                        text_len_ = ev.size;
                        return Got::Text;
                    case ml::WsEvent::kBinary:
                        if (ready_) {
                            host_.OnBinary(message_, ev.size);
                        }
                        continue;
                    case ml::WsEvent::kPing:
                        if (!SendFrame(ml::kWsPong, decoder_.control(), ev.size)) {
                            end = SessionEnd::TransportError;
                            return Got::End;
                        }
                        continue;
                    case ml::WsEvent::kClose: {
                        const uint8_t code[2] = {0x03, 0xE8};
                        SendFrame(ml::kWsClose, code, sizeof(code));
                        end = SessionEnd::PeerClosed;
                        return Got::End;
                    }
                    case ml::WsEvent::kError:
                        end = SessionEnd::ProtocolError;
                        return Got::End;
                    default:
                        continue;  // pong、超长消息：忽略
                }
            }
            if (host_.ShouldStop()) {
                return Got::Stop;
            }
            const uint64_t now = host_.NowMs();
            if (deadline != 0 && now >= deadline) {
                return Got::Timeout;
            }
            if (idle_ms_ != 0 && now - last_in_ >= idle_ms_) {
                end = SessionEnd::IdleTimeout;
                return Got::End;
            }
            int wait = kSliceMs;
            if (ready_) {
                int want = host_.Pump(*this);
                if (batching_ && !EndBatch()) {  // 宿主忘了 EndBatch：补写出
                    want = -1;
                }
                if (want < 0) {
                    end = SessionEnd::TransportError;
                    return Got::End;
                }
                wait = std::min(wait, want);
            }
            if (deadline != 0 && deadline - now < static_cast<uint64_t>(wait)) {
                wait = static_cast<int>(deadline - now);
            }
            const int n = link_.Read(rbuf_, sizeof(rbuf_), wait);
            if (n < 0) {
                end = SessionEnd::TransportError;
                return Got::End;
            }
            if (n > 0) {
                rpos_ = 0;
                rlen_ = static_cast<size_t>(n);
                last_in_ = host_.NowMs();
            }
        }
    }

    bool SendText(const std::string& text) override {
        return !text.empty() && SendFrame(ml::kWsText, reinterpret_cast<const uint8_t*>(text.data()), text.size());
    }

    bool SendBinary(const uint8_t* data, size_t len) override {
        return len != 0 && SendFrame(ml::kWsBinary, data, len);
    }

    void BeginBatch() override { batching_ = true; }

    bool EndBatch() override {
        batching_ = false;
        return FlushBatch();
    }

    // 客户端帧必须加掩码；头与负载拼成一次写。合并中先攒着（攒到 4 KB 先写出一批，限制内存与单条 TLS 记录）
    bool SendFrame(uint8_t opcode, const uint8_t* payload, size_t len) {
        uint8_t mask[4];
        host_.Random(mask, sizeof(mask));
        std::vector<uint8_t> local;
        std::vector<uint8_t>& out = batching_ ? batch_ : local;
        const size_t start = out.size();
        out.resize(start + ml::kWsMaxHeader + len);
        const size_t head = ml::WsEncodeHeader(opcode, len, mask, out.data() + start);
        if (len != 0) {
            std::memcpy(out.data() + start + head, payload, len);
            ml::WsMask(out.data() + start + head, len, mask);
        }
        out.resize(start + head + len);
        if (!batching_) {
            return link_.Write(local.data(), local.size());
        }
        return batch_.size() < kBatchMax || FlushBatch();
    }

    bool FlushBatch() {
        if (batch_.empty()) {
            return true;
        }
        const bool ok = link_.Write(batch_.data(), batch_.size());
        batch_.clear();
        return ok;
    }

    void SendClose() {
        const uint8_t code[2] = {0x03, 0xE8};  // 1000 正常关闭
        SendFrame(ml::kWsClose, code, sizeof(code));
    }

private:
    Link& link_;
    SessionHost& host_;
    ml::WsDecoder decoder_;
    uint8_t message_[kMessageCap];
    uint8_t rbuf_[2048];  // 通话中一次读多帧（下行成串到达时少几轮 select）
    std::vector<uint8_t> batch_;
    bool batching_ = false;
    size_t rpos_ = 0;
    size_t rlen_ = 0;
    size_t text_len_ = 0;
    uint64_t last_in_ = 0;
    uint32_t idle_ms_ = 0;
    bool ready_ = false;
};

}  // namespace

SessionEnd RunSession(Link& link, Executor& executor, SessionHost& host, const SessionParams& params) {
    std::unique_ptr<Runner> runner(new (std::nothrow) Runner(link, host));
    if (!runner) {
        return SessionEnd::TransportError;
    }
    SessionEnd end = SessionEnd::None;
    host.OnPhase(Phase::Upgrading);
    const uint64_t deadline = host.NowMs() + params.handshake_ms;
    if (!runner->Upgrade(params, deadline, end)) {
        return end;
    }

    // 1) challenge
    host.OnPhase(Phase::Handshaking);
    Runner::Got got = runner->NextText(deadline, end);
    if (got == Runner::Got::Timeout) {
        return SessionEnd::HandshakeTimeout;
    }
    if (got == Runner::Got::Stop) {
        runner->SendClose();
        return SessionEnd::Stopped;
    }
    if (got == Runner::Got::End) {
        return end;
    }
    Inbound challenge;
    if (!ParseInbound(runner->text(), runner->text_len(), challenge) || challenge.kind != InKind::Challenge ||
        challenge.proto != kProto || challenge.nonce.size() < 32 || challenge.nonce.size() > 256) {
        return SessionEnd::BadChallenge;
    }

    // 2) auth：cnonce 由设备生成，让中继也必须证明自己持有令牌
    uint8_t cnonce_bytes[16];
    host.Random(cnonce_bytes, sizeof(cnonce_bytes));
    const std::string cnonce = LowerHex(cnonce_bytes, sizeof(cnonce_bytes));
    const std::string mac = AuthMac(params.token, params.device, challenge.nonce, cnonce);
    if (mac.empty() || !runner->SendText(EncodeAuth(params.device, cnonce, mac, params.fw, params.sim))) {
        return SessionEnd::TransportError;
    }

    // 3) ready：校验中继签名；不符立即断开，此前不执行任何命令
    got = runner->NextText(deadline, end);
    if (got == Runner::Got::Timeout) {
        return SessionEnd::HandshakeTimeout;
    }
    if (got == Runner::Got::Stop) {
        runner->SendClose();
        return SessionEnd::Stopped;
    }
    if (got == Runner::Got::End) {
        return end;
    }
    Inbound ready;
    const bool parsed = ParseInbound(runner->text(), runner->text_len(), ready);
    if (parsed && ready.kind == InKind::Error) {
        return SessionEnd::AuthRejected;
    }
    if (!parsed || ready.kind != InKind::Ready || ready.session.empty() ||
        !MacEqual(ServerProof(params.token, params.device, challenge.nonce, cnonce, ready.session), ready.proof)) {
        runner->SendClose();
        return SessionEnd::ProofMismatch;
    }
    int ping = ready.ping_sec > 0 ? ready.ping_sec : 15;
    ping = ping < 5 ? 5 : (ping > 300 ? 300 : ping);
    runner->set_idle(static_cast<uint32_t>(3 * ping) * 1000);
    runner->set_ready();
    host.OnReady(ping);
    host.OnPhase(Phase::Ready);

    // 4) 请求循环：单线程按序执行
    for (;;) {
        got = runner->NextText(0, end);
        if (got == Runner::Got::Stop) {
            runner->SendClose();
            return SessionEnd::Stopped;
        }
        if (got != Runner::Got::Text) {
            return end == SessionEnd::None ? SessionEnd::TransportError : end;
        }
        Inbound in;
        if (!ParseInbound(runner->text(), runner->text_len(), in)) {
            continue;  // 不是 JSON：拿不到 id，无法应答，丢弃
        }
        if (in.kind == InKind::Status) {
            host.OnStatus(in.state);
            continue;
        }
        if (in.kind == InKind::Other) {
            host.OnTyped(runner->text(), runner->text_len());  // 通话控制等
            continue;
        }
        if (in.kind != InKind::Request) {
            continue;
        }
        const uint64_t start = host.NowMs();
        Class cls = Class::None;
        Response resp = executor.Handle(in.req, start, params.request_budget_ms, cls);
        std::string out = EncodeResponse(resp);
        if (out.empty()) {
            return SessionEnd::TransportError;  // 内存不足
        }
        const bool sent = runner->SendText(out);
        // 应答可能含 IMSI 等，发完即清
        std::fill(out.begin(), out.end(), '\0');
        host.OnRequest(MakeRequestLog(cls, resp, start, host.NowMs()), executor.open_count());
        if (!sent) {
            return SessionEnd::TransportError;
        }
    }
}

}  // namespace vowifi
