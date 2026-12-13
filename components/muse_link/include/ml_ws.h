/*
 * 最小 WebSocket 客户端编解码（RFC 6455）：升级请求、帧头、掩码、增量解帧。
 * 纯逻辑，不做 I/O。放在公开头文件目录，供 main/business/vowifi（远程 SIM 执行器）复用编解码。
 *
 * 升级请求的构造与状态码判定移植自 muse-gadget-sdk（Apache-2.0）
 * esp32/main/noise_upgrade.h；其余为独立实现。SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace ml {

constexpr size_t kWsMaxHeader = 14;    // 2 + 8 字节长度 + 4 字节掩码
constexpr size_t kWsMaxControl = 125;  // 控制帧负载上限

enum WsOpcode : uint8_t {
  kWsContinuation = 0x0,
  kWsText = 0x1,
  kWsBinary = 0x2,
  kWsClose = 0x8,
  kWsPing = 0x9,
  kWsPong = 0xA,
};

// 把 16 字节随机数编码成 Sec-WebSocket-Key（24 字符 + 结尾 0）。
void WsMakeKey(const uint8_t random16[16], char out[25]);

// 生成升级请求。vm_id 按 encodeURIComponent 规则转义后放进查询串，
// token 原样放进 Authorization 头。任何一项含 CR/LF、为空或放不下时返回 -1。
int WsBuildUpgrade(const char* path, const char* vm_id, const char* host_header,
                   const char* token, const char* key, char* out, size_t cap);

// 从响应头里取 3 位状态码；不是 HTTP 响应或数据不够时返回 -1。
int WsHttpStatus(const char* head, size_t have);

// 在 head[0..have) 里找 "\r\n\r\n"，返回其后的偏移；没找到返回 0。
size_t WsFindHeadEnd(const char* head, size_t have);

// 写一个带掩码的客户端帧头（FIN=1），返回头长度（≤ kWsMaxHeader）。
size_t WsEncodeHeader(uint8_t opcode, size_t payload_len, const uint8_t mask[4], uint8_t* out);

// 原地加/去掩码。
void WsMask(uint8_t* data, size_t len, const uint8_t mask[4]);

struct WsEvent {
  enum Kind : uint8_t {
    kNone,      // 数据用完了，还没凑出一个事件
    kBinary,    // 一条完整的二进制消息（已合并分片），在消息缓冲里，长度为 size
    kText,      // 一条文本消息（调用方忽略）
    kPing,      // 负载在 control()，长度为 size
    kPong,
    kClose,     // close_code 为对端给的关闭码（没给为 1005）
    kTooLarge,  // 一条数据消息超过了消息缓冲，内容已丢弃
    kError,     // 协议错误，连接不能再用
  };
  Kind kind = kNone;
  size_t size = 0;
  uint16_t close_code = 0;
};

// 增量解帧器：把收到的字节喂进来，每凑出一个事件就返回。
class WsDecoder {
 public:
  WsDecoder() = default;
  void Reset(uint8_t* message_buf, size_t message_cap);
  // 消费 data 的前若干字节，返回消费的字节数。ev.kind != kNone 时调用方先处理事件，
  // 再把剩下的字节继续喂进来。
  size_t Feed(const uint8_t* data, size_t len, WsEvent& ev);
  const uint8_t* control() const { return ctrl_; }
  // 最近一个关闭帧里关闭码之后的原因文本（UTF-8，不以 0 结尾）；没有时 len = 0。
  const uint8_t* close_reason(size_t& len) const {
    len = opcode_ == kWsClose && ctrl_len_ > 2 ? ctrl_len_ - 2 : 0;
    return ctrl_ + 2;
  }

 private:
  void FinishFrame(WsEvent& ev);

  uint8_t* msg_ = nullptr;
  size_t cap_ = 0;
  uint8_t ctrl_[kWsMaxControl] = {};
  uint8_t hdr_[kWsMaxHeader] = {};
  size_t hdr_have_ = 0;
  size_t hdr_need_ = 2;
  bool in_payload_ = false;
  bool dead_ = false;
  uint64_t remain_ = 0;
  uint8_t opcode_ = 0;
  bool fin_ = false;
  size_t ctrl_len_ = 0;
  size_t msg_len_ = 0;
  bool msg_active_ = false;
  bool msg_overflow_ = false;
  uint8_t msg_opcode_ = 0;
};

}  // namespace ml
