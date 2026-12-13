/*
 * muse_link 主机自测用的平台实现：POSIX socket（只支持明文，连 tools/muse/fake_vm.py）、
 * 极简 HTTP/1.1 客户端、mbedTLS 加密后端。只用于测试，不进固件。
 * SPDX-License-Identifier: Apache-2.0
 */
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <random>

#include <xplat/noise/core/MbedtlsCryptoBackend.h>

#include "ml_platform.h"

namespace ml {
namespace {

int Dial(const char* host, int port) {
  struct addrinfo hints = {};
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* list = nullptr;
  if (getaddrinfo(host, std::to_string(port).c_str(), &hints, &list) != 0) return -1;
  int fd = -1;
  for (struct addrinfo* a = list; a && fd < 0; a = a->ai_next) {
    fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
    if (fd >= 0 && connect(fd, a->ai_addr, a->ai_addrlen) != 0) {
      close(fd);
      fd = -1;
    }
  }
  freeaddrinfo(list);
  if (fd >= 0) {
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
  }
  return fd;
}

bool SendAll(int fd, const void* data, size_t len) {
  const char* p = static_cast<const char*>(data);
  while (len > 0) {
    ssize_t n = send(fd, p, len, 0);
    if (n <= 0) return false;
    p += n;
    len -= static_cast<size_t>(n);
  }
  return true;
}

class HostConn : public Conn {
 public:
  explicit HostConn(int fd) : fd_(fd) {}
  ~HostConn() override { close(fd_); }
  int Read(uint8_t* buf, size_t cap, int timeout_ms) override {
    struct pollfd pfd = {fd_, POLLIN, 0};
    int ready = poll(&pfd, 1, timeout_ms);
    if (ready == 0) return 0;
    if (ready < 0) {
      if (errno == EINTR) return 0;
      failure_ = {false, -1, errno};
      return -1;
    }
    ssize_t n = recv(fd_, buf, cap, 0);
    if (n > 0) return static_cast<int>(n);
    failure_ = {n == 0, static_cast<int>(n), n == 0 ? 0 : errno};
    return -1;
  }
  bool WriteAll(const uint8_t* buf, size_t len) override {
    errno = 0;
    if (SendAll(fd_, buf, len)) return true;
    failure_ = {false, -1, errno};
    return false;
  }
  Failure LastFailure() const override { return failure_; }

 private:
  int fd_;
  Failure failure_;
};

class HostPlatform : public Platform {
 public:
  Conn* Connect(const char* host, int port, bool tls, int) override {
    if (tls) {
      ML_LOGE("host test platform has no TLS; use ws:// and http://");
      return nullptr;
    }
    int fd = Dial(host, port);
    return fd < 0 ? nullptr : new HostConn(fd);
  }

  bool Http(const HttpRequest& req, size_t max_body, HttpResponse& out) override {
    if (req.url.compare(0, 7, "http://") != 0) return false;
    std::string rest = req.url.substr(7);
    size_t slash = rest.find('/');
    std::string authority = rest.substr(0, slash);
    std::string path = slash == std::string::npos ? "/" : rest.substr(slash);
    size_t colon = authority.rfind(':');
    std::string host = authority.substr(0, colon);
    int port = colon == std::string::npos ? 80 : std::atoi(authority.c_str() + colon + 1);
    int fd = Dial(host.c_str(), port);
    if (fd < 0) return false;
    std::string head = std::string(req.method) + " " + path + " HTTP/1.1\r\nHost: " + authority +
                       "\r\nAuthorization: " + req.authorization + "\r\nX-API-Version: 1.0.0" +
                       "\r\nUser-Agent: " + req.user_agent + "\r\nConnection: close\r\n";
    if (!req.body.empty()) {
      head += "Content-Type: application/json\r\nContent-Length: " +
              std::to_string(req.body.size()) + "\r\n";
    }
    head += "\r\n";
    std::string raw;
    bool ok = SendAll(fd, head.data(), head.size()) && SendAll(fd, req.body.data(), req.body.size());
    char buf[2048];
    while (ok) {
      ssize_t n = recv(fd, buf, sizeof(buf), 0);
      if (n <= 0) break;
      raw.append(buf, static_cast<size_t>(n));
      if (raw.size() > max_body + 8192) ok = false;
    }
    close(fd);
    size_t end = raw.find("\r\n\r\n");
    if (!ok || end == std::string::npos || raw.size() < 12 || raw.compare(0, 5, "HTTP/") != 0) {
      return false;
    }
    out.status = std::atoi(raw.c_str() + 9);
    out.body = raw.substr(end + 4);
    return out.status > 0;
  }

  uint64_t NowMs() override {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
  }
  int64_t UnixTime() override { return static_cast<int64_t>(time(nullptr)); }
  void SleepMs(uint32_t ms) override { usleep(ms * 1000); }
  void Random(void* out, size_t n) override { arc4random_buf(out, n); }
  void* AllocBig(size_t n) override { return std::malloc(n); }
  void FreeBig(void* p) override { std::free(p); }
  uintptr_t ThreadId() override { return reinterpret_cast<uintptr_t>(pthread_self()); }
  musegadgets::noise::core::CryptoBackend& Crypto() override { return crypto_; }

 private:
  musegadgets::noise::core::MbedtlsCryptoBackend crypto_;
};

}  // namespace

Platform& GetPlatform() {
  static HostPlatform platform;
  return platform;
}

}  // namespace ml
