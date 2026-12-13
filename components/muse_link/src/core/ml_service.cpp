/*
 * muse_link 的服务循环与对外接口：读凭据、轮换 token、fetch_vms、选 VM、
 * 跑会话、退避重连、状态上报。不依赖 ESP-IDF，I/O 经 ml::Platform。
 * 协议参考 muse-gadget-sdk（Apache-2.0）：linux/src/musegadget/service.py
 *（Service.run、_maybe_refresh）与 muse_api.py。独立实现。
 * SPDX-License-Identifier: Apache-2.0
 */
#include <atomic>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include "ml_platform.h"
#include "ml_proto.h"
#include "ml_session.h"
#include "muse_link.h"

namespace ml {
namespace {

constexpr size_t kMaxApiBody = 64 * 1024;       // fetch_vms / 刷新响应的上限
constexpr int64_t kSaneUnixTime = 1700000000;   // 早于它说明墙上时钟还没对过
constexpr uint32_t kSleepSliceMs = 100;
constexpr uint32_t kRequestPollMs = 20;
constexpr uint32_t kDefaultRequestTimeoutMs = 60000;

class Service : public SessionHost {
 public:
  muse_link_err_t Run(const muse_link_config_t* cfg);

  void Stop() { stop_ = true; }
  void Kick() { kick_ = true; }

  muse_link_state_t state() const { return state_.load(); }
  void GetStatus(muse_link_status_t* out);
  muse_link_err_t Request(const muse_link_request_t* req, int* status_out, char* resp,
                          size_t resp_cap, size_t* resp_len);
  muse_link_err_t StreamOpen(const muse_link_request_t* req, const muse_link_stream_handlers_t* handlers,
                             muse_link_stream_t* out);
  void StreamClose(muse_link_stream_t id);
  size_t GetDisconnects(muse_link_disconnect_t* out, size_t cap);

  // SessionHost
  Control PollControl() override { return stop_ ? kStop : kick_ ? kKick : kContinue; }
  void OnRegistered() override {
    registered_at_ = p_->NowMs();
    sessions_++;
    SetState(MUSE_LINK_STATE_REGISTERED);
  }
  void OnInvoke() override { invokes_++; }

 private:
  enum class Refresh : uint8_t { kOk, kFailed, kRevoked };

  void SetState(muse_link_state_t s);
  // 可被 stop/kick 打断的睡眠。
  void Sleep(uint32_t ms);
  void Wait(uint32_t ms) {
    SetState(MUSE_LINK_STATE_WAITING);
    Sleep(ms);
  }
  bool Interrupted() const { return stop_ || kick_; }
  void RecordDisconnect(const SessionResult& result);
  bool TokenDue() const;
  Refresh MaybeRefresh(bool force);
  int FetchVms(std::vector<Vm>& vms);
  void Loop();
  std::string UserAgent() const;

  Platform* p_ = nullptr;
  const muse_link_config_t* cfg_ = nullptr;
  std::string api_root_;
  Endpoint endpoint_;
  muse_link_tokens_t* tokens_ = nullptr;
  RequestSlot slot_;
  StreamTable streams_;

  std::atomic<bool> running_{false};
  std::atomic<bool> stop_{false};
  std::atomic<bool> kick_{false};
  std::atomic<muse_link_state_t> state_{MUSE_LINK_STATE_STOPPED};
  std::atomic<uintptr_t> run_thread_{0};
  std::atomic<uint64_t> registered_at_{0};
  std::atomic<uint64_t> wake_at_{0};
  std::atomic<uint32_t> sessions_{0};
  std::atomic<uint32_t> invokes_{0};
  std::mutex status_mu_;
  char vm_name_[sizeof(((muse_link_status_t*)nullptr)->vm_name)] = {};
  // 最近几次断线（环形，status_mu_ 保护）
  muse_link_disconnect_t disc_[MUSE_LINK_DISCONNECT_LOG] = {};
  size_t disc_count_ = 0;
  size_t disc_next_ = 0;

  uint64_t tokens_since_ = 0;     // 本次运行里这组 token 开始使用的单调时间
  uint64_t last_refresh_try_ = 0;
  bool refresh_tried_ = false;
};

Service g_service;

void Service::SetState(muse_link_state_t s) {
  if (s != MUSE_LINK_STATE_REGISTERED) registered_at_ = 0;
  if (state_.exchange(s) == s) return;
  ML_LOGI("state: %s", muse_link_state_name(s));
  if (cfg_ && cfg_->on_state) cfg_->on_state(s, cfg_->state_ctx);
}

void Service::Sleep(uint32_t ms) {
  uint64_t end = p_->NowMs() + ms;
  wake_at_ = end;
  while (!Interrupted()) {
    uint64_t now = p_->NowMs();
    if (now >= end) break;
    uint64_t left = end - now;
    p_->SleepMs(left < kSleepSliceMs ? static_cast<uint32_t>(left) : kSleepSliceMs);
  }
  wake_at_ = 0;
}

// 连续同一原因（同码）的断线只占一条，计 repeats；别的原因不会被它挤掉。
void Service::RecordDisconnect(const SessionResult& result) {
  muse_link_disconnect_t d = result.disc;
  d.at_s = static_cast<uint32_t>(p_->NowMs() / 1000);
  const int64_t now = p_->UnixTime();
  d.unix_time = now >= kSaneUnixTime ? now : 0;
  d.repeats = 1;
  std::lock_guard<std::mutex> lock(status_mu_);
  if (disc_count_) {
    muse_link_disconnect_t& last = disc_[(disc_next_ + MUSE_LINK_DISCONNECT_LOG - 1) % MUSE_LINK_DISCONNECT_LOG];
    if (last.reason == d.reason && last.close_code == d.close_code && last.io_error == d.io_error &&
        last.sys_errno == d.sys_errno && last.http_status == d.http_status) {
      d.repeats = last.repeats < UINT16_MAX ? last.repeats + 1 : last.repeats;
      last = d;
      return;
    }
  }
  disc_[disc_next_] = d;
  disc_next_ = (disc_next_ + 1) % MUSE_LINK_DISCONNECT_LOG;
  if (disc_count_ < MUSE_LINK_DISCONNECT_LOG) disc_count_++;
}

size_t Service::GetDisconnects(muse_link_disconnect_t* out, size_t cap) {
  std::lock_guard<std::mutex> lock(status_mu_);
  size_t n = 0;
  for (; n < disc_count_ && n < cap; n++) {
    out[n] = disc_[(disc_next_ + MUSE_LINK_DISCONNECT_LOG - 1 - n) % MUSE_LINK_DISCONNECT_LOG];
  }
  return n;
}

std::string Service::UserAgent() const {
  return std::string("muse-link/") + cfg_->firmware_version + " (" + cfg_->model_id + ")";
}

// access token 是否到了该轮换的时候。墙上时钟和落盘时间都可信时按它们算；
// 否则按本次运行里已经用了多久算（开机后至少还能用到下一次 401）。
bool Service::TokenDue() const {
  int64_t now = p_->UnixTime();
  int64_t saved = tokens_->access_token_saved_at;
  if (now >= kSaneUnixTime && saved >= kSaneUnixTime) return now - saved >= kTokenRefreshAgeS;
  return (p_->NowMs() - tokens_since_) / 1000 >= static_cast<uint64_t>(kTokenRefreshAgeS);
}

// 轮换设备 token。kOk：tokens_ 可用（刚轮换过，或还没到期，或非强制的轮换暂时失败）；
// kFailed：强制轮换没成功；kRevoked：配对已失效，凭据已清除。
Service::Refresh Service::MaybeRefresh(bool force) {
  if (!force) {
    if (!TokenDue()) return Refresh::kOk;
    if (refresh_tried_ && p_->NowMs() - last_refresh_try_ < kTokenRetryMs) return Refresh::kOk;
  }
  refresh_tried_ = true;
  last_refresh_try_ = p_->NowMs();

  HttpRequest req;
  req.method = "POST";
  req.url = api_root_ + "/device_token/refresh";
  // 只出示 refresh token，不出示 access token（同参考实现）。
  req.authorization = RefreshAuthorization(tokens_->refresh_token);
  req.user_agent = UserAgent();
  req.body = RefreshBody(cfg_->node_id, cfg_->sdk_token);
  HttpResponse resp;
  bool got = !req.body.empty() && p_->Http(req, kMaxApiBody, resp);
  std::string access, refresh;
  if (got && resp.status == 200 &&
      ParseTokenPair(resp.body.data(), resp.body.size(), access, refresh)) {
    std::memcpy(tokens_->access_token, access.c_str(), access.size() + 1);
    std::memcpy(tokens_->refresh_token, refresh.c_str(), refresh.size() + 1);
    int64_t now = p_->UnixTime();
    tokens_->access_token_saved_at = now >= kSaneUnixTime ? now : 0;
    tokens_since_ = p_->NowMs();
    // refresh token 也换了：旧的已作废，必须落盘。
    if (!cfg_->store.save(tokens_, cfg_->store.ctx)) {
      ML_LOGE("could not save the rotated device token; it stays in memory only");
    }
    ML_LOGI("device token rotated (access %u bytes, refresh %u bytes)", (unsigned)access.size(),
            (unsigned)refresh.size());
    return Refresh::kOk;
  }
  if (got && resp.status == 401) {
    ML_LOGE("token refresh rejected: the device must be paired again");
    cfg_->store.clear(cfg_->store.ctx);
    SetState(MUSE_LINK_STATE_AUTH_FAILED);
    return Refresh::kRevoked;
  }
  if (got) {
    ML_LOGW("token refresh failed: HTTP %d", resp.status);
  } else {
    ML_LOGW("token refresh failed: no response");
  }
  // 暂时性失败：非强制时继续用手上的 token。
  return force ? Refresh::kFailed : Refresh::kOk;
}

// 返回 HTTP 状态码；没有拿到响应返回 0。
int Service::FetchVms(std::vector<Vm>& vms) {
  vms.clear();
  HttpRequest req;
  req.method = "GET";
  req.url = api_root_ + "/fetch_vms";
  req.authorization = std::string("Bearer ") + tokens_->access_token;
  req.user_agent = UserAgent();
  HttpResponse resp;
  if (!p_->Http(req, kMaxApiBody, resp)) {
    ML_LOGE("VM fetch failed: no response");
    return 0;
  }
  if (resp.status != 200) {
    ML_LOGE("VM fetch failed: HTTP %d", resp.status);
    return resp.status;
  }
  if (!ParseVmList(resp.body.data(), resp.body.size(), vms)) {
    ML_LOGE("VM fetch: unexpected response (%u bytes)", (unsigned)resp.body.size());
  } else {
    ML_LOGI("VM fetch: %u VMs", (unsigned)vms.size());
  }
  return resp.status;
}

void Service::Loop() {
  Backoff backoff;
  bool token_rejected = false;
  std::vector<Vm> vms;
  tokens_since_ = p_->NowMs();

  while (!stop_) {
    if (kick_.exchange(false)) {
      // 凭据换过了：重新计时、重新退避。
      backoff.Reset();
      token_rejected = false;
      refresh_tried_ = false;
      tokens_since_ = p_->NowMs();
    }
    std::memset(tokens_, 0, sizeof(*tokens_));
    bool paired = cfg_->store.load(tokens_, cfg_->store.ctx);
    tokens_->access_token[MUSE_LINK_TOKEN_MAX] = '\0';
    tokens_->refresh_token[MUSE_LINK_TOKEN_MAX] = '\0';
    tokens_->preferred_vm_id[MUSE_LINK_VM_ID_MAX] = '\0';
    if (!paired || !tokens_->access_token[0] || !tokens_->refresh_token[0]) {
      // 刚被移除或配对失效时保留那个状态，界面好说明原因。
      muse_link_state_t s = state_.load();
      if (s != MUSE_LINK_STATE_AUTH_FAILED && s != MUSE_LINK_STATE_REMOVED) {
        SetState(MUSE_LINK_STATE_UNPAIRED);
      }
      Sleep(kUnpairedPollMs);
      continue;
    }
    SetState(MUSE_LINK_STATE_CONNECTING);

    if (MaybeRefresh(false) == Refresh::kRevoked) {
      Sleep(kUnpairedPollMs);  // 宿主的 clear() 万一没清掉，也不至于空转着去撞服务器
      continue;
    }
    if (Interrupted()) continue;

    int status = FetchVms(vms);
    if (Interrupted()) continue;
    if (status == 401) {
      ML_LOGW("device token rejected by the API; refreshing");
      Refresh r = MaybeRefresh(true);
      if (r == Refresh::kRevoked) {
        Sleep(kUnpairedPollMs);
      } else if (r == Refresh::kFailed) {
        Wait(kTokenRetryMs);
      } else if (r == Refresh::kOk && token_rejected) {
        // 第一次换到新 token 后允许立刻重试一次；一再被拒就不能空转。
        backoff.floor_ms = kAuthBackoffMinMs;
        Wait(backoff.NextDelayMs());
      }
      token_rejected = true;
      continue;
    }
    token_rejected = false;

    const Vm* vm = SelectVm(vms, tokens_->preferred_vm_id);
    std::string vm_id = vm ? VmSessionId(*vm) : std::string();
    if (!vm || vm_id.empty()) {
      if (vm) ML_LOGW("the VM chosen has no id a session can name; trying again later");
      Wait(backoff.NextDelayMs());
      continue;
    }
    {
      std::lock_guard<std::mutex> lock(status_mu_);
      std::string shown = Printable(vm->name.c_str(), sizeof(vm_name_) - 1);
      std::memcpy(vm_name_, shown.c_str(), shown.size() + 1);
    }

    SessionParams params;
    params.endpoint = endpoint_;
    params.vm_id = vm_id;
    params.vm_token = vm->auth_token;
    params.cfg = cfg_;
    params.slot = &slot_;
    params.streams = &streams_;
    params.host = this;
    vms.clear();  // 其余 VM 的 token 不必留在内存里
    ML_LOGI("connecting");
    SessionResult result = RunSession(*p_, params);
    RecordDisconnect(result);
    ML_LOGI("session ended (%u, %s), registered for %u ms", (unsigned)result.outcome,
            muse_link_disc_reason_name(result.disc.reason), (unsigned)result.registered_ms);

    if (result.outcome == Outcome::kStopped) break;
    if (result.outcome == Outcome::kKicked) continue;
    if (result.outcome == Outcome::kUnpaired) {
      cfg_->store.clear(cfg_->store.ctx);
      SetState(MUSE_LINK_STATE_REMOVED);
      Sleep(kUnpairedPollMs);
      continue;
    }
    bool healthy = result.registered_ms >= kHealthySessionMs;
    if (healthy) backoff.Reset();
    if (result.outcome == Outcome::kAuthRejected || result.outcome == Outcome::kForbidden) {
      backoff.floor_ms = kAuthBackoffMinMs;
    }
    uint32_t delay = healthy && result.outcome == Outcome::kClosed ? kHealthyReconnectMs
                                                                   : backoff.NextDelayMs();
    ML_LOGI("reconnecting in %us", (unsigned)(delay / 1000));
    Wait(delay);
  }
}

muse_link_err_t Service::Run(const muse_link_config_t* cfg) {
  if (!cfg) return MUSE_LINK_ERR_INVALID_CONFIG;
  std::string why;
  std::string api_root;
  Endpoint endpoint;
  if (!CheckConfig(*cfg, why) || !ParseApiUrl(cfg->api_url, ML_DEV_INSECURE, api_root, why) ||
      !ParseNoiseHost(cfg->noise_host, ML_DEV_INSECURE, endpoint, why)) {
    ML_LOGE("invalid config: %s", why.c_str());
    return MUSE_LINK_ERR_INVALID_CONFIG;
  }
  // 注册包每次重连都要发，超过上限的设备永远注册不上：启动时就报错。
  std::string probe = BuildRegister(*cfg, "00000000-0000-4000-8000-000000000000", why);
  if (probe.empty()) {
    ML_LOGE("invalid config: %s", why.c_str());
    return MUSE_LINK_ERR_INVALID_CONFIG;
  }
  if (probe.size() + 1 > MUSE_LINK_REGISTER_MAX) {
    ML_LOGE("link.register is %u bytes; the limit is %u", (unsigned)probe.size(),
            (unsigned)MUSE_LINK_REGISTER_MAX - 1);
    return MUSE_LINK_ERR_REGISTER_TOO_LARGE;
  }
  if (running_.exchange(true)) return MUSE_LINK_ERR_BUSY;

  p_ = &GetPlatform();
  tokens_ = static_cast<muse_link_tokens_t*>(p_->AllocBig(sizeof(muse_link_tokens_t)));
  if (!tokens_) {
    running_ = false;
    return MUSE_LINK_ERR_NO_MEM;
  }
  cfg_ = cfg;
  api_root_ = api_root;
  endpoint_ = endpoint;
  stop_ = false;
  kick_ = false;
  refresh_tried_ = false;
  run_thread_ = p_->ThreadId();
  ML_LOGI("starting as %s (link.register %u bytes)%s", cfg->node_id, (unsigned)probe.size(),
          ML_DEV_INSECURE ? " [DEV: plaintext endpoints allowed]" : "");

  Loop();

  SetState(MUSE_LINK_STATE_STOPPED);
  std::memset(tokens_, 0, sizeof(*tokens_));
  p_->FreeBig(tokens_);
  tokens_ = nullptr;
  run_thread_ = 0;
  cfg_ = nullptr;
  running_ = false;
  return MUSE_LINK_OK;
}

void Service::GetStatus(muse_link_status_t* out) {
  std::memset(out, 0, sizeof(*out));
  out->state = state_.load();
  out->sessions = sessions_;
  out->invokes = invokes_;
  if (!running_) return;
  uint64_t now = GetPlatform().NowMs();
  uint64_t since = registered_at_;
  uint64_t wake = wake_at_;
  if (since && now > since) out->registered_for_s = static_cast<uint32_t>((now - since) / 1000);
  if (wake > now) out->retry_in_s = static_cast<uint32_t>((wake - now + 999) / 1000);
  std::lock_guard<std::mutex> lock(status_mu_);
  std::memcpy(out->vm_name, vm_name_, sizeof(vm_name_));
}

muse_link_err_t Service::Request(const muse_link_request_t* req, int* status_out, char* resp,
                                 size_t resp_cap, size_t* resp_len) {
  if (status_out) *status_out = 0;
  if (resp_len) *resp_len = 0;
  if (!req || !req->method || !*req->method || !req->path || req->path[0] != '/' ||
      (req->body_len && !req->body) || (resp_cap && !resp)) {
    return MUSE_LINK_ERR_FAILED;
  }
  if (!running_) return MUSE_LINK_ERR_NOT_CONNECTED;
  Platform& p = GetPlatform();
  // 会话任务自己在等响应的话，就没人收响应了。
  if (p.ThreadId() == run_thread_) return MUSE_LINK_ERR_FAILED;
  {
    std::lock_guard<std::mutex> lock(slot_.mu);
    if (!slot_.ready) return MUSE_LINK_ERR_NOT_CONNECTED;
    if (slot_.state != RequestSlot::kIdle) return MUSE_LINK_ERR_BUSY;
    slot_.req = req;
    slot_.resp = resp;
    slot_.resp_cap = resp_cap;
    slot_.resp_len = 0;
    slot_.status = 0;
    slot_.abandoned = false;
    slot_.state = RequestSlot::kPending;
  }
  uint64_t deadline = p.NowMs() + (req->timeout_ms ? req->timeout_ms : kDefaultRequestTimeoutMs);
  for (;;) {
    p.SleepMs(kRequestPollMs);
    std::lock_guard<std::mutex> lock(slot_.mu);
    if (slot_.abandoned) {
      // 超时时会话正在读我们的 body：等它发完才能走。
      if (slot_.state == RequestSlot::kSending) continue;
      if (slot_.state == RequestSlot::kDone) slot_.state = RequestSlot::kIdle;
      return MUSE_LINK_ERR_TIMEOUT;
    }
    if (slot_.state == RequestSlot::kDone) {
      slot_.state = RequestSlot::kIdle;
      if (status_out) *status_out = slot_.status;
      if (resp_len) *resp_len = slot_.resp_len;
      return slot_.result;
    }
    if (p.NowMs() < deadline) continue;
    if (slot_.state == RequestSlot::kPending) {
      slot_.state = RequestSlot::kIdle;
      return MUSE_LINK_ERR_TIMEOUT;
    }
    if (slot_.state == RequestSlot::kWaiting) {
      slot_.state = RequestSlot::kCancel;  // 会话会给这条流发 Reset
      return MUSE_LINK_ERR_TIMEOUT;
    }
    slot_.abandoned = true;
  }
}

muse_link_err_t Service::StreamOpen(const muse_link_request_t* req,
                                    const muse_link_stream_handlers_t* handlers,
                                    muse_link_stream_t* out) {
  if (out) *out = 0;
  if (!req || !req->method || !*req->method || !req->path || req->path[0] != '/' ||
      (req->body_len && !req->body) || !handlers || !handlers->on_end || !out) {
    return MUSE_LINK_ERR_FAILED;
  }
  if (!running_) return MUSE_LINK_ERR_NOT_CONNECTED;
  std::lock_guard<std::mutex> lock(streams_.mu);
  if (!streams_.ready) return MUSE_LINK_ERR_NOT_CONNECTED;
  for (StreamSlot& slot : streams_.slots) {
    if (slot.state != StreamSlot::kFree) continue;
    // 拷走请求：调用方返回后即可释放自己的缓冲。内存不足时 std::string 抛异常，这里接住。
    try {
      slot.method = req->method;
      slot.path = req->path;
      slot.content_type = req->content_type ? req->content_type : "";
      slot.accept = req->accept ? req->accept : "";
      slot.body.assign(static_cast<const char*>(req->body ? req->body : ""), req->body_len);
    } catch (...) {
      std::string().swap(slot.body);
      return MUSE_LINK_ERR_NO_MEM;
    }
    slot.gadget_api = req->gadget_api;
    slot.head_timeout_ms = req->timeout_ms ? req->timeout_ms : kDefaultRequestTimeoutMs;
    slot.handlers = *handlers;
    slot.stream_id = 0;
    slot.head_seen = false;
    slot.id = streams_.next_id++;
    if (streams_.next_id == 0) streams_.next_id = 1;
    slot.state = StreamSlot::kPending;
    *out = slot.id;
    return MUSE_LINK_OK;
  }
  return MUSE_LINK_ERR_BUSY;
}

void Service::StreamClose(muse_link_stream_t id) {
  if (!id) return;
  std::lock_guard<std::mutex> lock(streams_.mu);
  for (StreamSlot& slot : streams_.slots) {
    if (slot.id == id && (slot.state == StreamSlot::kPending || slot.state == StreamSlot::kOpen)) {
      slot.state = StreamSlot::kClosing;
    }
  }
}

}  // namespace
}  // namespace ml

// ---- 对外 C 接口 ---------------------------------------------------------------

extern "C" muse_link_err_t muse_link_run(const muse_link_config_t* config) {
  return ml::g_service.Run(config);
}

extern "C" void muse_link_stop(void) { ml::g_service.Stop(); }

extern "C" void muse_link_kick(void) { ml::g_service.Kick(); }

extern "C" muse_link_state_t muse_link_get_state(void) { return ml::g_service.state(); }

extern "C" void muse_link_get_status(muse_link_status_t* out) {
  if (out) ml::g_service.GetStatus(out);
}

extern "C" const char* muse_link_state_name(muse_link_state_t state) {
  switch (state) {
    case MUSE_LINK_STATE_STOPPED: return "stopped";
    case MUSE_LINK_STATE_UNPAIRED: return "unpaired";
    case MUSE_LINK_STATE_CONNECTING: return "connecting";
    case MUSE_LINK_STATE_REGISTERED: return "registered";
    case MUSE_LINK_STATE_WAITING: return "waiting";
    case MUSE_LINK_STATE_AUTH_FAILED: return "auth_failed";
    case MUSE_LINK_STATE_REMOVED: return "removed";
  }
  return "?";
}

extern "C" size_t muse_link_get_disconnects(muse_link_disconnect_t* out, size_t cap) {
  return out ? ml::g_service.GetDisconnects(out, cap) : 0;
}

extern "C" const char* muse_link_disc_reason_name(uint8_t reason) {
  switch (reason) {
    case MUSE_LINK_DISC_NONE: return "none";
    case MUSE_LINK_DISC_CONNECT_FAILED: return "connect_failed";
    case MUSE_LINK_DISC_UPGRADE_REFUSED: return "upgrade_refused";
    case MUSE_LINK_DISC_HANDSHAKE_FAILED: return "handshake_failed";
    case MUSE_LINK_DISC_PEER_EOF: return "peer_eof";
    case MUSE_LINK_DISC_READ_ERROR: return "read_error";
    case MUSE_LINK_DISC_WRITE_ERROR: return "write_error";
    case MUSE_LINK_DISC_CLOSE_FRAME: return "close_frame";
    case MUSE_LINK_DISC_WS_ERROR: return "ws_error";
    case MUSE_LINK_DISC_NOISE_ERROR: return "noise_error";
    case MUSE_LINK_DISC_CONTROL_ENDED: return "control_ended";
    case MUSE_LINK_DISC_RX_IDLE: return "rx_idle";
    case MUSE_LINK_DISC_REGISTER_REJECTED: return "register_rejected";
    case MUSE_LINK_DISC_UNPAIRED: return "unpaired";
    case MUSE_LINK_DISC_KICKED: return "kicked";
    case MUSE_LINK_DISC_STOPPED: return "stopped";
    case MUSE_LINK_DISC_LOCAL_ERROR: return "local_error";
  }
  return "?";
}

extern "C" muse_link_err_t muse_link_request(const muse_link_request_t* request, int* status_out,
                                             char* resp, size_t resp_cap, size_t* resp_len) {
  return ml::g_service.Request(request, status_out, resp, resp_cap, resp_len);
}

extern "C" muse_link_err_t muse_link_stream_open(const muse_link_request_t* request,
                                                 const muse_link_stream_handlers_t* handlers,
                                                 muse_link_stream_t* out) {
  return ml::g_service.StreamOpen(request, handlers, out);
}

extern "C" void muse_link_stream_close(muse_link_stream_t stream) { ml::g_service.StreamClose(stream); }
