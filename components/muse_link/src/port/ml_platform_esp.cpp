/*
 * muse_link 的 ESP-IDF 平台实现：esp_tls 连接、esp_http_client 请求、时钟、PSRAM 分配。
 * 协议参考 muse-gadget-sdk（Apache-2.0）。SPDX-License-Identifier: Apache-2.0
 */
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <new>

#include <xplat/noise/core/PsaCryptoBackend.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "ml_platform.h"

namespace ml {
namespace {

constexpr int kIoTimeoutS = 15;  // 单次读/写卡住的上限

class EspConn : public Conn {
 public:
  EspConn(esp_tls_t* tls, int fd) : tls_(tls), fd_(fd) {}
  ~EspConn() override { esp_tls_conn_destroy(tls_); }

  int Read(uint8_t* buf, size_t cap, int timeout_ms) override {
    // TLS 层里可能还有已解密、没被取走的数据，这时 select 不会再报可读。
    if (esp_tls_get_bytes_avail(tls_) <= 0) {
      fd_set readable;
      FD_ZERO(&readable);
      FD_SET(fd_, &readable);
      struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
      int ready = lwip_select(fd_ + 1, &readable, nullptr, nullptr, &tv);
      if (ready == 0) return 0;
      if (ready < 0) {
        NoteFailure(false, ready, errno);
        return -1;
      }
    }
    errno = 0;
    ssize_t n = esp_tls_conn_read(tls_, buf, cap);
    const int err = errno;
    if (n > 0) return static_cast<int>(n);
    // 只到了半条 TLS 记录：下次再读。
    if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) return 0;
    if (n < 0 && fd_is_plain_ && (err == EAGAIN || err == EWOULDBLOCK)) return 0;
    // 0：对端正常关闭（TCP FIN 或 TLS close_notify）；<0：mbedTLS / socket 错误
    NoteFailure(n == 0, static_cast<int>(n), err);
    return -1;
  }

  bool WriteAll(const uint8_t* buf, size_t len) override {
    size_t off = 0;
    int stalls = 0;
    while (off < len) {
      errno = 0;
      ssize_t n = esp_tls_conn_write(tls_, buf + off, len - off);
      if (n > 0) {
        off += static_cast<size_t>(n);
        stalls = 0;
      } else if ((n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) && ++stalls < 2) {
        continue;  // 发送超时（SO_SNDTIMEO）一次还可以再试，两次就放弃
      } else {
        NoteFailure(false, static_cast<int>(n), errno);
        return false;
      }
    }
    return true;
  }

  Failure LastFailure() const override { return failure_; }

  void set_plain(bool plain) { fd_is_plain_ = plain; }

 private:
  // errno 被 mbedTLS 吞掉时（返回的是 MBEDTLS_ERR_NET_*），再看一眼 socket 自己记的错误。
  void NoteFailure(bool eof, int rc, int err) {
    failure_.eof = eof;
    failure_.rc = rc;
    if (err == 0) {
      int so_error = 0;
      socklen_t len = sizeof(so_error);
      if (lwip_getsockopt(fd_, SOL_SOCKET, SO_ERROR, &so_error, &len) == 0) err = so_error;
    }
    failure_.sys_errno = err;
  }

  esp_tls_t* tls_;
  int fd_;
  bool fd_is_plain_ = false;
  Failure failure_;
};

class EspPlatform : public Platform {
 public:
  Conn* Connect(const char* host, int port, bool tls, int timeout_ms) override {
#if !ML_DEV_INSECURE
    if (!tls) return nullptr;
#endif
    esp_tls_cfg_t cfg = {};
    cfg.timeout_ms = timeout_ms;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.is_plain_tcp = !tls;
    esp_tls_t* handle = esp_tls_init();
    if (!handle) return nullptr;
    if (esp_tls_conn_new_sync(host, std::strlen(host), port, &cfg, handle) != 1) {
      esp_tls_conn_destroy(handle);
      return nullptr;
    }
    int fd = -1;
    if (esp_tls_get_conn_sockfd(handle, &fd) != ESP_OK || fd < 0) {
      esp_tls_conn_destroy(handle);
      return nullptr;
    }
    struct timeval tv = {kIoTimeoutS, 0};
    lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    EspConn* conn = new (std::nothrow) EspConn(handle, fd);
    if (!conn) {
      esp_tls_conn_destroy(handle);
      return nullptr;
    }
    conn->set_plain(!tls);
    return conn;
  }

  bool Http(const HttpRequest& req, size_t max_body, HttpResponse& out) override {
#if !ML_DEV_INSECURE
    if (req.url.compare(0, 8, "https://") != 0) return false;
#endif
    esp_http_client_config_t cfg = {};
    cfg.url = req.url.c_str();
    cfg.timeout_ms = kIoTimeoutS * 1000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.disable_auto_redirect = true;  // 带 token 的请求不跟随重定向
    cfg.user_agent = req.user_agent.c_str();
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 4096;  // Authorization 头里的 token 可能有 1~2 KB
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;
    bool post = std::strcmp(req.method, "POST") == 0;
    esp_http_client_set_method(client, post ? HTTP_METHOD_POST : HTTP_METHOD_GET);
    bool ok = esp_http_client_set_header(client, "Authorization", req.authorization.c_str()) == ESP_OK;
    esp_http_client_set_header(client, "X-API-Version", "1.0.0");
    if (!req.body.empty()) esp_http_client_set_header(client, "Content-Type", "application/json");
    ok = ok && esp_http_client_open(client, req.body.size()) == ESP_OK;
    if (ok && !req.body.empty()) {
      ok = esp_http_client_write(client, req.body.data(), req.body.size()) ==
           static_cast<int>(req.body.size());
    }
    ok = ok && esp_http_client_fetch_headers(client) >= 0;
    if (ok) {
      out.status = esp_http_client_get_status_code(client);
      out.body.clear();
      char chunk[512];
      for (;;) {
        int n = esp_http_client_read(client, chunk, sizeof(chunk));
        if (n < 0) ok = false;
        if (n <= 0) break;
        if (out.body.size() + n > max_body) {
          ok = false;
          break;
        }
        out.body.append(chunk, n);
      }
      // 非 2xx 的响应体读不全也无妨，状态码已经够用。
      if (!ok && (out.status < 200 || out.status > 299)) ok = true;
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return ok && out.status > 0;
  }

  uint64_t NowMs() override { return static_cast<uint64_t>(esp_timer_get_time() / 1000); }
  int64_t UnixTime() override { return static_cast<int64_t>(time(nullptr)); }
  void SleepMs(uint32_t ms) override { vTaskDelay(pdMS_TO_TICKS(ms) ? pdMS_TO_TICKS(ms) : 1); }
  void Random(void* out, size_t n) override { esp_fill_random(out, n); }

  void* AllocBig(size_t n) override {
    void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : std::malloc(n);
  }
  void FreeBig(void* p) override { std::free(p); }

  uintptr_t ThreadId() override {
    return reinterpret_cast<uintptr_t>(xTaskGetCurrentTaskHandle());
  }

  musegadgets::noise::core::CryptoBackend& Crypto() override { return crypto_; }

 private:
  musegadgets::noise::core::PsaCryptoBackend crypto_;
};

}  // namespace

Platform& GetPlatform() {
  static EspPlatform platform;
  return platform;
}

}  // namespace ml
