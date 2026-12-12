/*
 * 最小 WebSocket 客户端编解码，见 ml_ws.h。
 * 升级请求的构造与状态码判定移植自 muse-gadget-sdk（Apache-2.0）
 * esp32/main/noise_upgrade.h。SPDX-License-Identifier: Apache-2.0
 */
#include "ml_ws.h"

#include <cstdio>
#include <cstring>

namespace ml {

void WsMakeKey(const uint8_t r[16], char out[25]) {
  static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t o = 0;
  for (size_t i = 0; i < 15; i += 3) {
    uint32_t v = (uint32_t(r[i]) << 16) | (uint32_t(r[i + 1]) << 8) | r[i + 2];
    out[o++] = kB64[v >> 18];
    out[o++] = kB64[(v >> 12) & 63];
    out[o++] = kB64[(v >> 6) & 63];
    out[o++] = kB64[v & 63];
  }
  uint32_t v = uint32_t(r[15]) << 16;
  out[o++] = kB64[v >> 18];
  out[o++] = kB64[(v >> 12) & 63];
  out[o++] = '=';
  out[o++] = '=';
  out[o] = '\0';
}

// 与 JavaScript 的 encodeURIComponent 保留同一组字符：vm_id 来自 fetch_vms，
// 不转义的话其中的 & ? # 会变成查询串的结构。
static int QueryEscape(const char* in, char* out, size_t cap) {
  static const char kHex[] = "0123456789ABCDEF";
  size_t w = 0;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(in); *p; p++) {
    unsigned char c = *p;
    bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                std::strchr("-_.!~*'()", c) != nullptr;
    if (keep) {
      if (w + 1 >= cap) return -1;
      out[w++] = static_cast<char>(c);
    } else {
      if (w + 3 >= cap) return -1;
      out[w++] = '%';
      out[w++] = kHex[c >> 4];
      out[w++] = kHex[c & 0x0F];
    }
  }
  out[w] = '\0';
  return static_cast<int>(w);
}

int WsBuildUpgrade(const char* path, const char* vm_id, const char* host_header,
                   const char* token, const char* key, char* out, size_t cap) {
  if (!path || !vm_id || !host_header || !token || !key || !out) return -1;
  if (!*vm_id || !*token || !*host_header) return -1;
  if (std::strpbrk(token, "\r\n") || std::strpbrk(vm_id, "\r\n") ||
      std::strpbrk(host_header, "\r\n")) {
    return -1;
  }
  char vm_enc[3 * 128 + 1];
  if (QueryEscape(vm_id, vm_enc, sizeof(vm_enc)) < 0) return -1;
  int n = std::snprintf(out, cap,
                        "GET %s?vm_id=%s HTTP/1.1\r\n"
                        "Host: %s\r\n"
                        "Authorization: Bearer %s\r\n"
                        "Upgrade: websocket\r\n"
                        "Connection: Upgrade\r\n"
                        "Sec-WebSocket-Version: 13\r\n"
                        "Sec-WebSocket-Key: %s\r\n"
                        "\r\n",
                        path, vm_enc, host_header, token, key);
  if (n < 0 || static_cast<size_t>(n) >= cap) return -1;
  return n;
}

int WsHttpStatus(const char* h, size_t have) {
  if (!h || have < 12 || std::memcmp(h, "HTTP/", 5) != 0) return -1;
  const char* s = h + 9;
  for (int i = 0; i < 3; i++) {
    if (s[i] < '0' || s[i] > '9') return -1;
  }
  return (s[0] - '0') * 100 + (s[1] - '0') * 10 + (s[2] - '0');
}

size_t WsFindHeadEnd(const char* h, size_t have) {
  for (size_t i = 0; i + 3 < have; i++) {
    if (h[i] == '\r' && h[i + 1] == '\n' && h[i + 2] == '\r' && h[i + 3] == '\n') return i + 4;
  }
  return 0;
}

size_t WsEncodeHeader(uint8_t opcode, size_t len, const uint8_t mask[4], uint8_t* out) {
  size_t n = 0;
  out[n++] = 0x80 | (opcode & 0x0F);
  if (len < 126) {
    out[n++] = 0x80 | static_cast<uint8_t>(len);
  } else if (len <= 0xFFFF) {
    out[n++] = 0x80 | 126;
    out[n++] = static_cast<uint8_t>(len >> 8);
    out[n++] = static_cast<uint8_t>(len);
  } else {
    out[n++] = 0x80 | 127;
    uint64_t l = len;
    for (int shift = 56; shift >= 0; shift -= 8) out[n++] = static_cast<uint8_t>(l >> shift);
  }
  std::memcpy(out + n, mask, 4);
  return n + 4;
}

void WsMask(uint8_t* data, size_t len, const uint8_t mask[4]) {
  for (size_t i = 0; i < len; i++) data[i] ^= mask[i & 3];
}

void WsDecoder::Reset(uint8_t* message_buf, size_t message_cap) {
  *this = WsDecoder();
  msg_ = message_buf;
  cap_ = message_cap;
}

size_t WsDecoder::Feed(const uint8_t* data, size_t len, WsEvent& ev) {
  ev = WsEvent();
  if (dead_) {
    ev.kind = WsEvent::kError;
    return 0;
  }
  auto fail = [&](size_t used) {
    dead_ = true;
    ev.kind = WsEvent::kError;
    return used;
  };
  size_t used = 0;
  while (used < len) {
    if (!in_payload_) {
      hdr_[hdr_have_++] = data[used++];
      if (hdr_have_ == 2) {
        // 服务端发来的帧不得带掩码（RFC 6455 §5.1）；保留位没协商扩展时必须为 0。
        if ((hdr_[1] & 0x80) || (hdr_[0] & 0x70)) return fail(used);
        uint8_t len7 = hdr_[1] & 0x7F;
        hdr_need_ = 2 + (len7 == 126 ? 2 : len7 == 127 ? 8 : 0);
      }
      if (hdr_have_ < 2 || hdr_have_ < hdr_need_) continue;

      fin_ = (hdr_[0] & 0x80) != 0;
      opcode_ = hdr_[0] & 0x0F;
      uint8_t len7 = hdr_[1] & 0x7F;
      uint64_t plen = len7;
      if (len7 == 126) {
        plen = (uint64_t(hdr_[2]) << 8) | hdr_[3];
      } else if (len7 == 127) {
        plen = 0;
        for (int i = 0; i < 8; i++) plen = (plen << 8) | hdr_[2 + i];
        if (plen >> 63) return fail(used);
      }
      if (opcode_ & 0x8) {
        // 控制帧：不可分片，负载 ≤ 125，可以夹在一条分片消息中间。
        if (!fin_ || plen > kWsMaxControl) return fail(used);
        if (opcode_ != kWsClose && opcode_ != kWsPing && opcode_ != kWsPong) return fail(used);
        ctrl_len_ = 0;
      } else if (opcode_ == kWsText || opcode_ == kWsBinary) {
        if (msg_active_) return fail(used);  // 上一条消息还没结束
        msg_active_ = true;
        msg_overflow_ = false;
        msg_opcode_ = opcode_;
        msg_len_ = 0;
      } else if (opcode_ == kWsContinuation) {
        if (!msg_active_) return fail(used);
      } else {
        return fail(used);
      }
      remain_ = plen;
      in_payload_ = true;
      if (remain_ == 0) {
        FinishFrame(ev);
        if (ev.kind != WsEvent::kNone) return used;
      }
      continue;
    }

    size_t take = len - used;
    if (take > remain_) take = static_cast<size_t>(remain_);
    if (opcode_ & 0x8) {
      std::memcpy(ctrl_ + ctrl_len_, data + used, take);
      ctrl_len_ += take;
    } else if (!msg_overflow_) {
      if (take > cap_ - msg_len_) {
        msg_overflow_ = true;  // 放不下：丢弃这条消息的内容，但继续把它读完
      } else {
        std::memcpy(msg_ + msg_len_, data + used, take);
        msg_len_ += take;
      }
    }
    used += take;
    remain_ -= take;
    if (remain_ == 0) {
      FinishFrame(ev);
      if (ev.kind != WsEvent::kNone) return used;
    }
  }
  return used;
}

void WsDecoder::FinishFrame(WsEvent& ev) {
  in_payload_ = false;
  hdr_have_ = 0;
  hdr_need_ = 2;
  if (opcode_ == kWsClose) {
    ev.kind = WsEvent::kClose;
    ev.close_code = ctrl_len_ >= 2 ? static_cast<uint16_t>((ctrl_[0] << 8) | ctrl_[1]) : 1005;
    dead_ = true;
  } else if (opcode_ == kWsPing) {
    ev.kind = WsEvent::kPing;
    ev.size = ctrl_len_;
  } else if (opcode_ == kWsPong) {
    ev.kind = WsEvent::kPong;
    ev.size = ctrl_len_;
  } else if (fin_) {
    msg_active_ = false;
    ev.kind = msg_overflow_ ? WsEvent::kTooLarge
                            : (msg_opcode_ == kWsBinary ? WsEvent::kBinary : WsEvent::kText);
    ev.size = msg_overflow_ ? 0 : msg_len_;
  }
}

}  // namespace ml
