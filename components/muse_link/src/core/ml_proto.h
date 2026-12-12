/*
 * muse_link 的纯逻辑部分：控制流拆包、link.register 生成、配置校验、
 * fetch_vms 解析与 VM 选择、token 刷新响应解析、地址解析。不做 I/O。
 *
 * 协议参考 muse-gadget-sdk（Apache-2.0）：linux/src/musegadget/link_client.py、
 * muse_api.py、service.py，protocols/DEVICE.md。SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "muse_link.h"

namespace ml {

// ---- 控制流：小端 u32 长度 + JSON --------------------------------------------

constexpr size_t kMaxInboundControlMessage = 256 * 1024;  // 超过的消息整条跳过
constexpr size_t kMaxOutboundControlMessage = 256 * 1024; // VM 对设备消息的上限（含长度前缀）

// 把控制流的 body 字节拆成一条条消息。一条消息可以跨多个 body chunk，
// 一个 chunk 里也可以有多条消息。长度为 0 的是保活，直接丢弃。
class ControlDecoder {
 public:
  // 返回 false 表示调用方不想再收后面的消息（会话要结束了）。
  typedef bool (*MessageFn)(void* ctx, const char* json, size_t len);

  explicit ControlDecoder(size_t max_message = kMaxInboundControlMessage) : max_(max_message) {}
  ~ControlDecoder();
  ControlDecoder(const ControlDecoder&) = delete;
  ControlDecoder& operator=(const ControlDecoder&) = delete;

  // 内存不足时返回 false；fn 返回 false 时停止并返回 true。
  bool Feed(const uint8_t* data, size_t len, MessageFn fn, void* ctx);
  size_t skipped() const { return skipped_; }  // 因过大被跳过的消息数

 private:
  size_t max_;
  uint8_t hdr_[4] = {};
  size_t hdr_have_ = 0;
  uint32_t need_ = 0;
  size_t body_have_ = 0;
  size_t skip_ = 0;
  size_t skipped_ = 0;
  uint8_t* buf_ = nullptr;
  size_t buf_cap_ = 0;
};

// ---- 配置校验与 link.register -------------------------------------------------

// 检查配置。有问题时返回 false 并把原因（英文，给日志）写进 why。
bool CheckConfig(const muse_link_config_t& cfg, std::string& why);

// 生成 link.register 的 JSON 文本（不含长度前缀）。失败（内存不足或命令的
// required/optional 不是 JSON 对象）时返回空串并写 why。
std::string BuildRegister(const muse_link_config_t& cfg, const char* request_id, std::string& why);

// 36 字符的 UUIDv4 文本，random16 由调用方提供。
void FormatUuid(const uint8_t random16[16], char out[37]);

// 把控制字符换成 '?'，命令名进日志前用。
std::string Printable(const char* text, size_t max_len = 64);

// ---- fetch_vms 与 VM 选择 ------------------------------------------------------

struct Vm {
  std::string url;
  std::string auth_token;  // 绝不能进日志
  std::string name;
  std::string id;
  bool is_default = false;
};

// 解析 fetch_vms 的响应体。格式不对或带错误字段时返回 false。
bool ParseVmList(const char* body, size_t len, std::vector<Vm>& out);

// 会话里用来指名 VM 的 id：vm_id，否则取 vm_url 主机名的第一段（只含字母、数字、连字符）。
// VM 的名字永远不是 id。取不到返回空串。
std::string VmSessionId(const Vm& vm);

// 选 VM：配对时指定的（仍在列表里时）→ 账号默认的 → 第一个。空列表返回 nullptr。
const Vm* SelectVm(const std::vector<Vm>& vms, const char* preferred_vm_id);

// ---- token 刷新 ---------------------------------------------------------------

// refresh token 可能已带 "hatch_refresh:" 前缀；取最后一个冒号之后的部分再拼头。
std::string RefreshAuthorization(const char* refresh_token);
// {"device_id":..,"sdk_token":..}
std::string RefreshBody(const char* device_id, const char* sdk_token);
// 响应可能包在 "payload" 里。两个 token 都有且放得进缓冲才算成功。
bool ParseTokenPair(const char* body, size_t len, std::string& access, std::string& refresh);

// ---- 地址 ---------------------------------------------------------------------

struct Endpoint {
  bool tls = true;
  std::string host;
  int port = 443;
  std::string HostHeader() const;  // host 或 host:port（非默认端口时）
};

// API 根地址：https://host[:port][/前缀]，返回去掉结尾斜杠的完整 URL。
// 明文 http:// 只有 allow_insecure 时才接受。
bool ParseApiUrl(const char* url, bool allow_insecure, std::string& root, std::string& why);

// Noise 端点：host、host:port、wss://host[:port]；ws:// 只有 allow_insecure 时才接受。
bool ParseNoiseHost(const char* text, bool allow_insecure, Endpoint& out, std::string& why);

// ---- 重连退避（service.py 的 Backoff） -----------------------------------------

struct Backoff {
  uint32_t failures = 0;
  uint32_t floor_ms = 0;
  uint32_t NextDelayMs();
  void Reset() {
    failures = 0;
    floor_ms = 0;
  }
};

constexpr uint32_t kBackoffBaseMs = 2000;
constexpr uint32_t kBackoffMaxMs = 60000;
constexpr uint32_t kAuthBackoffMinMs = 15000;
constexpr uint32_t kHealthySessionMs = 30000;
constexpr uint32_t kHealthyReconnectMs = 1000;
constexpr uint32_t kUnpairedPollMs = 30000;
constexpr int64_t kTokenRefreshAgeS = 3 * 3600;  // access token 约 4 小时有效，第 3 小时轮换
constexpr uint32_t kTokenRetryMs = 300000;

}  // namespace ml
