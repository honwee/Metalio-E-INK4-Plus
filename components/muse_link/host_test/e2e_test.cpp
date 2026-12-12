/*
 * muse_link 主机端到端自测：用真实的 muse_link_run() 连 tools/muse/fake_vm.py，
 * 走完「未配对 → kick → fetch_vms(401) → 刷新 token → 升级被拒 → 重连 → Noise 握手 →
 * link.register → link.invoke/link.result → 设备主动请求 → 断线重连 → link.unpaired」。
 * 用法：e2e_test <api_url> <noise_host> [main|revoked|reject]
 * SPDX-License-Identifier: Apache-2.0
 */
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "muse_link.h"

static int g_failed = 0;
#define CHECK(cond)                                                 \
  do {                                                              \
    if (!(cond)) {                                                  \
      g_failed++;                                                   \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
    }                                                               \
  } while (0)

// ---- 假的凭据存储（宿主用 NVS 实现的那部分） -------------------------------------
static std::mutex g_mu;
static muse_link_tokens_t g_stored;
static bool g_have_tokens = false;
static int g_saves = 0, g_clears = 0;
static std::thread::id g_run_thread;
static std::atomic<int> g_wrong_thread{0};

static void NoteThread() {
  if (std::this_thread::get_id() != g_run_thread) g_wrong_thread++;
}

static bool Load(muse_link_tokens_t* out, void*) {
  NoteThread();
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_have_tokens) return false;
  *out = g_stored;
  return true;
}
static bool Save(const muse_link_tokens_t* tokens, void*) {
  NoteThread();
  std::lock_guard<std::mutex> lock(g_mu);
  g_stored = *tokens;
  g_saves++;
  return true;
}
static void Clear(void*) {
  NoteThread();
  std::lock_guard<std::mutex> lock(g_mu);
  g_have_tokens = false;
  g_clears++;
}

// ---- 状态与命令 ------------------------------------------------------------------
static std::mutex g_state_mu;
static std::vector<muse_link_state_t> g_states;

static void OnState(muse_link_state_t s, void*) {
  NoteThread();
  std::lock_guard<std::mutex> lock(g_state_mu);
  g_states.push_back(s);
}

static bool SawState(muse_link_state_t s) {
  std::lock_guard<std::mutex> lock(g_state_mu);
  for (muse_link_state_t x : g_states) {
    if (x == s) return true;
  }
  return false;
}

static bool WaitState(muse_link_state_t s, int seconds) {
  for (int i = 0; i < seconds * 20; i++) {
    if (muse_link_get_state() == s) return true;
    usleep(50000);
  }
  return false;
}

static std::vector<size_t> g_shown;  // intel.show 每次收到的 params_json 长度
static std::string g_last_params;
static std::atomic<uint32_t> g_last_timeout{0};
static std::atomic<int> g_request_in_handler{-1};

static void IntelShow(const char* params_json, muse_link_reply_t* reply, void*) {
  NoteThread();
  g_shown.push_back(std::strlen(params_json));
  g_last_params = params_json;
  g_last_timeout = muse_link_reply_timeout_ms(reply);
  // handler 里不能发请求：应当立刻被拒，而不是死锁。
  muse_link_request_t req = {};
  req.method = "GET";
  req.path = "/echo";
  g_request_in_handler = muse_link_request(&req, nullptr, nullptr, 0, nullptr);
  char payload[96];
  std::snprintf(payload, sizeof(payload), "{\"shown\":true,\"params_bytes\":%u}",
                (unsigned)std::strlen(params_json));
  muse_link_reply_ok(reply, payload);
}
static void Fail(const char*, muse_link_reply_t* reply, void*) { muse_link_reply_error(reply, "boom"); }
static void Silent(const char*, muse_link_reply_t*, void*) {}
static void BadJson(const char*, muse_link_reply_t* reply, void*) { muse_link_reply_ok(reply, "{oops"); }

static const muse_link_command_t kCommands[] = {
    {"intel.show", "Show a block of text on the e-ink screen. Returns {shown}.",
     "{\"text\":{\"type\":\"string\",\"description\":\"Text to show\"}}", nullptr, 60000, IntelShow,
     nullptr},
    {"test.fail", "Always fails.", nullptr, nullptr, 0, Fail, nullptr},
    {"test.silent", "Never replies.", nullptr, nullptr, 0, Silent, nullptr},
    {"test.badjson", "Replies with broken JSON.", nullptr, nullptr, 0, BadJson, nullptr},
};

static muse_link_config_t MakeConfig(const char* api_url, const char* noise_host) {
  muse_link_config_t cfg = {};
  cfg.api_url = api_url;
  cfg.noise_host = noise_host;
  cfg.node_id = "gadget-e2e001";
  cfg.display_name = "Host test";
  cfg.model_id = "metalio-ink4-plus";
  cfg.model_name = "Metalio E-Ink4 Plus";
  cfg.firmware_version = "0.0.0-hosttest";
  cfg.guide = "# Host test\n\nA test device.";
  cfg.sdk_token = "mgst_fake_sdk_token";
  cfg.store.load = Load;
  cfg.store.save = Save;
  cfg.store.clear = Clear;
  cfg.commands = kCommands;
  cfg.command_count = sizeof(kCommands) / sizeof(kCommands[0]);
  cfg.on_state = OnState;
  return cfg;
}

static void SetTokens(const char* access, const char* refresh) {
  std::lock_guard<std::mutex> lock(g_mu);
  std::memset(&g_stored, 0, sizeof(g_stored));
  std::snprintf(g_stored.access_token, sizeof(g_stored.access_token), "%s", access);
  std::snprintf(g_stored.refresh_token, sizeof(g_stored.refresh_token), "%s", refresh);
  g_have_tokens = true;
}

static muse_link_err_t Post(const char* path, const std::string& body, int* status, std::string* out,
                            size_t cap = 4096, uint32_t timeout_ms = 10000) {
  std::vector<char> buf(cap);
  size_t len = 0;
  muse_link_request_t req = {};
  req.method = "POST";
  req.path = path;
  req.body = body.data();
  req.body_len = body.size();
  req.timeout_ms = timeout_ms;
  muse_link_err_t err = muse_link_request(&req, status, buf.data(), buf.size(), &len);
  out->assign(buf.data(), len);
  return err;
}

static int RunMain(const muse_link_config_t& cfg) {
  // 配置检查：这些都应在连接之前就被拒。
  muse_link_config_t bad = cfg;
  bad.model_id = "Bad_ID";
  CHECK(muse_link_run(&bad) == MUSE_LINK_ERR_INVALID_CONFIG);
  bad = cfg;
  bad.api_url = "ftp://example";
  CHECK(muse_link_run(&bad) == MUSE_LINK_ERR_INVALID_CONFIG);
  std::string long_desc(9000, 'd');
  muse_link_command_t fat[] = {{"fat", long_desc.c_str(), nullptr, nullptr, 0, Fail, nullptr}};
  bad = cfg;
  bad.commands = fat;
  bad.command_count = 1;
  CHECK(muse_link_run(&bad) == MUSE_LINK_ERR_REGISTER_TOO_LARGE);
  CHECK(muse_link_get_state() == MUSE_LINK_STATE_STOPPED);

  std::atomic<int> run_result{-1};
  std::thread runner([&] {
    g_run_thread = std::this_thread::get_id();
    run_result = muse_link_run(&cfg);
  });

  // 1. 没有凭据：UNPAIRED，请求被拒。
  CHECK(WaitState(MUSE_LINK_STATE_UNPAIRED, 5));
  int status = 0;
  std::string body;
  CHECK(Post("/chat/stream", "{}", &status, &body) == MUSE_LINK_ERR_NOT_CONNECTED);
  CHECK(muse_link_run(&cfg) == MUSE_LINK_ERR_BUSY);

  // 2. 「配对完成」：写入凭据并 kick。refresh token 带着 App 给的前缀。
  //    假服务把初始 access token 当作已过期，并拒绝第一次升级。
  SetTokens("fake-access-0", "hatch_refresh:fake-refresh-0");
  muse_link_kick();
  CHECK(WaitState(MUSE_LINK_STATE_REGISTERED, 40));
  CHECK(SawState(MUSE_LINK_STATE_CONNECTING));
  CHECK(SawState(MUSE_LINK_STATE_WAITING));  // 升级 401 之后的退避
  {
    std::lock_guard<std::mutex> lock(g_mu);
    CHECK(g_saves == 1);
    CHECK(std::strncmp(g_stored.access_token, "fake-access-1-", 14) == 0);
    CHECK(std::strncmp(g_stored.refresh_token, "fake-refresh-1-", 15) == 0);
    CHECK(g_stored.access_token_saved_at > 1700000000);
  }
  muse_link_status_t st;
  muse_link_get_status(&st);
  CHECK(st.state == MUSE_LINK_STATE_REGISTERED && st.sessions == 1);
  CHECK(std::strcmp(st.vm_name, "Fake Muse") == 0);  // 选了默认 VM，而不是列表里的第一个

  // 3. 设备主动请求：小请求、分块上传的大 body、404、响应放不下、超时。
  CHECK(Post("/chat/stream",
             "{\"message\":\"hello from the host test\",\"output_modality\":\"text\","
             "\"device_id\":\"gadget-e2e001\"}",
             &status, &body) == MUSE_LINK_OK);
  CHECK(status == 200 && body.find("\"message_id\"") != std::string::npos);
  CHECK(Post("/echo", std::string(20000, 'z'), &status, &body) == MUSE_LINK_OK);
  CHECK(status == 200 && body.find("\"bytes\": 20000") != std::string::npos);
  CHECK(Post("/nope", "{}", &status, &body) == MUSE_LINK_OK && status == 404);
  CHECK(Post("/echo", "{}", &status, &body, 4) == MUSE_LINK_ERR_TOO_LARGE);
  CHECK(Post("/echo", "{}", &status, &body) == MUSE_LINK_OK && status == 200);  // 槽位已复位
  CHECK(Post("/hang", "{}", &status, &body, 4096, 500) == MUSE_LINK_ERR_TIMEOUT);  // 假服务不应答
  usleep(400000);  // 会话给那条流发 Reset 后槽位才空出来
  CHECK(Post("/echo", "{}", &status, &body) == MUSE_LINK_OK && status == 200);
  CHECK(Post("/requests-done", "{}", &status, &body) == MUSE_LINK_OK && status == 404);
  muse_link_request_t invalid = {};
  invalid.method = "GET";
  invalid.path = "no-slash";
  CHECK(muse_link_request(&invalid, nullptr, nullptr, 0, nullptr) == MUSE_LINK_ERR_FAILED);

  // 4. 假服务此时在发 invoke、断开连接、等重连、再 invoke、最后 unpair。
  CHECK(WaitState(MUSE_LINK_STATE_REMOVED, 90));
  {
    std::lock_guard<std::mutex> lock(g_mu);
    CHECK(g_clears == 1 && !g_have_tokens);
  }
  muse_link_get_status(&st);
  CHECK(st.sessions == 2);
  CHECK(st.invokes == 8);
  CHECK(g_shown.size() == 3);
  if (g_shown.size() == 3) {
    CHECK(g_shown[1] > 150000);  // 150 KB 的参数完整到达（多帧重组 + 跨 chunk 拆包）
    CHECK(g_last_params == "{\"text\":\"after reconnect\"}");
  }
  CHECK(g_last_timeout == 30000);
  CHECK(g_request_in_handler == MUSE_LINK_ERR_FAILED);
  usleep(300000);
  CHECK(muse_link_get_state() == MUSE_LINK_STATE_REMOVED);  // 不会被 UNPAIRED 盖掉

  // 5. 停止：应在约 1 秒内返回。
  muse_link_stop();
  for (int i = 0; i < 40 && run_result < 0; i++) usleep(50000);
  CHECK(run_result == MUSE_LINK_OK);
  runner.join();
  CHECK(muse_link_get_state() == MUSE_LINK_STATE_STOPPED);
  CHECK(g_wrong_thread == 0);  // 所有回调都在运行 muse_link_run() 的线程里
  return g_failed;
}

// 配对已失效：fetch_vms 401 → 刷新 401 → 清凭据，AUTH_FAILED。
static int RunRevoked(const muse_link_config_t& cfg) {
  SetTokens("fake-access-0", "fake-refresh-0");
  std::thread runner([&] {
    g_run_thread = std::this_thread::get_id();
    muse_link_run(&cfg);
  });
  CHECK(WaitState(MUSE_LINK_STATE_AUTH_FAILED, 10));
  {
    std::lock_guard<std::mutex> lock(g_mu);
    CHECK(g_clears == 1 && g_saves == 0 && !g_have_tokens);
  }
  muse_link_stop();
  runner.join();
  return g_failed;
}

// link.register 被拒：不进入 REGISTERED，退避等待。
static int RunReject(const muse_link_config_t& cfg) {
  SetTokens("fake-access-0", "fake-refresh-0");
  std::thread runner([&] {
    g_run_thread = std::this_thread::get_id();
    muse_link_run(&cfg);
  });
  CHECK(WaitState(MUSE_LINK_STATE_WAITING, 10));
  CHECK(!SawState(MUSE_LINK_STATE_REGISTERED));
  muse_link_status_t st;
  muse_link_get_status(&st);
  CHECK(st.retry_in_s >= 10 && st.retry_in_s <= 15);  // 认证类失败的退避下限 15 秒
  {
    std::lock_guard<std::mutex> lock(g_mu);
    CHECK(g_clears == 0 && g_have_tokens);
  }
  muse_link_stop();
  runner.join();
  return g_failed;
}

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <api_url> <noise_host> [main|revoked|reject]\n", argv[0]);
    return 2;
  }
  setvbuf(stdout, nullptr, _IOLBF, 0);
  muse_link_config_t cfg = MakeConfig(argv[1], argv[2]);
  std::string mode = argc > 3 ? argv[3] : "main";
  int failed = mode == "revoked" ? RunRevoked(cfg) : mode == "reject" ? RunReject(cfg) : RunMain(cfg);
  std::printf("%s (%s): %d failed\n", failed ? "FAILED" : "PASSED", mode.c_str(), failed);
  return failed ? 1 : 0;
}
