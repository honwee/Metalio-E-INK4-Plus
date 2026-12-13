/*
 * 一次会话的实现，见 ml_session.h。
 * 协议参考 muse-gadget-sdk（Apache-2.0）：linux/src/musegadget/link_client.py
 *（LinkSession：握手、控制流、_handle、_invoke、_request）与
 * esp32/main/noise_control.cpp（心跳、保活 ping、静默重连）。独立实现。
 * SPDX-License-Identifier: Apache-2.0
 */
#include "ml_session.h"

#include <cstdlib>
#include <cstring>
#include <new>

#include <xplat/noise/core/ClientSession.h>

#include "cJSON.h"
#include "ml_ws.h"

using musegadgets::noise::core::ApplicationRequestView;
using musegadgets::noise::core::BodyChunkView;
using musegadgets::noise::core::ByteSpan;
using musegadgets::noise::core::ClientSession;
using musegadgets::noise::core::ClientSessionInboundResult;
using musegadgets::noise::core::ConstByteSpan;
using musegadgets::noise::core::HeaderView;
using musegadgets::noise::core::InboundFrameStatus;
using musegadgets::noise::core::ResetCode;
using musegadgets::noise::core::ResetView;
using musegadgets::noise::core::ServiceFrameKind;
using musegadgets::noise::core::ServiceFrameView;
using musegadgets::noise::core::ServiceType;
using musegadgets::noise::core::Span;
using musegadgets::noise::core::StringView;

// handler 写结果用的对象（对外是不透明类型）。
struct muse_link_reply {
  bool done = false;
  bool ok = false;
  cJSON* payload = nullptr;
  std::string error;
  uint32_t timeout_ms = 0;
};

extern "C" void muse_link_reply_ok(muse_link_reply_t* reply, const char* payload_json) {
  if (!reply || reply->done) return;
  reply->done = true;
  reply->payload = payload_json && *payload_json ? cJSON_Parse(payload_json) : cJSON_CreateObject();
  reply->ok = reply->payload != nullptr;
  if (!reply->ok) reply->error = "command returned a payload that is not JSON";
}

extern "C" void muse_link_reply_error(muse_link_reply_t* reply, const char* message) {
  if (!reply || reply->done) return;
  reply->done = true;
  reply->ok = false;
  reply->error = message && *message ? message : "command failed";
}

extern "C" uint32_t muse_link_reply_timeout_ms(const muse_link_reply_t* reply) {
  return reply ? reply->timeout_ms : 0;
}

namespace ml {

void RequestSlot::EndSession() {
  std::lock_guard<std::mutex> lock(mu);
  ready = false;
  if (state == kPending || state == kWaiting) Finish(MUSE_LINK_ERR_NOT_CONNECTED);
  if (state == kCancel) state = kIdle;
}

namespace {

constexpr int64_t kControlStream = 1;
constexpr int64_t kRequestStreamBase = 16;
constexpr char kNoisePath[] = "/v1/noise";
constexpr char kControlPath[] = "/api/gadget/control";
constexpr char kAppId[] = "musegadget";

class Session {
 public:
  Session(Platform& p, const SessionParams& sp) : p_(p), sp_(sp), ns_(p.Crypto()) {}
  ~Session() {
    delete conn_;
    p_.FreeBig(tx_);
    p_.FreeBig(out_svc_);
    p_.FreeBig(out_env_);
    p_.FreeBig(chunk_);
    p_.FreeBig(rx_);
    p_.FreeBig(msg_);
    p_.FreeBig(plain_);
    p_.FreeBig(reasm_);
  }

  SessionResult Run() {
    SessionResult result;
    result.outcome = RunInner();
    if (disc_.reason == MUSE_LINK_DISC_NONE) disc_.reason = FallbackReason(result.outcome);
    // 我们这边主动结束（或对端发了关闭帧）时补一个关闭帧：服务端立刻知道这条连接结束了，
    // 不用等 TCP 超时才放掉这台设备的旧注册。连接已经坏了的就不发。
    if (ws_open_ && conn_ && disc_.reason != MUSE_LINK_DISC_PEER_EOF &&
        disc_.reason != MUSE_LINK_DISC_READ_ERROR && disc_.reason != MUSE_LINK_DISC_WRITE_ERROR) {
      SendCloseFrame();
    }
    sp_.slot->EndSession();
    EndStreams();
    const uint64_t now = p_.NowMs();
    if (registered_at_) result.registered_ms = now - registered_at_;
    disc_.registered_ms = static_cast<uint32_t>(result.registered_ms);
    disc_.sending_bytes = static_cast<uint32_t>(sending_bytes_);
    disc_.last_req_bytes = static_cast<uint32_t>(last_req_bytes_);
    disc_.last_req_ago_ms = last_req_at_ ? static_cast<uint32_t>(now - last_req_at_) : 0;
    disc_.max_tx_frame = static_cast<uint32_t>(max_tx_frame_);
    result.disc = disc_;
    return result;
  }

 private:
  enum class Rx : uint8_t { kEvent, kTimeout, kDead };

  static uint8_t* Big(Platform& p, size_t n) { return static_cast<uint8_t*>(p.AllocBig(n)); }

  bool Alloc() {
    tx_ = Big(p_, kWsMaxHeader + kOutScratch + 64);
    out_svc_ = Big(p_, kOutScratch);
    out_env_ = Big(p_, kOutScratch);
    chunk_ = Big(p_, kBodyChunkMax);
    rx_ = Big(p_, kRxRaw);
    msg_ = Big(p_, kWsMessageMax);
    plain_ = Big(p_, kWsMessageMax);
    reasm_ = Big(p_, kReassemblyMax);
    return tx_ && out_svc_ && out_env_ && chunk_ && rx_ && msg_ && plain_ && reasm_;
  }

  uint8_t* TxPayload() { return tx_ + kWsMaxHeader; }
  static constexpr size_t kTxPayloadCap = kOutScratch + 64;

  // ---- 断线原因（诊断用） ------------------------------------------------------

  // 只记第一个原因：后面的失败多半是它的连带结果。
  void Note(muse_link_disc_reason_t reason) {
    if (disc_.reason == MUSE_LINK_DISC_NONE) disc_.reason = static_cast<uint8_t>(reason);
  }

  // 读/写失败：连同底层错误码一起记。读到 EOF 记成「对端关闭」。
  void NoteIo(muse_link_disc_reason_t reason) {
    if (disc_.reason != MUSE_LINK_DISC_NONE) return;
    const Conn::Failure f = conn_ ? conn_->LastFailure() : Conn::Failure();
    if (reason == MUSE_LINK_DISC_READ_ERROR && f.eof) reason = MUSE_LINK_DISC_PEER_EOF;
    disc_.reason = static_cast<uint8_t>(reason);
    disc_.io_error = f.rc;
    disc_.sys_errno = f.sys_errno;
    ML_LOGW("connection %s (rc=%s0x%x errno=%d); registered %u ms; sending %u bytes; largest frame sent %u bytes",
            reason == MUSE_LINK_DISC_PEER_EOF ? "closed by the peer without a close frame"
            : reason == MUSE_LINK_DISC_READ_ERROR ? "read failed" : "write failed",
            f.rc < 0 ? "-" : "", (unsigned)(f.rc < 0 ? -f.rc : f.rc), f.sys_errno,
            registered_at_ ? (unsigned)(p_.NowMs() - registered_at_) : 0u, (unsigned)sending_bytes_,
            (unsigned)max_tx_frame_);
  }

  // 收到对端的关闭帧：记下关闭码与原因文本（只留可打印 ASCII）。写失败之后才看到的也以它为准。
  void NoteCloseFrame(uint16_t code) {
    if (disc_.reason != MUSE_LINK_DISC_NONE && disc_.reason != MUSE_LINK_DISC_WRITE_ERROR) return;
    disc_.reason = MUSE_LINK_DISC_CLOSE_FRAME;
    disc_.close_code = code;
    size_t len = 0;
    const uint8_t* text = dec_.close_reason(len);
    size_t n = 0;
    for (size_t i = 0; i < len && n + 1 < sizeof(disc_.close_reason); i++) {
      const uint8_t c = text[i];
      disc_.close_reason[n++] = c >= 0x20 && c < 0x7f ? static_cast<char>(c) : '?';
    }
    disc_.close_reason[n] = '\0';
    close_out_ = 1000;  // 回一个正常关闭（对端的码可能是 1005/1006 这种不能出现在帧里的）
    ML_LOGW("connection closed by the peer: close code %u%s%s%s; registered %u ms; sending %u bytes; "
            "largest frame sent %u bytes",
            (unsigned)code, n ? " (\"" : "", disc_.close_reason, n ? "\")" : "",
            registered_at_ ? (unsigned)(p_.NowMs() - registered_at_) : 0u, (unsigned)sending_bytes_,
            (unsigned)max_tx_frame_);
  }

  static uint8_t FallbackReason(Outcome outcome) {
    switch (outcome) {
      case Outcome::kStopped: return MUSE_LINK_DISC_STOPPED;
      case Outcome::kKicked: return MUSE_LINK_DISC_KICKED;
      case Outcome::kUnpaired: return MUSE_LINK_DISC_UNPAIRED;
      case Outcome::kAuthRejected: return MUSE_LINK_DISC_UPGRADE_REFUSED;
      case Outcome::kForbidden: return MUSE_LINK_DISC_REGISTER_REJECTED;
      case Outcome::kClosed:
      default: return MUSE_LINK_DISC_LOCAL_ERROR;
    }
  }

  // 写失败后看一眼对端是否已发来关闭帧（例如 1009 消息太大）：最多等 300 ms。
  void DrainForClose() {
    if (!conn_ || !ws_open_) return;
    const uint64_t deadline = p_.NowMs() + 300;
    WsEvent ev;
    for (;;) {
      while (rx_pos_ < rx_len_) {
        rx_pos_ += dec_.Feed(rx_ + rx_pos_, rx_len_ - rx_pos_, ev);
        if (ev.kind == WsEvent::kClose) {
          NoteCloseFrame(ev.close_code);
          return;
        }
        if (ev.kind == WsEvent::kError) return;
      }
      if (p_.NowMs() >= deadline) return;
      int n = conn_->Read(rx_, kRxRaw, 50);
      if (n < 0) return;
      rx_pos_ = 0;
      rx_len_ = static_cast<size_t>(n);
    }
  }

  // 尽力发一个关闭帧（不等对端回应）。
  void SendCloseFrame() {
    uint16_t code = close_out_;
    uint8_t* payload = TxPayload();
    payload[0] = static_cast<uint8_t>(code >> 8);
    payload[1] = static_cast<uint8_t>(code);
    uint8_t mask[4];
    p_.Random(mask, sizeof(mask));
    uint8_t hdr[kWsMaxHeader];
    size_t hlen = WsEncodeHeader(kWsClose, 2, mask, hdr);
    uint8_t* frame = payload - hlen;
    std::memcpy(frame, hdr, hlen);
    WsMask(payload, 2, mask);
    if (conn_->WriteAll(frame, hlen + 2)) ML_LOGI("sent close frame %u", (unsigned)code);
  }

  // ---- WebSocket 收发 --------------------------------------------------------

  // payload 必须指向 TxPayload()（前面留有帧头的位置）。客户端帧一律加掩码。
  bool WsSend(uint8_t opcode, size_t len) {
    uint8_t mask[4];
    p_.Random(mask, sizeof(mask));
    uint8_t hdr[kWsMaxHeader];
    size_t hlen = WsEncodeHeader(opcode, len, mask, hdr);
    uint8_t* frame = TxPayload() - hlen;
    std::memcpy(frame, hdr, hlen);
    WsMask(TxPayload(), len, mask);
    if (len > max_tx_frame_) max_tx_frame_ = len;
    if (!conn_->WriteAll(frame, hlen + len)) {
      NoteIo(MUSE_LINK_DISC_WRITE_ERROR);
      DrainForClose();
      return false;
    }
    last_tx_ = p_.NowMs();
    return true;
  }

  // 取下一个 WebSocket 事件。ping 在这里应答；文本帧忽略；close/协议错误返回 kDead。
  Rx Next(int timeout_ms, WsEvent& ev) {
    for (;;) {
      if (rx_pos_ < rx_len_) {
        rx_pos_ += dec_.Feed(rx_ + rx_pos_, rx_len_ - rx_pos_, ev);
        switch (ev.kind) {
          case WsEvent::kNone:
          case WsEvent::kText:
            continue;
          case WsEvent::kPing:
            std::memcpy(TxPayload(), dec_.control(), ev.size);
            if (!WsSend(kWsPong, ev.size)) return Rx::kDead;
            return Rx::kEvent;
          case WsEvent::kClose:
            NoteCloseFrame(ev.close_code);
            return Rx::kDead;
          case WsEvent::kTooLarge:
            ML_LOGW("inbound WebSocket message larger than %u bytes", (unsigned)kWsMessageMax);
            Note(MUSE_LINK_DISC_WS_ERROR);
            close_out_ = 1009;
            return Rx::kDead;
          case WsEvent::kError:
            ML_LOGW("WebSocket protocol error");
            Note(MUSE_LINK_DISC_WS_ERROR);
            close_out_ = 1002;
            return Rx::kDead;
          default:
            return Rx::kEvent;
        }
      }
      int n = conn_->Read(rx_, kRxRaw, timeout_ms);
      if (n == 0) return Rx::kTimeout;
      if (n < 0) {
        NoteIo(MUSE_LINK_DISC_READ_ERROR);
        return Rx::kDead;
      }
      rx_pos_ = 0;
      rx_len_ = static_cast<size_t>(n);
      last_rx_ = p_.NowMs();
    }
  }

  // ---- 升级 ------------------------------------------------------------------

  // 返回 true 表示拿到 101。否则 outcome 已写入 out。
  bool Upgrade(Outcome& out) {
    out = Outcome::kClosed;
    uint8_t rnd[16];
    char key[25];
    p_.Random(rnd, sizeof(rnd));
    WsMakeKey(rnd, key);
    const std::string host = sp_.endpoint.HostHeader();
    // token 可能有 1~2 KB：请求放堆上，不放任务栈。
    size_t cap = 512 + 3 * sp_.vm_id.size() + host.size() + sp_.vm_token.size();
    char* req = static_cast<char*>(std::malloc(cap));
    if (!req) return false;
    int len = WsBuildUpgrade(kNoisePath, sp_.vm_id.c_str(), host.c_str(), sp_.vm_token.c_str(), key,
                             req, cap);
    bool sent = len > 0 && conn_->WriteAll(reinterpret_cast<const uint8_t*>(req), len);
    if (len > 0) std::memset(req, 0, len);  // 里面有 token
    std::free(req);
    if (len <= 0) {
      ML_LOGE("upgrade request rejected before send");
      Note(MUSE_LINK_DISC_LOCAL_ERROR);
      return false;
    }
    if (!sent) {
      NoteIo(MUSE_LINK_DISC_WRITE_ERROR);
      return false;
    }

    // 响应头读进 rx_；头之后多出来的字节留在 rx_ 里交给解帧器。
    size_t have = 0;
    uint64_t deadline = p_.NowMs() + kWsFrameTimeoutMs;
    for (;;) {
      if (ShouldStop()) return false;
      size_t end = WsFindHeadEnd(reinterpret_cast<const char*>(rx_), have);
      if (end || have == kRxRaw) {
        // 边缘代理的错误响应头可能很长；读满了还没结束时，状态行也已经到了。
        int status = WsHttpStatus(reinterpret_cast<const char*>(rx_), have);
        if (status == 101 && end) {
          rx_pos_ = end;
          rx_len_ = have;
          ws_open_ = true;
          return true;
        }
        ML_LOGW("VM refused connection: HTTP %d", status);
        Note(MUSE_LINK_DISC_UPGRADE_REFUSED);
        disc_.http_status = static_cast<int16_t>(status);
        if (status == 401) out = Outcome::kAuthRejected;
        if (status == 403) out = Outcome::kForbidden;
        return false;
      }
      if (p_.NowMs() >= deadline) {
        ML_LOGW("upgrade timed out");
        Note(MUSE_LINK_DISC_HANDSHAKE_FAILED);
        return false;
      }
      int n = conn_->Read(rx_ + have, kRxRaw - have, kPollMs);
      if (n < 0) {
        NoteIo(MUSE_LINK_DISC_READ_ERROR);
        return false;
      }
      have += static_cast<size_t>(n);
    }
  }

  // ---- Noise 握手 ------------------------------------------------------------

  bool Handshake() {
    auto m1 = ns_.WriteHandshakeMessage1(ByteSpan(TxPayload(), kTxPayloadCap));
    if (!m1.ok()) {
      // 射频没开时安全随机数会拒绝出数（FailedPrecondition）。
      ML_LOGE("handshake message 1 failed: %s", m1.status().str());
      Note(MUSE_LINK_DISC_HANDSHAKE_FAILED);
      return false;
    }
    if (!WsSend(kWsBinary, m1.size())) return false;

    uint64_t deadline = p_.NowMs() + kWsFrameTimeoutMs;
    WsEvent ev;
    for (;;) {
      if (ShouldStop()) return false;
      Rx rx = Next(kPollMs, ev);
      if (rx == Rx::kDead) return false;
      if (rx == Rx::kEvent && ev.kind == WsEvent::kBinary) break;
      if (p_.NowMs() >= deadline) {
        ML_LOGW("handshake timed out");
        Note(MUSE_LINK_DISC_HANDSHAKE_FAILED);
        return false;
      }
    }
    // msg2 的负载解到另一块缓冲（plain_），与 msg_ 不重叠。
    size_t extra = 0;
    auto s2 = ns_.ReadHandshakeMessage2(ConstByteSpan(msg_, ev.size), ByteSpan(plain_, kWsMessageMax),
                                        extra);
    if (!s2.ok()) {
      ML_LOGE("handshake message 2 failed: %s", s2.str());
      Note(MUSE_LINK_DISC_HANDSHAKE_FAILED);
      return false;
    }
    // VM token 已在升级请求的 Authorization 头里认证过，msg3 的负载为空。
    auto m3 = ns_.WriteHandshakeMessage3(ConstByteSpan(), ByteSpan(TxPayload(), kTxPayloadCap));
    if (!m3.ok()) {
      ML_LOGE("handshake message 3 failed: %s", m3.status().str());
      Note(MUSE_LINK_DISC_HANDSHAKE_FAILED);
      return false;
    }
    if (!WsSend(kWsBinary, m3.size())) return false;
    if (!ns_.isEstablished()) Note(MUSE_LINK_DISC_HANDSHAKE_FAILED);
    return ns_.isEstablished();
  }

  // ---- 出站 ------------------------------------------------------------------

  // 把 ClientSession 里排着的那条消息全部加密发出。out_env_ 在此期间保持不动。
  bool Flush() {
    while (ns_.HasOutboundWebSocketPayload()) {
      auto r = ns_.WriteNextOutboundWebSocketPayload(ByteSpan(TxPayload(), kTxPayloadCap));
      if (!r.ok()) {
        ML_LOGE("encrypt failed: %s", r.status().str());
        Note(MUSE_LINK_DISC_LOCAL_ERROR);
        return false;
      }
      if (!WsSend(kWsBinary, r.size())) return false;
    }
    return true;
  }

  bool SendBodyChunk(ServiceType service, int64_t stream, const uint8_t* data, size_t len,
                     bool end_body) {
    BodyChunkView chunk;
    chunk.data = ConstByteSpan(data, len);
    chunk.end_body = end_body;
    auto r = ns_.StartOutboundBodyChunk(service, stream, chunk, ByteSpan(out_svc_, kOutScratch),
                                        ByteSpan(out_env_, kOutScratch));
    if (!r.ok()) {
      ML_LOGE("body chunk failed: %s", r.status().str());
      Note(MUSE_LINK_DISC_LOCAL_ERROR);
      return false;
    }
    return Flush();
  }

  bool SendReset(ServiceType service, int64_t stream) {
    ResetView reset;
    reset.code = ResetCode::Cancelled;
    reset.reason = StringView("request ended");
    auto r = ns_.StartOutboundReset(service, stream, reset, ByteSpan(out_svc_, kOutScratch),
                                    ByteSpan(out_env_, kOutScratch));
    return r.ok() && Flush();
  }

  // 控制流上的一条消息：小端 u32 长度 + JSON，按 kBodyChunkMax 切成若干 body chunk。
  bool SendControl(const char* json, size_t len) {
    if (len + 4 > kMaxOutboundControlMessage) return false;
    sending_bytes_ = len;
    uint8_t prefix[4] = {static_cast<uint8_t>(len), static_cast<uint8_t>(len >> 8),
                         static_cast<uint8_t>(len >> 16), static_cast<uint8_t>(len >> 24)};
    size_t off = 0;
    bool first = true;
    while (first || off < len) {
      size_t used = 0;
      if (first) {
        std::memcpy(chunk_, prefix, 4);
        used = 4;
        first = false;
      }
      size_t n = len - off;
      if (n > kBodyChunkMax - used) n = kBodyChunkMax - used;
      std::memcpy(chunk_ + used, json + off, n);
      off += n;
      if (!SendBodyChunk(ServiceType::Gadget, kControlStream, chunk_, used + n, false)) return false;
    }
    sending_bytes_ = 0;
    return true;
  }

  bool OpenControlStream() {
    ApplicationRequestView req;
    req.verb = StringView("POST");
    req.path = StringView(kControlPath);
    req.end_body = false;  // body 一直开着，双向传消息
    auto r = ns_.StartOutboundApplicationRequest(ServiceType::Gadget, kControlStream, req,
                                                 ByteSpan(out_svc_, kOutScratch),
                                                 ByteSpan(out_env_, kOutScratch));
    if (!r.ok()) {
      ML_LOGE("control stream open failed: %s", r.status().str());
      Note(MUSE_LINK_DISC_LOCAL_ERROR);
      return false;
    }
    return Flush();
  }

  void NewUuid(char out[37]) {
    uint8_t rnd[16];
    p_.Random(rnd, sizeof(rnd));
    FormatUuid(rnd, out);
  }

  bool SendRegister() {
    NewUuid(register_id_);
    std::string why;
    std::string json = BuildRegister(*sp_.cfg, register_id_, why);
    if (json.empty()) {
      ML_LOGE("link.register: %s", why.c_str());
      return false;
    }
    ML_LOGI("link.register: %u bytes as %s", (unsigned)json.size(), sp_.cfg->node_id);
    return SendControl(json.data(), json.size());
  }

  // ---- 入站：控制流 ----------------------------------------------------------

  static bool OnControlThunk(void* ctx, const char* json, size_t len) {
    return static_cast<Session*>(ctx)->OnControl(json, len);
  }

  void End(Outcome outcome) {
    done_ = true;
    outcome_ = outcome;
  }

  // 返回 false：会话要结束，后面的消息不用再看。
  bool OnControl(const char* json, size_t len) {
    cJSON* msg = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(msg)) {
      ML_LOGW("dropping malformed control message (%u bytes)", (unsigned)len);
      cJSON_Delete(msg);
      return true;
    }
    const cJSON* id = cJSON_GetObjectItemCaseSensitive(msg, "id");
    const cJSON* method = cJSON_GetObjectItemCaseSensitive(msg, "method");
    const cJSON* event = cJSON_GetObjectItemCaseSensitive(msg, "event");
    const char* method_name = cJSON_IsString(method) && method->valuestring ? method->valuestring : "";

    if (cJSON_IsString(id) && id->valuestring && std::strcmp(id->valuestring, register_id_) == 0 &&
        (!method || cJSON_IsNull(method))) {
      OnRegisterReply(msg);
    } else if (cJSON_IsString(event) && event->valuestring &&
               (std::strcmp(event->valuestring, "link.unpaired") == 0 ||
                std::strcmp(event->valuestring, "node.unpaired") == 0)) {
      ML_LOGW("the Muse removed this device");
      Note(MUSE_LINK_DISC_UNPAIRED);
      End(Outcome::kUnpaired);
    } else if (std::strcmp(method_name, "link.invoke") == 0) {
      if (!Invoke(msg)) End(Outcome::kClosed);
    }
    cJSON_Delete(msg);
    return !done_;
  }

  void OnRegisterReply(const cJSON* msg) {
    const cJSON* error = cJSON_GetObjectItemCaseSensitive(msg, "error");
    const cJSON* ok = cJSON_GetObjectItemCaseSensitive(msg, "ok");
    bool failed = (error && !cJSON_IsNull(error) && !cJSON_IsFalse(error)) || cJSON_IsFalse(ok);
    if (failed) {
      ML_LOGE("link.register rejected");
      Note(MUSE_LINK_DISC_REGISTER_REJECTED);
      End(Outcome::kForbidden);
      return;
    }
    if (!registered_at_) {
      registered_at_ = p_.NowMs();
      // 只有明确回了 "registered" 的 VM 才发心跳（同 ESP32 版）。
      const cJSON* type = cJSON_GetObjectItemCaseSensitive(msg, "type");
      const cJSON* result = cJSON_GetObjectItemCaseSensitive(msg, "result");
      const cJSON* status = cJSON_GetObjectItemCaseSensitive(result, "status");
      heartbeat_enabled_ = cJSON_IsString(type) && std::strcmp(type->valuestring, "res") == 0 &&
                           cJSON_IsString(status) &&
                           std::strcmp(status->valuestring, "registered") == 0;
      ML_LOGI("registered with the Muse");
      {
        std::lock_guard<std::mutex> lock(sp_.slot->mu);
        sp_.slot->ready = true;
      }
      if (sp_.streams) {
        std::lock_guard<std::mutex> lock(sp_.streams->mu);
        sp_.streams->ready = true;
      }
      sp_.host->OnRegistered();
    }
  }

  // 发 link.result。id 与 payload 的所有权转给本函数。
  bool SendResult(cJSON* id, bool ok, cJSON* payload, const char* error) {
    std::string text;
    cJSON* root = cJSON_CreateObject();
    bool built = root && cJSON_AddStringToObject(root, "method", "link.result");
    if (built && cJSON_AddItemToObject(root, "id", id)) {
      id = nullptr;
    } else {
      built = false;
    }
    built = built && cJSON_AddBoolToObject(root, "ok", ok);
    if (built && ok && payload) {
      if (cJSON_AddItemToObject(root, "payload", payload)) {
        payload = nullptr;
      } else {
        built = false;
      }
    }
    if (built && !ok) built = cJSON_AddStringToObject(root, "error", error ? error : "command failed");
    if (built) {
      char* printed = cJSON_PrintUnformatted(root);
      if (printed) {
        text = printed;
        cJSON_free(printed);
      }
    }
    cJSON_Delete(id);
    cJSON_Delete(payload);
    cJSON_Delete(root);
    if (text.empty()) {
      ML_LOGE("could not build link.result");
      return true;  // 内存不足：这次调用没有结果，Muse 那边会超时；会话本身还能用
    }
    return SendControl(text.data(), text.size());
  }

  // 返回 false 表示发送失败，会话结束。
  bool Invoke(cJSON* msg) {
    cJSON* id = cJSON_DetachItemFromObjectCaseSensitive(msg, "id");
    bool id_ok = (cJSON_IsString(id) && id->valuestring && id->valuestring[0]) || cJSON_IsNumber(id);
    if (!id_ok) {
      cJSON_Delete(id);
      return true;  // 没有 id 的调用无从应答
    }
    sp_.host->OnInvoke();
    const cJSON* command = cJSON_GetObjectItemCaseSensitive(msg, "command");
    if (!cJSON_IsString(command) || !command->valuestring) {
      return SendResult(id, false, nullptr, "command must be a string");
    }
    const char* name = command->valuestring;
    const std::string shown = Printable(name);
    const muse_link_config_t& cfg = *sp_.cfg;
    uint64_t started = p_.NowMs();

    if (cfg.guide && std::strcmp(name, "device.guide") == 0) {
      cJSON* payload = cJSON_CreateObject();
      if (!payload || !cJSON_AddStringToObject(payload, "format", "markdown") ||
          !cJSON_AddStringToObject(payload, "guide", cfg.guide)) {
        cJSON_Delete(payload);
        return SendResult(id, false, nullptr, "could not build the device guide");
      }
      ML_LOGI("invoke %s: ok", shown.c_str());
      return SendResult(id, true, payload, nullptr);
    }

    const muse_link_command_t* found = nullptr;
    for (size_t i = 0; i < cfg.command_count && !found; i++) {
      if (std::strcmp(cfg.commands[i].name, name) == 0) found = &cfg.commands[i];
    }
    if (!found) {
      ML_LOGW("invoke %s: unsupported", shown.c_str());
      return SendResult(id, false, nullptr, ("unsupported command: " + shown).c_str());
    }

    // 参数交给 handler 的是 JSON 文本；日志里只有命令名，绝不打参数和结果。
    const cJSON* params = cJSON_GetObjectItemCaseSensitive(msg, "params");
    char* params_text = cJSON_IsObject(params) ? cJSON_PrintUnformatted(params) : nullptr;
    if (cJSON_IsObject(params) && !params_text) {
      return SendResult(id, false, nullptr, "out of memory");
    }
    muse_link_reply reply;
    const cJSON* timeout = cJSON_GetObjectItemCaseSensitive(msg, "timeout_ms");
    if (cJSON_IsNumber(timeout) && timeout->valuedouble > 0 && timeout->valuedouble < 4e9) {
      reply.timeout_ms = static_cast<uint32_t>(timeout->valuedouble);
    }
    found->handler(params_text ? params_text : "{}", &reply, found->ctx);
    if (params_text) cJSON_free(params_text);
    if (!reply.done) muse_link_reply_error(&reply, "command handler did not return a result");
    ML_LOGI("invoke %s: %s in %u ms", shown.c_str(), reply.ok ? "ok" : "failed",
            (unsigned)(p_.NowMs() - started));
    return SendResult(id, reply.ok, reply.payload, reply.error.c_str());
  }

  // ---- 入站：设备主动请求的响应 -----------------------------------------------

  void OnRequestFrame(const ServiceFrameView& frame) {
    bool reset = false;
    {
      RequestSlot& s = *sp_.slot;
      std::lock_guard<std::mutex> lock(s.mu);
      if (s.state != RequestSlot::kWaiting || frame.stream_id != req_stream_) return;
      ConstByteSpan data;
      bool ended = false;
      if (frame.kind == ServiceFrameKind::Response) {
        if (s.status || frame.response.status < 100 || frame.response.status > 599) {
          s.Finish(MUSE_LINK_ERR_FAILED);
          return;
        }
        s.status = frame.response.status;
        data = frame.response.body;
        ended = frame.response.end_body;
      } else if (frame.kind == ServiceFrameKind::BodyChunk && s.status) {
        data = frame.body_chunk.data;
        ended = frame.body_chunk.end_body;
      } else {
        s.Finish(MUSE_LINK_ERR_FAILED);  // 流被 Reset，或 body 先于响应头
        return;
      }
      if (data.size() > s.resp_cap - s.resp_len) {
        s.Finish(MUSE_LINK_ERR_TOO_LARGE);
        reset = true;
      } else {
        if (data.size()) std::memcpy(s.resp + s.resp_len, data.data(), data.size());
        s.resp_len += data.size();
        if (ended) s.Finish(MUSE_LINK_OK);
      }
    }
    if (reset && !SendReset(req_service_, req_stream_)) End(Outcome::kClosed);
  }

  // 发出调用方排着的请求，或替已超时的调用方取消。返回 false 表示会话不能再用。
  bool PumpRequest() {
    RequestSlot& s = *sp_.slot;
    const muse_link_request_t* req = nullptr;
    bool cancel = false;
    {
      std::lock_guard<std::mutex> lock(s.mu);
      if (s.state == RequestSlot::kPending) {
        s.state = RequestSlot::kSending;
        req = s.req;
      } else if (s.state == RequestSlot::kCancel) {
        s.state = RequestSlot::kIdle;
        cancel = true;
      }
    }
    if (cancel) return SendReset(req_service_, req_stream_);
    if (!req) return true;

    req_stream_ = next_stream_++;
    req_service_ = req->gadget_api ? ServiceType::Gadget : ServiceType::Daemon;
    int sent = SendRequest(*req, req_service_, req_stream_);  // 1 已发出；0 请求本身不合法；-1 连接坏了
    std::lock_guard<std::mutex> lock(s.mu);
    if (sent <= 0) {
      if (s.abandoned) {
        s.state = RequestSlot::kIdle;
      } else {
        s.Finish(MUSE_LINK_ERR_FAILED);
      }
      return sent == 0 && ns_.isEstablished();
    }
    s.status = 0;
    s.resp_len = 0;
    s.state = s.abandoned ? RequestSlot::kCancel : RequestSlot::kWaiting;
    return true;
  }

  int SendRequest(const muse_link_request_t& req, ServiceType service, int64_t stream) {
    sending_bytes_ = req.body_len;
    char request_id[37];
    NewUuid(request_id);
    HeaderView headers[4];
    size_t n = 0;
    headers[n].key = StringView("x-request-id");
    headers[n++].value = StringView(request_id);
    headers[n].key = StringView("x-app-id");
    headers[n++].value = StringView(kAppId);
    if (req.body_len) {
      headers[n].key = StringView("Content-Type");
      headers[n++].value = StringView(req.content_type ? req.content_type : "application/json");
    }
    if (req.accept && *req.accept) {
      headers[n].key = StringView("Accept");
      headers[n++].value = StringView(req.accept);
    }
    const uint8_t* body = static_cast<const uint8_t*>(req.body);
    // 小 body 随请求头一起发；大的在请求之后按块发（每块 ≤ 8 KB）。
    bool inline_body = req.body_len + std::strlen(req.path) + 512 <= kBodyChunkMax;
    ApplicationRequestView view;
    view.verb = StringView(req.method);
    view.path = StringView(req.path);
    view.headers = Span<const HeaderView>(headers, n);
    view.end_body = inline_body;
    if (inline_body) view.body = ConstByteSpan(body, req.body_len);
    auto r = ns_.StartOutboundApplicationRequest(service, stream, view,
                                                 ByteSpan(out_svc_, kOutScratch),
                                                 ByteSpan(out_env_, kOutScratch));
    if (!r.ok()) {
      ML_LOGW("request refused locally: %s", r.status().str());
      sending_bytes_ = 0;
      return 0;
    }
    if (!Flush()) return -1;
    for (size_t off = 0; !inline_body && off < req.body_len;) {
      size_t part = req.body_len - off;
      if (part > kBodyChunkMax) part = kBodyChunkMax;
      if (!SendBodyChunk(service, stream, body + off, part, off + part == req.body_len)) {
        return -1;
      }
      off += part;
    }
    sending_bytes_ = 0;
    last_req_bytes_ = req.body_len;
    last_req_at_ = p_.NowMs();
    size_t shown = 0;  // 只留路径，不要查询串（里面可能有会话 id）
    for (const char* c = req.path; *c && *c != '?' && shown + 1 < sizeof(disc_.last_path); c++) {
      disc_.last_path[shown++] = *c >= 0x20 && *c < 0x7f ? *c : '?';
    }
    disc_.last_path[shown] = '\0';
    return 1;
  }

  // ---- 流式请求（muse_link_stream_open） --------------------------------------

  // 结束一条流：先回调 on_end（不持锁），再释放槽。只在会话任务里调用。
  void FinishStream(StreamSlot& slot, muse_link_err_t result) {
    const muse_link_stream_handlers_t handlers = slot.handlers;
    const muse_link_stream_t id = slot.id;
    if (handlers.on_end) handlers.on_end(id, result, handlers.ctx);
    std::lock_guard<std::mutex> lock(sp_.streams->mu);
    slot.state = StreamSlot::kFree;
    slot.id = 0;
    slot.handlers = {};
    slot.stream_id = 0;
    slot.head_seen = false;
    // 释放拷来的请求（body 可能很大）
    std::string().swap(slot.method);
    std::string().swap(slot.path);
    std::string().swap(slot.content_type);
    std::string().swap(slot.accept);
    std::string().swap(slot.body);
  }

  // 会话结束：所有未结束的流都以 NOT_CONNECTED（调用方已要关的以 CLOSED）结束。
  void EndStreams() {
    if (!sp_.streams) return;
    {
      std::lock_guard<std::mutex> lock(sp_.streams->mu);
      sp_.streams->ready = false;
    }
    for (StreamSlot& slot : sp_.streams->slots) {
      StreamSlot::State state;
      {
        std::lock_guard<std::mutex> lock(sp_.streams->mu);
        state = slot.state;
      }
      if (state == StreamSlot::kFree) continue;
      FinishStream(slot, state == StreamSlot::kClosing ? MUSE_LINK_ERR_CLOSED : MUSE_LINK_ERR_NOT_CONNECTED);
    }
  }

  // 发出排着的流、替调用方关闭、处理等响应头超时。返回 false 表示会话不能再用。
  bool PumpStreams() {
    if (!sp_.streams) return true;
    const uint64_t now = p_.NowMs();
    for (StreamSlot& slot : sp_.streams->slots) {
      StreamSlot::State state;
      {
        std::lock_guard<std::mutex> lock(sp_.streams->mu);
        state = slot.state;
        if (state == StreamSlot::kPending) slot.state = StreamSlot::kOpen;  // 发送期间被关会变成 kClosing
      }
      if (state == StreamSlot::kPending) {
        muse_link_request_t req = {};
        req.method = slot.method.c_str();
        req.path = slot.path.c_str();
        req.content_type = slot.content_type.empty() ? nullptr : slot.content_type.c_str();
        req.accept = slot.accept.empty() ? nullptr : slot.accept.c_str();
        req.body = slot.body.data();
        req.body_len = slot.body.size();
        req.gadget_api = slot.gadget_api;
        slot.stream_id = next_stream_++;
        const ServiceType service = slot.gadget_api ? ServiceType::Gadget : ServiceType::Daemon;
        const int sent = SendRequest(req, service, slot.stream_id);
        if (sent < 0) return false;  // 连接坏了：EndStreams 会结束它
        if (sent == 0) {
          slot.stream_id = 0;
          FinishStream(slot, MUSE_LINK_ERR_FAILED);
          if (!ns_.isEstablished()) return false;
          continue;
        }
        slot.deadline_ms = now + slot.head_timeout_ms;
        std::string().swap(slot.body);  // 已发完：body 不再需要
        continue;
      }
      if (state == StreamSlot::kClosing) {
        const bool reset = slot.stream_id != 0;
        const ServiceType service = slot.gadget_api ? ServiceType::Gadget : ServiceType::Daemon;
        const int64_t stream = slot.stream_id;
        FinishStream(slot, MUSE_LINK_ERR_CLOSED);
        if (reset && !SendReset(service, stream)) return false;
        continue;
      }
      if (state == StreamSlot::kOpen && !slot.head_seen && now >= slot.deadline_ms) {
        ML_LOGW("stream %u: no response head in time", (unsigned)slot.id);
        const ServiceType service = slot.gadget_api ? ServiceType::Gadget : ServiceType::Daemon;
        const int64_t stream = slot.stream_id;
        FinishStream(slot, MUSE_LINK_ERR_TIMEOUT);
        if (!SendReset(service, stream)) return false;
      }
    }
    return true;
  }

  // 入站帧属于某条流时处理并返回 true。回调都不持锁。
  bool OnStreamFrame(const ServiceFrameView& frame) {
    if (!sp_.streams) return false;
    StreamSlot* found = nullptr;
    StreamSlot::State state = StreamSlot::kFree;
    {
      std::lock_guard<std::mutex> lock(sp_.streams->mu);
      for (StreamSlot& slot : sp_.streams->slots) {
        if (slot.state != StreamSlot::kFree && slot.stream_id != 0 && slot.stream_id == frame.stream_id) {
          found = &slot;
          state = slot.state;
          break;
        }
      }
    }
    if (!found) return false;
    StreamSlot& slot = *found;
    if (state != StreamSlot::kOpen) return true;  // 正在关：数据丢掉，Reset 由 PumpStreams 发
    const muse_link_stream_handlers_t& h = slot.handlers;
    const ServiceType service = slot.gadget_api ? ServiceType::Gadget : ServiceType::Daemon;
    ConstByteSpan data;
    bool ended = false;
    if (frame.kind == ServiceFrameKind::Response) {
      if (slot.head_seen || frame.response.status < 100 || frame.response.status > 599) {
        const int64_t stream = slot.stream_id;
        FinishStream(slot, MUSE_LINK_ERR_FAILED);
        if (!SendReset(service, stream)) End(Outcome::kClosed);
        return true;
      }
      slot.head_seen = true;
      if (h.on_head) h.on_head(slot.id, frame.response.status, h.ctx);
      {
        std::lock_guard<std::mutex> lock(sp_.streams->mu);
        if (slot.state != StreamSlot::kOpen) return true;  // 回调里关掉了
      }
      data = frame.response.body;
      ended = frame.response.end_body;
    } else if (frame.kind == ServiceFrameKind::BodyChunk && slot.head_seen) {
      data = frame.body_chunk.data;
      ended = frame.body_chunk.end_body;
    } else if (frame.kind == ServiceFrameKind::Reset) {
      FinishStream(slot, MUSE_LINK_ERR_FAILED);
      return true;
    } else {
      const int64_t stream = slot.stream_id;
      FinishStream(slot, MUSE_LINK_ERR_FAILED);  // body 先于响应头
      if (!SendReset(service, stream)) End(Outcome::kClosed);
      return true;
    }
    if (data.size() && h.on_data) h.on_data(slot.id, data.data(), data.size(), h.ctx);
    if (ended) {
      // 回调里刚被关掉的也按正常结束算：服务端已经结束了响应体，不必再发 Reset
      FinishStream(slot, MUSE_LINK_OK);
    }
    return true;
  }

  // ---- 入站：一条 WebSocket 二进制消息 ----------------------------------------

  void OnBinary(size_t size) {
    HeaderView headers[kMaxHeaders];
    ClientSessionInboundResult r = ns_.ProcessInboundWebSocketPayload(
        ConstByteSpan(msg_, size), ByteSpan(plain_, kWsMessageMax), ByteSpan(reasm_, kReassemblyMax),
        Span<HeaderView>(headers, kMaxHeaders));
    if (r.frame_status == InboundFrameStatus::NeedMore && r.ok()) return;  // 分片还没到齐
    if (r.frame_status != InboundFrameStatus::Complete || !r.ok()) {
      // 解密失败、协议违例，或消息大到放不进重组缓冲：这条连接不能再用。
      ML_LOGW("inbound frame rejected: %s", r.status.str());
      Note(MUSE_LINK_DISC_NOISE_ERROR);
      End(Outcome::kClosed);
      return;
    }
    const ServiceFrameView& frame = r.frame;
    if (frame.stream_id != kControlStream) {
      if (!OnStreamFrame(frame)) OnRequestFrame(frame);
      return;
    }
    ConstByteSpan data;
    bool ended = false;
    if (frame.kind == ServiceFrameKind::Reset) {
      ML_LOGW("control stream reset by the VM");
      Note(MUSE_LINK_DISC_CONTROL_ENDED);
      End(Outcome::kClosed);
      return;
    } else if (frame.kind == ServiceFrameKind::Response) {
      int status = frame.response.status;
      if (status < 200 || status > 299) {
        ML_LOGW("%s refused: HTTP %d", kControlPath, status);
        Note(MUSE_LINK_DISC_CONTROL_ENDED);
        disc_.http_status = static_cast<int16_t>(status);
        End(status == 403 ? Outcome::kForbidden : Outcome::kClosed);
        return;
      }
      data = frame.response.body;
      ended = frame.response.end_body;
    } else if (frame.kind == ServiceFrameKind::BodyChunk) {
      data = frame.body_chunk.data;
      ended = frame.body_chunk.end_body;
    } else {
      return;
    }
    size_t skipped = control_.skipped();
    if (!control_.Feed(data.data(), data.size(), OnControlThunk, this)) {
      ML_LOGE("out of memory for a control message");
      Note(MUSE_LINK_DISC_LOCAL_ERROR);
      End(Outcome::kClosed);
      return;
    }
    if (control_.skipped() != skipped) ML_LOGW("skipped an oversized control message");
    if (!done_ && ended) {
      ML_LOGI("control stream ended by the VM");
      Note(MUSE_LINK_DISC_CONTROL_ENDED);
      End(Outcome::kClosed);
    }
  }

  // ---- 主流程 ----------------------------------------------------------------

  bool ShouldStop() {
    SessionHost::Control c = sp_.host->PollControl();
    if (c == SessionHost::kContinue) return false;
    Note(c == SessionHost::kStop ? MUSE_LINK_DISC_STOPPED : MUSE_LINK_DISC_KICKED);
    End(c == SessionHost::kStop ? Outcome::kStopped : Outcome::kKicked);
    return true;
  }

  Outcome Finished(Outcome fallback) { return done_ ? outcome_ : fallback; }

  Outcome RunInner() {
    if (!Alloc()) {
      ML_LOGE("out of memory for session buffers");
      Note(MUSE_LINK_DISC_LOCAL_ERROR);
      return Outcome::kClosed;
    }
    dec_.Reset(msg_, kWsMessageMax);
    const Endpoint& ep = sp_.endpoint;
    conn_ = p_.Connect(ep.host.c_str(), ep.port, ep.tls, kConnectTimeoutMs);
    if (!conn_) {
      ML_LOGW("could not connect to the Muse");
      Note(MUSE_LINK_DISC_CONNECT_FAILED);
      return Outcome::kClosed;
    }
    last_rx_ = last_tx_ = p_.NowMs();
    Outcome refused;
    if (!Upgrade(refused)) return Finished(refused);
    if (!Handshake()) return Finished(Outcome::kClosed);
    ML_LOGI("Noise session established");
    if (!OpenControlStream() || !SendRegister()) return Outcome::kClosed;

    bool heartbeat_sent = false;
    uint64_t last_heartbeat = 0;
    uint64_t last_ping = 0;
    while (!done_) {
      if (ShouldStop()) break;
      if (!PumpRequest()) return Finished(Outcome::kClosed);
      if (!PumpStreams()) return Finished(Outcome::kClosed);

      WsEvent ev;
      Rx rx = Next(kPollMs, ev);
      if (rx == Rx::kDead) return Finished(Outcome::kClosed);
      if (rx == Rx::kEvent && ev.kind == WsEvent::kBinary) OnBinary(ev.size);
      if (done_) break;
      // 加密失败会让 Noise 会话永久失效；WebSocket ping 仍可能成功，所以每轮查一次。
      if (!ns_.isEstablished()) {
        ML_LOGW("Noise session broke; reconnecting");
        Note(MUSE_LINK_DISC_NOISE_ERROR);
        close_out_ = 1002;
        return Outcome::kClosed;
      }

      uint64_t now = p_.NowMs();
      if (now - last_rx_ >= kRxIdleTimeoutMs) {
        ML_LOGW("nothing received for %us; reconnecting", (unsigned)((now - last_rx_) / 1000));
        Note(MUSE_LINK_DISC_RX_IDLE);
        return Outcome::kClosed;
      }
      if (heartbeat_enabled_ && (!heartbeat_sent || now - last_heartbeat >= kHeartbeatMs)) {
        static const char kHeartbeat[] = "{\"method\":\"link.heartbeat\"}";
        if (!SendControl(kHeartbeat, sizeof(kHeartbeat) - 1)) return Outcome::kClosed;
        heartbeat_sent = true;
        last_heartbeat = now;
      }
      // 保活：自己这么久没发过东西，或这么久没收到东西（pong 能证明下行还通）。
      bool tx_idle = now - last_tx_ >= kKeepaliveMs;
      bool rx_idle = now - last_rx_ >= kKeepaliveMs && now - last_ping >= kKeepaliveMs;
      if (tx_idle || rx_idle) {
        if (!WsSend(kWsPing, 0)) return Outcome::kClosed;
        last_ping = now;
      }
    }
    return outcome_;
  }

  Platform& p_;
  const SessionParams& sp_;
  ClientSession ns_;
  Conn* conn_ = nullptr;
  WsDecoder dec_;
  ControlDecoder control_;

  uint8_t* tx_ = nullptr;       // 帧头余量 + 出站 WebSocket 负载
  uint8_t* out_svc_ = nullptr;  // 出站 service 帧 scratch
  uint8_t* out_env_ = nullptr;  // 出站请求信封；Flush() 完成前不能动
  uint8_t* chunk_ = nullptr;    // 控制消息切块
  uint8_t* rx_ = nullptr;       // 从连接读到的原始字节
  uint8_t* msg_ = nullptr;      // 一条入站 WebSocket 消息（密文）
  uint8_t* plain_ = nullptr;    // 解密后的传输帧；单帧消息的视图指向这里
  uint8_t* reasm_ = nullptr;    // 多帧消息重组；多帧消息的视图指向这里
  size_t rx_pos_ = 0;
  size_t rx_len_ = 0;

  char register_id_[37] = {};
  uint64_t registered_at_ = 0;
  bool heartbeat_enabled_ = false;
  uint64_t last_rx_ = 0;
  uint64_t last_tx_ = 0;
  int64_t next_stream_ = kRequestStreamBase;
  int64_t req_stream_ = 0;
  ServiceType req_service_ = ServiceType::Daemon;
  bool done_ = false;
  Outcome outcome_ = Outcome::kClosed;

  // 诊断
  muse_link_disconnect_t disc_ = {};
  bool ws_open_ = false;          // 已升级成 WebSocket（可以发关闭帧）
  uint16_t close_out_ = 1000;     // 结束时发给对端的关闭码
  size_t sending_bytes_ = 0;      // 正在发的请求 body / 控制消息大小
  size_t last_req_bytes_ = 0;
  uint64_t last_req_at_ = 0;
  size_t max_tx_frame_ = 0;       // 本次连接发出的最大 WebSocket 帧负载
};

}  // namespace

SessionResult RunSession(Platform& platform, const SessionParams& params) {
  // 会话对象（含 Noise 状态）放堆上，不占任务栈。
  Session* session = new (std::nothrow) Session(platform, params);
  if (!session) return SessionResult();
  SessionResult result = session->Run();
  delete session;
  return result;
}

}  // namespace ml
