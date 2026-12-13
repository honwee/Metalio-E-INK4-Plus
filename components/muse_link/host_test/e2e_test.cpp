/*
 * muse_link 主机端到端自测：用真实的 muse_link_run() 连 tools/muse/fake_vm.py，
 * 走完「未配对 → kick → fetch_vms(401) → 刷新 token → 升级被拒 → 重连 → Noise 握手 →
 * link.register → link.invoke/link.result → 设备主动请求 → 断线重连 → link.unpaired」。
 * stream 模式测流式请求：订阅 /chat/subscribe（NDJSON）的同时发 /chat/stream，分块收 TTS、
 * 并发上限、调用方关闭、等响应头超时、断线时流以 NOT_CONNECTED 结束。
 * bigupload 模式：假服务把单条 WebSocket 消息限在 9000 字节，设备上传 700 KB（与 15 秒语音便签同量级）
 * 应当照样成功（每帧 ≤ 8 KB 的 body chunk）；toobig 模式：假服务限 4096 字节，设备发 20 KB 时
 * 被以 1009 关闭，断线记录里应有关闭码 1009。
 * 用法：e2e_test <api_url> <noise_host> [main|revoked|reject|stream|bigupload|toobig]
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

  // 6. 断线记录（新 → 旧）：被移除、假服务主动断开（关闭帧 1000）……最早是升级被拒（401）
  muse_link_disconnect_t disc[MUSE_LINK_DISCONNECT_LOG];
  size_t n = muse_link_get_disconnects(disc, MUSE_LINK_DISCONNECT_LOG);
  CHECK(n >= 3);
  if (n >= 3) {
    CHECK(disc[0].reason == MUSE_LINK_DISC_UNPAIRED);
    CHECK(disc[0].registered_ms > 0 && disc[0].repeats == 1);
    CHECK(disc[1].reason == MUSE_LINK_DISC_CLOSE_FRAME && disc[1].close_code == 1000);
    CHECK(disc[1].registered_ms > 0);
    CHECK(std::strcmp(disc[1].last_path, "/requests-done") == 0);
    CHECK(disc[1].max_tx_frame > 8192 && disc[1].max_tx_frame <= 9000);  // 150 KB 的 link.result 也按 8 KB 切
    CHECK(disc[n - 1].reason == MUSE_LINK_DISC_UPGRADE_REFUSED && disc[n - 1].http_status == 401);
    CHECK(disc[n - 1].registered_ms == 0);
  }
  CHECK(std::strcmp(muse_link_disc_reason_name(MUSE_LINK_DISC_PEER_EOF), "peer_eof") == 0);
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


// ---- 流式请求 -------------------------------------------------------------------
struct StreamProbe {
  std::mutex mu;
  int status = 0;
  std::string data;
  bool ended = false;
  muse_link_err_t result = MUSE_LINK_OK;
  int chunks = 0;
};

static void ProbeHead(muse_link_stream_t, int status, void* ctx) {
  NoteThread();
  auto* p = static_cast<StreamProbe*>(ctx);
  std::lock_guard<std::mutex> lock(p->mu);
  p->status = status;
}
static void ProbeData(muse_link_stream_t, const void* data, size_t len, void* ctx) {
  NoteThread();
  auto* p = static_cast<StreamProbe*>(ctx);
  std::lock_guard<std::mutex> lock(p->mu);
  p->data.append(static_cast<const char*>(data), len);
  p->chunks++;
}
static void ProbeEnd(muse_link_stream_t, muse_link_err_t result, void* ctx) {
  NoteThread();
  auto* p = static_cast<StreamProbe*>(ctx);
  std::lock_guard<std::mutex> lock(p->mu);
  // on_end 只能来一次
  if (p->ended) g_failed++;
  p->ended = true;
  p->result = result;
}

static muse_link_err_t OpenProbe(const char* method, const char* path, const char* body, StreamProbe* probe,
                                 muse_link_stream_t* id, uint32_t timeout_ms = 10000,
                                 const char* accept = nullptr) {
  muse_link_request_t req = {};
  req.method = method;
  req.path = path;
  req.body = body;
  req.body_len = body ? std::strlen(body) : 0;
  req.timeout_ms = timeout_ms;
  req.accept = accept;
  muse_link_stream_handlers_t h = {ProbeHead, ProbeData, ProbeEnd, probe};
  return muse_link_stream_open(&req, &h, id);
}

template <typename F>
static bool WaitFor(StreamProbe& p, F cond, int seconds) {
  for (int i = 0; i < seconds * 20; i++) {
    {
      std::lock_guard<std::mutex> lock(p.mu);
      if (cond(p)) return true;
    }
    usleep(50000);
  }
  return false;
}

static int RunStream(const muse_link_config_t& cfg) {
  std::atomic<int> run_result{-1};
  std::thread runner([&] {
    g_run_thread = std::this_thread::get_id();
    run_result = muse_link_run(&cfg);
  });
  // 没连上时打不开
  StreamProbe early;
  muse_link_stream_t id = 0;
  CHECK(WaitState(MUSE_LINK_STATE_UNPAIRED, 5));
  CHECK(OpenProbe("POST", "/chat/subscribe", "{}", &early, &id) == MUSE_LINK_ERR_NOT_CONNECTED && id == 0);
  SetTokens("fake-access-0", "fake-refresh-0");
  muse_link_kick();
  CHECK(WaitState(MUSE_LINK_STATE_REGISTERED, 30));

  // 1. 订阅（NDJSON）+ 同时发一条消息，回复按行流过来
  StreamProbe sub;
  muse_link_stream_t sub_id = 0;
  CHECK(OpenProbe("POST", "/chat/subscribe", "{}", &sub, &sub_id, 10000, "application/x-ndjson") == MUSE_LINK_OK);
  CHECK(sub_id != 0);
  CHECK(WaitFor(sub, [](StreamProbe& p) { return p.status == 200; }, 10));
  int status = 0;
  std::string body;
  CHECK(Post("/chat/stream", "{\"message\":\"hello stream\",\"output_modality\":\"text\",\"device_id\":\"gadget-e2e001\"}",
             &status, &body) == MUSE_LINK_OK);
  CHECK(status == 200 && body.find("fake-msg-1") != std::string::npos);
  CHECK(WaitFor(sub, [](StreamProbe& p) { return p.data.find("\"task.status\"") != std::string::npos; }, 15));
  {
    std::lock_guard<std::mutex> lock(sub.mu);
    CHECK(sub.data.find("\"delta.text_append\"") != std::string::npos);
    CHECK(sub.data.find("流式回复") != std::string::npos);
    CHECK(sub.data.find("\"message.user\"") != std::string::npos);
    CHECK(!sub.data.empty() && sub.data.back() == '\n');  // 整行到达
    CHECK(!sub.ended);
  }

  // 2. 第二条流：TTS 分三块，正常结束
  StreamProbe tts;
  muse_link_stream_t tts_id = 0;
  CHECK(OpenProbe("GET", "/api/voice/tts-stream?message_id=r-fake-msg-1", nullptr, &tts, &tts_id, 10000,
                  "audio/mpeg") == MUSE_LINK_OK);
  CHECK(WaitFor(tts, [](StreamProbe& p) { return p.ended; }, 10));
  {
    std::lock_guard<std::mutex> lock(tts.mu);
    CHECK(tts.result == MUSE_LINK_OK && tts.status == 200 && tts.data.size() == 15000);
    CHECK(tts.chunks == 3);
  }

  // 3. 并发上限：订阅 + 一条挂着的流 = 2，第三条 BUSY；关掉挂着的那条 → CLOSED
  StreamProbe hang;
  muse_link_stream_t hang_id = 0;
  CHECK(OpenProbe("GET", "/hang-stream", nullptr, &hang, &hang_id) == MUSE_LINK_OK);
  CHECK(WaitFor(hang, [](StreamProbe& p) { return p.status == 200; }, 10));
  StreamProbe third;
  muse_link_stream_t third_id = 0;
  CHECK(OpenProbe("GET", "/hang-stream", nullptr, &third, &third_id) == MUSE_LINK_ERR_BUSY);
  muse_link_stream_close(hang_id);
  CHECK(WaitFor(hang, [](StreamProbe& p) { return p.ended; }, 5));
  CHECK(hang.result == MUSE_LINK_ERR_CLOSED);
  muse_link_stream_close(hang_id);  // 重复关闭：什么都不做

  // 4. 等响应头超时（假服务对 /hang 不应答）
  StreamProbe slow;
  muse_link_stream_t slow_id = 0;
  CHECK(OpenProbe("POST", "/hang", "{}", &slow, &slow_id, 500) == MUSE_LINK_OK);
  CHECK(WaitFor(slow, [](StreamProbe& p) { return p.ended; }, 5));
  CHECK(slow.result == MUSE_LINK_ERR_TIMEOUT);

  // 5. 关订阅：假服务看到 Reset
  muse_link_stream_close(sub_id);
  CHECK(WaitFor(sub, [](StreamProbe& p) { return p.ended; }, 5));
  CHECK(sub.result == MUSE_LINK_ERR_CLOSED);

  // 6. 再订阅一次，然后假服务断开连接：流以 NOT_CONNECTED 结束；重连后还能再开
  StreamProbe sub2;
  muse_link_stream_t sub2_id = 0;
  CHECK(OpenProbe("POST", "/chat/subscribe", "{}", &sub2, &sub2_id) == MUSE_LINK_OK);
  CHECK(WaitFor(sub2, [](StreamProbe& p) { return p.status == 200; }, 10));
  CHECK(Post("/stream-phase-2", "{}", &status, &body) == MUSE_LINK_OK && status == 404);
  CHECK(WaitFor(sub2, [](StreamProbe& p) { return p.ended; }, 30));
  CHECK(sub2.result == MUSE_LINK_ERR_NOT_CONNECTED);
  CHECK(WaitState(MUSE_LINK_STATE_REGISTERED, 40));
  StreamProbe sub3;
  muse_link_stream_t sub3_id = 0;
  for (int i = 0; i < 40 && OpenProbe("POST", "/chat/subscribe", "{}", &sub3, &sub3_id) != MUSE_LINK_OK; i++) {
    usleep(100000);  // 状态已是 REGISTERED，但流槽的 ready 可能还差一拍
  }
  CHECK(sub3_id != 0);
  CHECK(WaitFor(sub3, [](StreamProbe& p) { return p.status == 200; }, 10));
  CHECK(Post("/stream-done", "{}", &status, &body) == MUSE_LINK_OK && status == 404);

  // 7. 停止：仍开着的流以 NOT_CONNECTED 结束
  muse_link_stop();
  for (int i = 0; i < 40 && run_result < 0; i++) usleep(50000);
  CHECK(run_result == MUSE_LINK_OK);
  runner.join();
  CHECK(sub3.ended && sub3.result == MUSE_LINK_ERR_NOT_CONNECTED);
  CHECK(g_wrong_thread == 0);  // 流回调也都在会话线程里
  return g_failed;
}

// 大上传：假服务限单条 WebSocket 消息 9000 字节；700 KB 的 body 要能照常送达（每帧一个 8 KB 的 body chunk）。
static int RunBigUpload(const muse_link_config_t& cfg) {
  SetTokens("fake-access-0", "fake-refresh-0");
  std::thread runner([&] {
    g_run_thread = std::this_thread::get_id();
    muse_link_run(&cfg);
  });
  CHECK(WaitState(MUSE_LINK_STATE_REGISTERED, 30));
  int status = 0;
  std::string body;
  CHECK(Post("/echo", std::string(700000, 'v'), &status, &body, 4096, 30000) == MUSE_LINK_OK);
  CHECK(status == 200 && body.find("\"bytes\": 700000") != std::string::npos);
  // 流式请求的大 body 走同一条分块路径
  StreamProbe probe;
  muse_link_stream_t id = 0;
  std::string big(300000, 's');
  CHECK(OpenProbe("POST", "/echo", big.c_str(), &probe, &id, 30000) == MUSE_LINK_OK);
  CHECK(WaitFor(probe, [](StreamProbe& p) { return p.ended; }, 30));
  CHECK(probe.result == MUSE_LINK_OK && probe.data.find("\"bytes\": 300000") != std::string::npos);
  CHECK(Post("/bigupload-done", "{}", &status, &body) == MUSE_LINK_OK && status == 404);
  CHECK(muse_link_get_state() == MUSE_LINK_STATE_REGISTERED);  // 一直没断
  muse_link_disconnect_t disc[MUSE_LINK_DISCONNECT_LOG];
  CHECK(muse_link_get_disconnects(disc, MUSE_LINK_DISCONNECT_LOG) == 0);
  muse_link_stop();
  runner.join();
  CHECK(muse_link_get_disconnects(disc, MUSE_LINK_DISCONNECT_LOG) == 1 && disc[0].reason == MUSE_LINK_DISC_STOPPED);
  CHECK(disc[0].max_tx_frame > 8192 && disc[0].max_tx_frame <= 9000);
  return g_failed;
}

// 帧太大：假服务限 4096 字节，设备发 20 KB 的 body（8 KB 一帧）→ 服务端以 1009 关闭，断线记录里要看得到。
static int RunTooBig(const muse_link_config_t& cfg) {
  SetTokens("fake-access-0", "fake-refresh-0");
  std::thread runner([&] {
    g_run_thread = std::this_thread::get_id();
    muse_link_run(&cfg);
  });
  CHECK(WaitState(MUSE_LINK_STATE_REGISTERED, 30));
  int status = 0;
  std::string body;
  CHECK(Post("/echo", std::string(20000, 'z'), &status, &body, 4096, 10000) != MUSE_LINK_OK);
  muse_link_disconnect_t disc[MUSE_LINK_DISCONNECT_LOG];
  size_t n = 0;
  for (int i = 0; i < 100 && n == 0; i++) {
    n = muse_link_get_disconnects(disc, MUSE_LINK_DISCONNECT_LOG);
    if (n == 0) usleep(50000);
  }
  CHECK(n >= 1);
  if (n >= 1) {
    CHECK(disc[0].reason == MUSE_LINK_DISC_CLOSE_FRAME);
    CHECK(disc[0].close_code == 1009);
    CHECK(disc[0].registered_ms > 0);
    CHECK(disc[0].sending_bytes == 20000 || disc[0].last_req_bytes == 20000);
    CHECK(disc[0].max_tx_frame > 4096);
    std::printf("toobig: reason=%s code=%u reason_text=\"%s\" sending=%u max_tx=%u\n",
                muse_link_disc_reason_name(disc[0].reason), (unsigned)disc[0].close_code, disc[0].close_reason,
                (unsigned)disc[0].sending_bytes, (unsigned)disc[0].max_tx_frame);
  }
  muse_link_stop();
  runner.join();
  return g_failed;
}

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <api_url> <noise_host> [main|revoked|reject|stream]\n", argv[0]);
    return 2;
  }
  setvbuf(stdout, nullptr, _IOLBF, 0);
  muse_link_config_t cfg = MakeConfig(argv[1], argv[2]);
  std::string mode = argc > 3 ? argv[3] : "main";
  int failed = mode == "revoked" ? RunRevoked(cfg)
               : mode == "reject"  ? RunReject(cfg)
               : mode == "stream"  ? RunStream(cfg)
               : mode == "bigupload" ? RunBigUpload(cfg)
               : mode == "toobig"  ? RunTooBig(cfg)
                                   : RunMain(cfg);
  std::printf("%s (%s): %d failed\n", failed ? "FAILED" : "PASSED", mode.c_str(), failed);
  return failed ? 1 : 0;
}
