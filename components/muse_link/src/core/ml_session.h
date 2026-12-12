/*
 * 一次会话：WebSocket 升级 → Noise XX 握手 → 控制流 → link.register → 应答 link.invoke。
 * 不依赖 ESP-IDF，I/O 经 ml::Platform。
 * 协议参考 muse-gadget-sdk（Apache-2.0）：linux/src/musegadget/link_client.py、
 * esp32/main/noise_control.cpp。独立实现。SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

#include "ml_platform.h"
#include "ml_proto.h"
#include "muse_link.h"

namespace ml {

enum class Outcome : uint8_t {
  kClosed,        // 连接结束，正常重连
  kAuthRejected,  // 升级握手 401：VM token 被拒，重新 fetch_vms
  kForbidden,     // 升级握手 403、控制流 403 或注册被拒
  kUnpaired,      // Muse 移除了本设备
  kStopped,       // muse_link_stop()
  kKicked,        // muse_link_kick()
};

// muse_link_request() 的单个请求槽，调用方任务与会话任务共用，全部字段受 mu 保护。
struct RequestSlot {
  enum State : uint8_t {
    kIdle,
    kPending,  // 调用方已填好，等会话取走
    kSending,  // 会话正在发（正在读调用方的 body）
    kWaiting,  // 已发出，等响应（会话会往调用方的 resp 里写）
    kCancel,   // 调用方已超时离开，会话要给这条流发 Reset
    kDone,     // 结果已就绪，等调用方取走
  };
  std::mutex mu;
  State state = kIdle;
  bool ready = false;      // 当前有已注册的会话
  bool abandoned = false;  // 调用方在 kSending 期间超时
  const muse_link_request_t* req = nullptr;
  char* resp = nullptr;
  size_t resp_cap = 0;
  size_t resp_len = 0;
  int status = 0;
  muse_link_err_t result = MUSE_LINK_OK;

  void Finish(muse_link_err_t r) {  // 调用时已持锁
    result = r;
    state = kDone;
  }
  // 会话结束：让在途的请求失败。
  void EndSession();
};

// 会话向服务循环要的东西。
class SessionHost {
 public:
  virtual ~SessionHost() = default;
  enum Control : uint8_t { kContinue, kStop, kKick };
  virtual Control PollControl() = 0;
  virtual void OnRegistered() = 0;
  virtual void OnInvoke() = 0;
};

struct SessionParams {
  Endpoint endpoint;
  std::string vm_id;
  std::string vm_token;  // 绝不能进日志
  const muse_link_config_t* cfg = nullptr;
  RequestSlot* slot = nullptr;
  SessionHost* host = nullptr;
};

struct SessionResult {
  Outcome outcome = Outcome::kClosed;
  uint64_t registered_ms = 0;  // 注册成功持续了多久；没注册成为 0
};

SessionResult RunSession(Platform& platform, const SessionParams& params);

// ---- 时间参数（心跳与静默阈值照 esp32/main/noise_control.cpp） ------------------
constexpr int kConnectTimeoutMs = 15000;
constexpr int kWsFrameTimeoutMs = 15000;         // 升级响应、握手 msg2 的等待上限
constexpr int kPollMs = 200;                     // 主循环等数据的最长时间
constexpr uint32_t kKeepaliveMs = 60000;         // 这么久没发/没收就发 WebSocket ping
constexpr uint32_t kRxIdleTimeoutMs = 150000;    // 这么久什么都没收到就重连
constexpr uint64_t kHeartbeatMs = 86400000ULL;   // link.heartbeat：注册后发一次，此后每 24 小时

// ---- 缓冲尺寸 -----------------------------------------------------------------
constexpr size_t kBodyChunkMax = 8192;           // 出站 body 每块上限
constexpr size_t kOutScratch = 12288;            // 出站 service 帧 / 信封的 scratch
constexpr size_t kRxRaw = 4096;                  // 每次从连接读的块；也是升级响应头的上限
constexpr size_t kWsMessageMax = 66 * 1024;      // 一条入站 WebSocket 消息（Noise 传输帧 ≤ 65535）
constexpr size_t kReassemblyMax = 260 * 1024;    // 跨多个传输帧的 service 消息重组
constexpr size_t kMaxHeaders = 24;

}  // namespace ml
