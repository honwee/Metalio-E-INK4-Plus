/*
 * muse_link 的纯逻辑部分，见 ml_proto.h。
 * 协议参考 muse-gadget-sdk（Apache-2.0）：linux/src/musegadget/link_client.py
 *（MessageDecoder、DeviceDescription）、muse_api.py（fetch_vms、vm_session_id、
 * refresh_device_token）、service.py（select_vm、Backoff）。独立实现。
 * SPDX-License-Identifier: Apache-2.0
 */
#include "ml_proto.h"

#include <cstdlib>
#include <cstring>

#include "cJSON.h"

namespace ml {

// ---- 控制流拆包 ----------------------------------------------------------------

ControlDecoder::~ControlDecoder() { std::free(buf_); }

bool ControlDecoder::Feed(const uint8_t* data, size_t len, MessageFn fn, void* ctx) {
  while (len > 0) {
    if (skip_ > 0) {
      size_t n = len < skip_ ? len : skip_;
      data += n;
      len -= n;
      skip_ -= n;
      continue;
    }
    if (hdr_have_ < 4) {
      hdr_[hdr_have_++] = *data++;
      len--;
      if (hdr_have_ < 4) continue;
      need_ = uint32_t(hdr_[0]) | (uint32_t(hdr_[1]) << 8) | (uint32_t(hdr_[2]) << 16) |
              (uint32_t(hdr_[3]) << 24);
      body_have_ = 0;
      if (need_ == 0) {  // 保活
        hdr_have_ = 0;
      } else if (need_ > max_) {
        skip_ = need_;
        skipped_++;
        hdr_have_ = 0;
      }
      continue;
    }
    if (body_have_ == 0 && len >= need_) {
      // 整条消息都在这一块里：原地交出去，不拷贝。
      const char* json = reinterpret_cast<const char*>(data);
      size_t n = need_;
      data += n;
      len -= n;
      hdr_have_ = 0;
      if (!fn(ctx, json, n)) return true;
      continue;
    }
    if (buf_cap_ < need_) {
      uint8_t* grown = static_cast<uint8_t*>(std::realloc(buf_, need_));
      if (!grown) return false;
      buf_ = grown;
      buf_cap_ = need_;
    }
    size_t n = need_ - body_have_;
    if (n > len) n = len;
    std::memcpy(buf_ + body_have_, data, n);
    body_have_ += n;
    data += n;
    len -= n;
    if (body_have_ == need_) {
      hdr_have_ = 0;
      body_have_ = 0;
      if (!fn(ctx, reinterpret_cast<const char*>(buf_), need_)) return true;
    }
  }
  return true;
}

// ---- 配置校验 ------------------------------------------------------------------

static bool IsModelId(const char* s) {
  size_t n = s ? std::strlen(s) : 0;
  if (n < 1 || n > 64) return false;
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
  }
  return true;
}

static bool IsModelName(const char* s) {
  size_t n = s ? std::strlen(s) : 0;
  if (n < 1 || n > 128) return false;
  for (size_t i = 0; i < n; i++) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x20 || c > 0x7E || c == '"' || c == '\\') return false;
  }
  return true;
}

static bool NonEmpty(const char* s) { return s && *s; }

bool CheckConfig(const muse_link_config_t& cfg, std::string& why) {
  if (!NonEmpty(cfg.node_id)) return why = "node_id is empty", false;
  if (!NonEmpty(cfg.display_name)) return why = "display_name is empty", false;
  if (!NonEmpty(cfg.firmware_version)) return why = "firmware_version is empty", false;
  if (!IsModelId(cfg.model_id)) {
    return why = "model_id must be 1 to 64 lowercase letters, digits and hyphens", false;
  }
  if (!IsModelName(cfg.model_name)) {
    return why = "model_name must be 1 to 128 printable ASCII characters, without \" or \\", false;
  }
  if (cfg.guide) {
    size_t n = std::strlen(cfg.guide);
    if (n < 1 || n > MUSE_LINK_GUIDE_MAX) return why = "guide must be 1 to 4096 bytes", false;
  }
  if (!cfg.store.load || !cfg.store.save || !cfg.store.clear) {
    return why = "credential store callbacks are missing", false;
  }
  if (cfg.command_count && !cfg.commands) return why = "commands is NULL", false;
  for (size_t i = 0; i < cfg.command_count; i++) {
    const muse_link_command_t& c = cfg.commands[i];
    if (!NonEmpty(c.name) || !NonEmpty(c.description) || !c.handler) {
      return why = "a command lacks a name, description or handler", false;
    }
    if (std::strcmp(c.name, "device.guide") == 0) {
      return why = "device.guide is answered by the component; set config.guide", false;
    }
    for (size_t j = 0; j < i; j++) {
      if (std::strcmp(cfg.commands[j].name, c.name) == 0) {
        return why = "duplicate command name", false;
      }
    }
  }
  return true;
}

// ---- link.register -------------------------------------------------------------

static cJSON* ParamObject(const char* json) {
  if (!json || !*json) return cJSON_CreateObject();
  cJSON* obj = cJSON_Parse(json);
  if (obj && !cJSON_IsObject(obj)) {
    cJSON_Delete(obj);
    obj = nullptr;
  }
  return obj;
}

static bool AddCommand(cJSON* commands, const char* name, const char* description,
                       const char* required, const char* optional, uint32_t timeout_ms) {
  cJSON* cmd = cJSON_AddObjectToObject(commands, name);
  if (!cmd || !cJSON_AddStringToObject(cmd, "description", description)) return false;
  cJSON* req = ParamObject(required);
  if (!req || !cJSON_AddItemToObject(cmd, "required", req)) {
    cJSON_Delete(req);
    return false;
  }
  cJSON* opt = ParamObject(optional);
  if (!opt || !cJSON_AddItemToObject(cmd, "optional", opt)) {
    cJSON_Delete(opt);
    return false;
  }
  if (timeout_ms && !cJSON_AddNumberToObject(cmd, "timeout_ms", timeout_ms)) return false;
  return true;
}

std::string BuildRegister(const muse_link_config_t& cfg, const char* request_id, std::string& why) {
  std::string out;
  cJSON* root = cJSON_CreateObject();
  cJSON* params = cJSON_CreateObject();  // 最后才挂到 root 上，保持 type/id/method/params 的顺序
  bool ok = root && params && cJSON_AddStringToObject(root, "type", "req") &&
            cJSON_AddStringToObject(root, "id", request_id) &&
            cJSON_AddStringToObject(root, "method", "link.register") &&
            cJSON_AddStringToObject(params, "node_id", cfg.node_id) &&
            cJSON_AddStringToObject(params, "display_name", cfg.display_name) &&
            cJSON_AddStringToObject(params, "platform", "esp32") &&
            cJSON_AddStringToObject(params, "version", cfg.firmware_version) &&
            cJSON_AddStringToObject(params, "device_family", "gadget") &&
            cJSON_AddStringToObject(params, "model_id", cfg.model_id);
  cJSON* metadata = ok ? cJSON_AddObjectToObject(params, "metadata") : nullptr;
  ok = ok && metadata && cJSON_AddStringToObject(metadata, "model_name", cfg.model_name) &&
       cJSON_AddBoolToObject(params, "is_wakeup_supported", false);
  cJSON* commands = ok ? cJSON_AddObjectToObject(params, "commands_v2") : nullptr;
  ok = ok && commands;
  for (size_t i = 0; ok && i < cfg.command_count; i++) {
    const muse_link_command_t& c = cfg.commands[i];
    if (!AddCommand(commands, c.name, c.description, c.required_json, c.optional_json,
                    c.timeout_ms)) {
      why = std::string("command ") + c.name + ": required/optional must be JSON objects";
      ok = false;
    }
  }
  if (ok && cfg.guide) {
    ok = AddCommand(commands, "device.guide",
                    "This device's usage guide (Markdown): what it is, its controls and limits.",
                    nullptr, nullptr, 0);
  }
  if (ok && cJSON_AddItemToObject(root, "params", params)) {
    params = nullptr;  // 归 root 所有
    char* text = cJSON_PrintUnformatted(root);
    if (text) {
      out = text;
      cJSON_free(text);
    }
  }
  cJSON_Delete(params);
  cJSON_Delete(root);
  if (out.empty() && why.empty()) why = "out of memory building link.register";
  return out;
}

void FormatUuid(const uint8_t r[16], char out[37]) {
  static const char kHex[] = "0123456789abcdef";
  uint8_t b[16];
  std::memcpy(b, r, 16);
  b[6] = (b[6] & 0x0F) | 0x40;
  b[8] = (b[8] & 0x3F) | 0x80;
  size_t o = 0;
  for (int i = 0; i < 16; i++) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
    out[o++] = kHex[b[i] >> 4];
    out[o++] = kHex[b[i] & 0x0F];
  }
  out[o] = '\0';
}

std::string Printable(const char* text, size_t max_len) {
  std::string out;
  for (size_t i = 0; text && text[i] && i < max_len; i++) {
    unsigned char c = static_cast<unsigned char>(text[i]);
    out.push_back(c < 0x20 || c == 0x7F ? '?' : static_cast<char>(c));
  }
  return out;
}

// ---- fetch_vms -----------------------------------------------------------------

static bool Truthy(const cJSON* item) {
  if (!item || cJSON_IsNull(item) || cJSON_IsFalse(item)) return false;
  if (cJSON_IsString(item)) return item->valuestring && item->valuestring[0];
  if (cJSON_IsNumber(item)) return item->valuedouble != 0;
  return true;
}

static const char* Text(const cJSON* obj, const char* key) {
  const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
  return cJSON_IsString(item) && item->valuestring ? item->valuestring : "";
}

bool ParseVmList(const char* body, size_t len, std::vector<Vm>& out) {
  out.clear();
  cJSON* root = cJSON_ParseWithLength(body, len);
  if (!cJSON_IsObject(root)) {
    cJSON_Delete(root);
    return false;
  }
  const cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "vm_list");
  bool ok = !Truthy(cJSON_GetObjectItemCaseSensitive(root, "error_title")) &&
            !Truthy(cJSON_GetObjectItemCaseSensitive(root, "backend_error_code")) &&
            cJSON_IsArray(list);
  if (ok) {
    const cJSON* entry;
    cJSON_ArrayForEach(entry, list) {
      if (!cJSON_IsObject(entry)) continue;
      const char* url = Text(entry, "vm_ws_url");
      if (!*url) url = Text(entry, "vm_url");
      const char* token = Text(entry, "vm_auth_token");
      if (!*url || !*token) continue;
      Vm vm;
      vm.url = url;
      vm.auth_token = token;
      vm.name = Text(entry, "vm_name");
      vm.id = Text(entry, "vm_id");
      vm.is_default = Truthy(cJSON_GetObjectItemCaseSensitive(entry, "default"));
      out.push_back(std::move(vm));
    }
  }
  cJSON_Delete(root);
  return ok;
}

std::string VmSessionId(const Vm& vm) {
  if (!vm.id.empty()) return vm.id;
  size_t scheme = vm.url.find("://");
  if (scheme == std::string::npos) return "";
  size_t start = scheme + 3;
  size_t dot = vm.url.find('.', start);
  if (dot == std::string::npos || dot == start) return "";
  for (size_t i = start; i < dot; i++) {
    char c = vm.url[i];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
      return "";
    }
  }
  return vm.url.substr(start, dot - start);
}

const Vm* SelectVm(const std::vector<Vm>& vms, const char* preferred) {
  if (preferred && *preferred) {
    for (const Vm& vm : vms) {
      if (VmSessionId(vm) == preferred) return &vm;
    }
  }
  for (const Vm& vm : vms) {
    if (vm.is_default) return &vm;
  }
  return vms.empty() ? nullptr : &vms[0];
}

// ---- token 刷新 ----------------------------------------------------------------

std::string RefreshAuthorization(const char* refresh_token) {
  const char* raw = std::strrchr(refresh_token, ':');
  raw = raw ? raw + 1 : refresh_token;
  return std::string("Bearer hatch_refresh:") + raw;
}

std::string RefreshBody(const char* device_id, const char* sdk_token) {
  std::string out;
  cJSON* root = cJSON_CreateObject();
  if (root && cJSON_AddStringToObject(root, "device_id", device_id) &&
      (!NonEmpty(sdk_token) || cJSON_AddStringToObject(root, "sdk_token", sdk_token))) {
    char* text = cJSON_PrintUnformatted(root);
    if (text) {
      out = text;
      cJSON_free(text);
    }
  }
  cJSON_Delete(root);
  return out;
}

bool ParseTokenPair(const char* body, size_t len, std::string& access, std::string& refresh) {
  cJSON* root = cJSON_ParseWithLength(body, len);
  const cJSON* data = root;
  const cJSON* payload = cJSON_IsObject(root) ? cJSON_GetObjectItemCaseSensitive(root, "payload")
                                              : nullptr;
  if (cJSON_IsObject(payload)) data = payload;
  bool ok = false;
  if (cJSON_IsObject(data)) {
    access = Text(data, "access_token");
    refresh = Text(data, "refresh_token");
    ok = !access.empty() && !refresh.empty() && access.size() <= MUSE_LINK_TOKEN_MAX &&
         refresh.size() <= MUSE_LINK_TOKEN_MAX;
  }
  cJSON_Delete(root);
  return ok;
}

// ---- 地址 ----------------------------------------------------------------------

static bool CleanUrlText(const char* s) {
  for (; *s; s++) {
    unsigned char c = static_cast<unsigned char>(*s);
    if (c <= 0x20 || c == 0x7F) return false;
  }
  return true;
}

static bool SplitHostPort(const std::string& text, int default_port, std::string& host, int& port) {
  size_t colon = text.rfind(':');
  host = text.substr(0, colon);  // colon 为 npos 时取整串
  port = default_port;
  if (colon != std::string::npos) {
    const std::string digits = text.substr(colon + 1);
    if (digits.empty() || digits.size() > 5) return false;
    port = 0;
    for (char c : digits) {
      if (c < '0' || c > '9') return false;
      port = port * 10 + (c - '0');
    }
    if (port < 1 || port > 65535) return false;
  }
  if (host.empty()) return false;
  for (char c : host) {
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
          c == '.')) {
      return false;
    }
  }
  return true;
}

std::string Endpoint::HostHeader() const {
  if (port == (tls ? 443 : 80)) return host;
  return host + ":" + std::to_string(port);
}

bool ParseApiUrl(const char* url, bool allow_insecure, std::string& root, std::string& why) {
  if (!NonEmpty(url)) url = MUSE_LINK_DEFAULT_API_URL;
  if (!CleanUrlText(url)) return why = "api_url has spaces or control characters", false;
  std::string text = url;
  bool https = text.compare(0, 8, "https://") == 0;
  bool http = text.compare(0, 7, "http://") == 0;
  if (!https && !(http && allow_insecure)) {
    return why = http ? "api_url is http://, which needs MUSE_LINK_DEV_INSECURE"
                      : "api_url must start with https://",
           false;
  }
  size_t start = https ? 8 : 7;
  size_t slash = text.find('/', start);
  std::string host;
  int port;
  if (!SplitHostPort(text.substr(start, slash == std::string::npos ? slash : slash - start),
                     https ? 443 : 80, host, port)) {
    return why = "api_url has no valid host", false;
  }
  while (!text.empty() && text.back() == '/') text.pop_back();
  root = text;
  return true;
}

bool ParseNoiseHost(const char* in, bool allow_insecure, Endpoint& out, std::string& why) {
  if (!NonEmpty(in)) in = MUSE_LINK_DEFAULT_NOISE_HOST;
  if (!CleanUrlText(in)) return why = "noise_host has spaces or control characters", false;
  std::string text = in;
  out.tls = true;
  if (text.compare(0, 6, "wss://") == 0) {
    text.erase(0, 6);
  } else if (text.compare(0, 5, "ws://") == 0) {
    if (!allow_insecure) return why = "noise_host is ws://, which needs MUSE_LINK_DEV_INSECURE", false;
    out.tls = false;
    text.erase(0, 5);
  } else if (text.find("://") != std::string::npos) {
    return why = "noise_host must be a host name, or start with wss://", false;
  }
  size_t slash = text.find('/');
  if (slash != std::string::npos) text.erase(slash);
  if (!SplitHostPort(text, out.tls ? 443 : 80, out.host, out.port)) {
    return why = "noise_host has no valid host", false;
  }
  return true;
}

// ---- 退避 ----------------------------------------------------------------------

uint32_t Backoff::NextDelayMs() {
  uint32_t shift = failures < 16 ? failures : 16;
  uint64_t delay = uint64_t(kBackoffBaseMs) << shift;
  if (delay > kBackoffMaxMs) delay = kBackoffMaxMs;
  failures++;
  return delay > floor_ms ? static_cast<uint32_t>(delay) : floor_ms;
}

}  // namespace ml
