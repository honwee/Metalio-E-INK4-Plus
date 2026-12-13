/*
 * muse_link 核心与平台之间的接口。核心（src/core）不依赖 ESP-IDF，
 * 设备端由 src/port/ml_platform_esp.cpp 实现，主机自测由 test/host 实现。
 * 协议参考 muse-gadget-sdk（Apache-2.0）。SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include <xplat/noise/core/CryptoBackend.h>

namespace ml {

// 一条字节流连接（TLS 或调试用明文 TCP）。
class Conn {
 public:
  virtual ~Conn() = default;
  // >0：读到的字节数；0：超时；<0：对端关闭或出错。
  virtual int Read(uint8_t* buf, size_t cap, int timeout_ms) = 0;
  virtual bool WriteAll(const uint8_t* buf, size_t len) = 0;

  // 最近一次 Read 返回 <0 或 WriteAll 返回 false 的细节（诊断用）。
  struct Failure {
    bool eof = false;   // 对端正常关闭（TCP FIN / TLS close_notify）
    int rc = 0;         // 底层返回值（esp-tls/mbedTLS 错误码、recv/send 的返回值）
    int sys_errno = 0;  // socket 的 errno（拿不到时为 0）
  };
  virtual Failure LastFailure() const { return Failure(); }
};

struct HttpRequest {
  const char* method = "GET";
  std::string url;
  std::string authorization;  // 整个 Authorization 头的值；绝不能进日志
  std::string user_agent;
  std::string body;           // 非空时按 application/json 发送
};

struct HttpResponse {
  int status = 0;
  std::string body;
};

class Platform {
 public:
  virtual ~Platform() = default;
  // 失败返回 nullptr。tls=false 只在调试明文模式下出现。
  virtual Conn* Connect(const char* host, int port, bool tls, int timeout_ms) = 0;
  // 发一个 HTTP(S) 请求，不跟随重定向。拿到响应返回 true（无论状态码），传输失败返回 false。
  virtual bool Http(const HttpRequest& req, size_t max_body, HttpResponse& out) = 0;
  virtual uint64_t NowMs() = 0;      // 单调时钟
  virtual int64_t UnixTime() = 0;    // 墙上时间（秒）；没对过时返回 0
  virtual void SleepMs(uint32_t ms) = 0;
  virtual void Random(void* out, size_t n) = 0;  // 非安全用途（WebSocket 掩码、请求 ID）
  virtual void* AllocBig(size_t n) = 0;          // 大缓冲，设备上优先 PSRAM
  virtual void FreeBig(void* p) = 0;
  virtual uintptr_t ThreadId() = 0;
  virtual musegadgets::noise::core::CryptoBackend& Crypto() = 0;
};

// 由平台实现提供。
Platform& GetPlatform();

}  // namespace ml

// ---- 日志：任何 token 都不许进日志，最多打长度 ------------------------------
#ifdef ESP_PLATFORM
#include "esp_log.h"
#define ML_LOGE(fmt, ...) ESP_LOGE("muse_link", fmt, ##__VA_ARGS__)
#define ML_LOGW(fmt, ...) ESP_LOGW("muse_link", fmt, ##__VA_ARGS__)
#define ML_LOGI(fmt, ...) ESP_LOGI("muse_link", fmt, ##__VA_ARGS__)
#define ML_LOGD(fmt, ...) ESP_LOGD("muse_link", fmt, ##__VA_ARGS__)
#else
#include <cstdio>
#define ML_LOGE(fmt, ...) std::fprintf(stderr, "E muse_link: " fmt "\n", ##__VA_ARGS__)
#define ML_LOGW(fmt, ...) std::fprintf(stderr, "W muse_link: " fmt "\n", ##__VA_ARGS__)
#define ML_LOGI(fmt, ...) std::fprintf(stderr, "I muse_link: " fmt "\n", ##__VA_ARGS__)
#define ML_LOGD(fmt, ...) do { } while (0)
#endif

// 调试明文模式：设备上由 Kconfig MUSE_LINK_DEV_INSECURE 打开，主机自测由编译参数打开。
#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#if CONFIG_MUSE_LINK_DEV_INSECURE
#define ML_DEV_INSECURE 1
#endif
#endif
#ifndef ML_DEV_INSECURE
#define ML_DEV_INSECURE 0
#endif
