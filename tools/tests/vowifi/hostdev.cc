// 主机版远程 SIM 执行器：与固件同一份 vowifi_core / vowifi_session，传输换成明文 TCP，
// 模组换成模拟的 NT26（AT+CCHO/CGLA/CCHC 应答格式同真机；AUTHENTICATE 一律回 9862，与真机收到随机挑战时一致）。
// 只用于本机对接 Go 版 simrelay（tools/tests/vowifi/interop.sh），不接真实网络、不接真卡。
//
//   VOWIFI_TOKEN=<令牌> hostdev -url ws://127.0.0.1:17580/sim -device metalio-test [-seconds 20]
//
// 输出（每行一个事件，不含令牌与 APDU 数据）：ready / status <state> / req <类别> <ok> <sw> <ms> / end <原因>
// 通话通道（docs/remote-sim.md §11）作回声设备：收到 call_invite 即 call_answer，收到的媒体帧原样回送；
// 输出 call invite <id> / call state <state> / media echoed <n>（不打印号码）。

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <deque>
#include <random>
#include <string>
#include <thread>
#include "business/vowifi/vowifi_call_proto.h"
#include "business/vowifi/vowifi_core.h"
#include "business/vowifi/vowifi_session.h"

using namespace vowifi;

class TcpLink : public Link {
public:
    explicit TcpLink(int fd) : fd_(fd) {}
    ~TcpLink() override { close(fd_); }
    int Read(uint8_t* buf, size_t cap, int timeout_ms) override {
        pollfd p{fd_, POLLIN, 0};
        const int r = poll(&p, 1, timeout_ms);
        if (r == 0) {
            return 0;
        }
        if (r < 0) {
            return -1;
        }
        const ssize_t n = recv(fd_, buf, cap, 0);
        return n > 0 ? static_cast<int>(n) : -1;
    }
    bool Write(const uint8_t* buf, size_t len) override {
        size_t off = 0;
        while (off < len) {
            const ssize_t n = send(fd_, buf + off, len - off, 0);
            if (n <= 0) {
                return false;
            }
            off += static_cast<size_t>(n);
        }
        return true;
    }

private:
    int fd_;
};

class FakeNt26 : public uicc::AtPort {
public:
    bool Exec(const std::string& command, std::string& response, uint32_t) override {
        if (command == "AT+CIMI") {
            response = "\r\n001010000000001\r\n\r\nOK\r\n";  // 测试 PLMN 001-01 的假 IMSI
            return true;
        }
        if (command == "AT+CGSN") {
            response = "\r\n860000000000001\r\n\r\nOK\r\n";
            return true;
        }
        if (command == "AT+CRSM=178,12032,1,4,0") {
            response = "\r\n+CRSM: 144,0,\"61184F10A0000000871002FF44FF12890000010050045553494DFFFFFFFFFFFFFFFF\"\r\n\r\nOK\r\n";
            return true;
        }
        if (command.rfind("AT+CRSM=178,12032,", 0) == 0) {
            response = "\r\n+CRSM: 106,131\r\n\r\nOK\r\n";
            return true;
        }
        if (command.rfind("AT+CCHO=\"", 0) == 0) {
            int ch = 1;
            while (open_.count(ch)) {
                ++ch;
            }
            open_[ch] = true;
            response = "\r\n+CCHO: " + std::to_string(ch) + "\r\n\r\nOK\r\n";
            return true;
        }
        if (command.rfind("AT+CCHC=", 0) == 0) {
            const int ch = std::atoi(command.c_str() + 8);
            if (!open_.erase(ch)) {
                response = "\r\n+CME ERROR: 21\r\n";
                return false;
            }
            response = "\r\nOK\r\n";
            return true;
        }
        if (command.rfind("AT+CGLA=", 0) == 0) {
            const int ch = std::atoi(command.c_str() + 8);
            if (!open_.count(ch)) {
                response = "\r\n+CME ERROR: 21\r\n";
                return false;
            }
            const size_t q = command.find('"');
            const std::string apdu = command.substr(q + 1, command.size() - q - 2);
            response = apdu.compare(2, 2, "88") == 0 ? "\r\n+CGLA: 4,\"9862\"\r\n\r\nOK\r\n"
                                                     : "\r\n+CGLA: 4,\"6F00\"\r\n\r\nOK\r\n";
            return true;
        }
        response = "\r\nERROR\r\n";
        return false;
    }
    size_t open_count() const { return open_.size(); }

private:
    std::map<int, bool> open_;
};

class Host : public SessionHost {
public:
    uint64_t deadline_ms = 0;
    uint64_t NowMs() override {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }
    void Random(void* out, size_t n) override {
        std::random_device rd;
        for (size_t i = 0; i < n; ++i) {
            static_cast<uint8_t*>(out)[i] = static_cast<uint8_t>(rd());
        }
    }
    bool ShouldStop() override { return deadline_ms != 0 && NowMs() >= deadline_ms; }
    void OnReady(int ping) override {
        std::printf("ready ping=%d\n", ping);
        std::fflush(stdout);
    }
    void OnStatus(const std::string& state) override {
        std::printf("status %s\n", state.c_str());
        std::fflush(stdout);
    }
    void OnTyped(const char* text, size_t len) override {
        CallMsg m;
        if (!ParseCallMsg(text, len, m)) {
            return;
        }
        if (m.type == kCallInvite) {
            std::printf("call invite %u has_number=%d\n", unsigned(m.call), m.from.empty() ? 0 : 1);
            CallMsg answer;
            answer.type = kCallAnswer;
            answer.call = m.call;
            texts_.push_back(EncodeCallMsg(answer));
        } else {
            std::printf("call state %s %s\n", m.state.c_str(), m.reason.c_str());
        }
        std::fflush(stdout);
    }
    void OnBinary(const uint8_t* data, size_t len) override {
        MediaFrame f;
        if (ParseMediaFrame(data, len, f)) {
            bins_.emplace_back(reinterpret_cast<const char*>(data), len);  // 原样回送
        }
    }
    int Pump(FrameSink& sink) override {
        for (; !texts_.empty(); texts_.pop_front()) {
            if (!sink.SendText(texts_.front())) {
                return -1;
            }
        }
        for (; !bins_.empty(); bins_.pop_front()) {
            if (!sink.SendBinary(reinterpret_cast<const uint8_t*>(bins_.front().data()), bins_.front().size())) {
                return -1;
            }
            std::printf("media echoed %u\n", ++echoed_);
            std::fflush(stdout);
        }
        return 20;
    }
    void OnRequest(const RequestLog& log, size_t open) override {
        std::printf("req %s ok=%d sw=%04X ms=%u err=%s open=%zu\n", ClassName(log.cls), log.ok ? 1 : 0,
                    log.has_sw ? log.sw : 0, log.ms, log.err, open);
        std::fflush(stdout);
    }

private:
    std::deque<std::string> texts_;
    std::deque<std::string> bins_;
    unsigned echoed_ = 0;
};

static int Dial(const std::string& host, int port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0) {
        return -1;
    }
    int fd = -1;
    for (addrinfo* a = res; a != nullptr; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd >= 0 && connect(fd, a->ai_addr, a->ai_addrlen) == 0) {
            break;
        }
        if (fd >= 0) {
            close(fd);
        }
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
    return fd;
}

int main(int argc, char** argv) {
    std::string url = "ws://127.0.0.1:17580/sim";
    std::string device = "metalio-test";
    int seconds = 0;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "-url")) {
            url = argv[i + 1];
        } else if (!std::strcmp(argv[i], "-device")) {
            device = argv[i + 1];
        } else if (!std::strcmp(argv[i], "-seconds")) {
            seconds = std::atoi(argv[i + 1]);
        }
    }
    const char* token = std::getenv("VOWIFI_TOKEN");
    if (token == nullptr || std::strlen(token) < 32) {
        std::fprintf(stderr, "hostdev: 需要环境变量 VOWIFI_TOKEN\n");
        return 2;
    }
    // 只接受 ws://host:port/path（本机对接用）
    if (url.rfind("ws://", 0) != 0) {
        std::fprintf(stderr, "hostdev: 只支持 ws://（本机对接）\n");
        return 2;
    }
    const std::string rest = url.substr(5);
    const size_t slash = rest.find('/');
    const std::string authority = rest.substr(0, slash);
    const size_t colon = authority.find(':');
    SessionParams p;
    p.host = authority;
    p.path = slash == std::string::npos ? "/" : rest.substr(slash);
    p.device = device;
    p.token = token;
    p.fw = "hostdev";
    p.sim = "ready";
    const std::string host = authority.substr(0, colon);
    const int port = colon == std::string::npos ? 80 : std::atoi(authority.c_str() + colon + 1);

    Host h;
    if (seconds > 0) {
        h.deadline_ms = h.NowMs() + static_cast<uint64_t>(seconds) * 1000;
    }
    FakeNt26 modem;
    AtBackend backend(modem);
    uint32_t backoff = 1;
    while (!h.ShouldStop()) {
        const int fd = Dial(host, port);
        SessionEnd end = SessionEnd::ConnectFailed;
        if (fd >= 0) {
            TcpLink link(fd);
            Executor ex(backend);
            end = RunSession(link, ex, h, p);
            ex.CloseAll();
        }
        std::printf("end %s open_after_close=%zu\n", SessionEndName(end), modem.open_count());
        std::fflush(stdout);
        if (end == SessionEnd::Stopped) {
            break;
        }
        const uint32_t wait = IsAuthFailure(end) ? 60 : backoff;
        backoff = backoff * 2 > 60 ? 60 : backoff * 2;
        for (uint32_t i = 0; i < wait * 10 && !h.ShouldStop(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    return 0;
}
