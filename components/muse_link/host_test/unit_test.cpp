/*
 * muse_link 纯逻辑部分的主机单元测试：WebSocket 编解码、控制流拆包、
 * link.register 生成、配置校验、fetch_vms 解析与 VM 选择、token 刷新、地址解析、退避。
 * 用法：unit_test [muse-gadget-sdk/protocols/test-vectors/vm-select-v1.json]
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "cJSON.h"
#include "ml_proto.h"
#include "ml_ws.h"

static int g_failed = 0;
static int g_checks = 0;
#define CHECK(cond)                                                      \
  do {                                                                   \
    g_checks++;                                                          \
    if (!(cond)) {                                                       \
      g_failed++;                                                        \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
    }                                                                    \
  } while (0)

using namespace ml;

// ---- WebSocket -----------------------------------------------------------------

// 服务端帧（不带掩码）。
static std::string ServerFrame(uint8_t first, const std::string& payload) {
  std::string f(1, static_cast<char>(first));
  if (payload.size() < 126) {
    f.push_back(static_cast<char>(payload.size()));
  } else if (payload.size() <= 0xFFFF) {
    f.push_back(126);
    f.push_back(static_cast<char>(payload.size() >> 8));
    f.push_back(static_cast<char>(payload.size()));
  } else {
    f.push_back(127);
    for (int s = 56; s >= 0; s -= 8) f.push_back(static_cast<char>(uint64_t(payload.size()) >> s));
  }
  return f + payload;
}

struct Seen {
  WsEvent::Kind kind;
  std::string data;
  uint16_t code;
};

// 把 wire 按 step 字节一块喂给解帧器，收集所有事件。
static std::vector<Seen> Decode(const std::string& wire, size_t step, size_t cap = 200000) {
  std::vector<uint8_t> buf(cap);
  WsDecoder dec;
  dec.Reset(buf.data(), buf.size());
  std::vector<Seen> out;
  for (size_t off = 0; off < wire.size();) {
    size_t n = std::min(step, wire.size() - off);
    size_t used_total = 0;
    while (used_total < n) {
      WsEvent ev;
      size_t used = dec.Feed(reinterpret_cast<const uint8_t*>(wire.data()) + off + used_total,
                             n - used_total, ev);
      used_total += used;
      if (ev.kind == WsEvent::kNone) break;
      Seen s{ev.kind, "", ev.close_code};
      if (ev.kind == WsEvent::kBinary || ev.kind == WsEvent::kText) {
        s.data.assign(reinterpret_cast<const char*>(buf.data()), ev.size);
      } else if (ev.kind == WsEvent::kPing || ev.kind == WsEvent::kPong) {
        s.data.assign(reinterpret_cast<const char*>(dec.control()), ev.size);
      }
      out.push_back(s);
      if (ev.kind == WsEvent::kError || ev.kind == WsEvent::kClose) return out;
    }
    off += n;
  }
  return out;
}

static void TestWs() {
  uint8_t seq[16];
  for (int i = 0; i < 16; i++) seq[i] = static_cast<uint8_t>(i);
  char key[25];
  WsMakeKey(seq, key);
  CHECK(std::strcmp(key, "AAECAwQFBgcICQoLDA0ODw==") == 0);

  char req[1024];
  int n = WsBuildUpgrade("/v1/noise", "vm 1&x", "gw.example", "tok", key, req, sizeof(req));
  CHECK(n > 0);
  std::string r(req, n > 0 ? n : 0);
  CHECK(r.find("GET /v1/noise?vm_id=vm%201%26x HTTP/1.1\r\n") == 0);
  CHECK(r.find("\r\nHost: gw.example\r\n") != std::string::npos);
  CHECK(r.find("\r\nAuthorization: Bearer tok\r\n") != std::string::npos);
  CHECK(r.find("\r\nSec-WebSocket-Key: AAECAwQFBgcICQoLDA0ODw==\r\n\r\n") != std::string::npos);
  CHECK(WsBuildUpgrade("/v1/noise", "vm", "h", "to\r\nk", key, req, sizeof(req)) == -1);
  CHECK(WsBuildUpgrade("/v1/noise", "", "h", "tok", key, req, sizeof(req)) == -1);
  CHECK(WsBuildUpgrade("/v1/noise", "vm", "h", "tok", key, req, 40) == -1);

  const char ok[] = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\nXY";
  CHECK(WsHttpStatus(ok, sizeof(ok) - 1) == 101);
  CHECK(WsFindHeadEnd(ok, sizeof(ok) - 1) == sizeof(ok) - 3);
  CHECK(WsHttpStatus("HTTP/1.1 401 Unauthorized\r\n", 27) == 401);
  CHECK(WsHttpStatus("garbage here ok", 15) == -1);
  CHECK(WsFindHeadEnd("HTTP/1.1 101 x\r\n", 16) == 0);

  // 客户端帧头：三种长度编码，都带掩码位。
  const uint8_t mask[4] = {1, 2, 3, 4};
  uint8_t hdr[kWsMaxHeader];
  CHECK(WsEncodeHeader(kWsBinary, 5, mask, hdr) == 6 && hdr[0] == 0x82 && hdr[1] == (0x80 | 5) &&
        std::memcmp(hdr + 2, mask, 4) == 0);
  CHECK(WsEncodeHeader(kWsBinary, 300, mask, hdr) == 8 && hdr[1] == (0x80 | 126) && hdr[2] == 1 &&
        hdr[3] == 44);
  CHECK(WsEncodeHeader(kWsBinary, 70000, mask, hdr) == 14 && hdr[1] == (0x80 | 127) &&
        hdr[7] == 1 && hdr[8] == 0x11 && hdr[9] == 0x70);
  CHECK(WsEncodeHeader(kWsPing, 0, mask, hdr) == 6 && hdr[0] == 0x89 && hdr[1] == 0x80);
  uint8_t data[5] = {'h', 'e', 'l', 'l', 'o'};
  WsMask(data, 5, mask);
  CHECK(data[0] == ('h' ^ 1) && data[4] == ('o' ^ 1));
  WsMask(data, 5, mask);
  CHECK(std::memcmp(data, "hello", 5) == 0);

  // 解帧：单帧、16 位与 64 位长度、分片中间夹 ping、文本、close；各种喂法结果一致。
  std::string big16(1000, 'a'), big64(70000, 'b');
  std::string wire = ServerFrame(0x82, "one") + ServerFrame(0x82, big16) + ServerFrame(0x82, big64) +
                     ServerFrame(0x02, "frag-") + ServerFrame(0x89, "pi") + ServerFrame(0x00, "men") +
                     ServerFrame(0x80, "ted") + ServerFrame(0x81, "text") + ServerFrame(0x8A, "") +
                     ServerFrame(0x82, "") + ServerFrame(0x88, std::string("\x03\xE8", 2) + "bye");
  for (size_t step : {size_t(1), size_t(7), size_t(4096), wire.size()}) {
    std::vector<Seen> ev = Decode(wire, step);
    CHECK(ev.size() == 9);
    if (ev.size() != 9) continue;
    CHECK(ev[0].kind == WsEvent::kBinary && ev[0].data == "one");
    CHECK(ev[1].kind == WsEvent::kBinary && ev[1].data == big16);
    CHECK(ev[2].kind == WsEvent::kBinary && ev[2].data == big64);
    CHECK(ev[3].kind == WsEvent::kPing && ev[3].data == "pi");
    CHECK(ev[4].kind == WsEvent::kBinary && ev[4].data == "frag-mented");
    CHECK(ev[5].kind == WsEvent::kText && ev[5].data == "text");
    CHECK(ev[6].kind == WsEvent::kPong);
    CHECK(ev[7].kind == WsEvent::kBinary && ev[7].data.empty());
    CHECK(ev[8].kind == WsEvent::kClose && ev[8].code == 1000);
  }
  // 超过缓冲的消息：报 TooLarge，后面的消息照常。
  std::vector<Seen> ev = Decode(ServerFrame(0x82, big16) + ServerFrame(0x82, "ok"), 3, 100);
  CHECK(ev.size() == 2 && ev[0].kind == WsEvent::kTooLarge && ev[1].kind == WsEvent::kBinary &&
        ev[1].data == "ok");
  // 协议错误：带掩码的服务端帧、没有开头的 continuation、消息没结束又来新消息、
  // 分片的控制帧、保留位、未知操作码。
  CHECK(Decode(std::string("\x82\x83", 2) + "abcdxyz", 2).back().kind == WsEvent::kError);
  CHECK(Decode(ServerFrame(0x80, "x"), 1).back().kind == WsEvent::kError);
  CHECK(Decode(ServerFrame(0x02, "a") + ServerFrame(0x82, "b"), 1).back().kind == WsEvent::kError);
  CHECK(Decode(ServerFrame(0x09, "x"), 1).back().kind == WsEvent::kError);
  CHECK(Decode(ServerFrame(0xC2, "x"), 1).back().kind == WsEvent::kError);
  CHECK(Decode(ServerFrame(0x83, "x"), 1).back().kind == WsEvent::kError);
  CHECK(Decode(ServerFrame(0x89, std::string(126, 'p')), 50).back().kind == WsEvent::kError);
  CHECK(Decode(ServerFrame(0x88, ""), 1).back().code == 1005);
}

// ---- 控制流拆包 -----------------------------------------------------------------

static std::string Framed(const std::string& json) {
  uint32_t n = static_cast<uint32_t>(json.size());
  std::string out;
  for (int i = 0; i < 4; i++) out.push_back(static_cast<char>(n >> (8 * i)));
  return out + json;
}

struct Collected {
  std::vector<std::string> messages;
  size_t stop_after = 0;
};

static bool Collect(void* ctx, const char* json, size_t len) {
  Collected* c = static_cast<Collected*>(ctx);
  c->messages.emplace_back(json, len);
  return c->stop_after == 0 || c->messages.size() < c->stop_after;
}

static void TestControlDecoder() {
  std::string a = "{\"a\":1}", b = "{\"b\":[1,2,3]}", c(5000, 'c');
  std::string wire = Framed(a) + Framed("") + Framed(b) + Framed(c) + Framed(a);
  for (size_t step : {size_t(1), size_t(3), size_t(11), size_t(4096), wire.size()}) {
    ControlDecoder dec;
    Collected got;
    for (size_t off = 0; off < wire.size(); off += step) {
      size_t n = std::min(step, wire.size() - off);
      CHECK(dec.Feed(reinterpret_cast<const uint8_t*>(wire.data()) + off, n, Collect, &got));
    }
    CHECK(got.messages.size() == 4);
    if (got.messages.size() != 4) continue;
    CHECK(got.messages[0] == a && got.messages[1] == b && got.messages[2] == c &&
          got.messages[3] == a);
  }
  // 超过上限的消息整条跳过，前后的消息不受影响。
  {
    ControlDecoder dec(100);
    Collected got;
    std::string w = Framed(a) + Framed(std::string(101, 'x')) + Framed(b);
    for (size_t off = 0; off < w.size(); off += 9) {
      dec.Feed(reinterpret_cast<const uint8_t*>(w.data()) + off, std::min<size_t>(9, w.size() - off),
               Collect, &got);
    }
    CHECK(got.messages.size() == 2 && got.messages[0] == a && got.messages[1] == b);
    CHECK(dec.skipped() == 1);
  }
  // 回调返回 false 就不再往下拆。
  {
    ControlDecoder dec;
    Collected got;
    got.stop_after = 1;
    std::string w = Framed(a) + Framed(b);
    dec.Feed(reinterpret_cast<const uint8_t*>(w.data()), w.size(), Collect, &got);
    CHECK(got.messages.size() == 1);
  }
}

// ---- 配置与 link.register --------------------------------------------------------

static bool StoreLoad(muse_link_tokens_t*, void*) { return false; }
static bool StoreSave(const muse_link_tokens_t*, void*) { return true; }
static void StoreClear(void*) {}
static void Handler(const char*, muse_link_reply_t*, void*) {}

static muse_link_config_t GoodConfig(const muse_link_command_t* commands, size_t count) {
  muse_link_config_t cfg = {};
  cfg.node_id = "gadget-abcdef";
  cfg.display_name = "墨水屏";
  cfg.model_id = "metalio-ink4-plus";
  cfg.model_name = "Metalio E-Ink4 Plus";
  cfg.firmware_version = "1.2.3";
  cfg.guide = "# Guide\n\nHello.";
  cfg.store.load = StoreLoad;
  cfg.store.save = StoreSave;
  cfg.store.clear = StoreClear;
  cfg.commands = commands;
  cfg.command_count = count;
  return cfg;
}

static void TestRegister() {
  const muse_link_command_t commands[] = {
      {"intel.show", "Show text on the e-ink screen.",
       "{\"text\":{\"type\":\"string\",\"description\":\"The text\"}}", nullptr, 60000, Handler,
       nullptr},
      {"plain", "No parameters.", nullptr, "", 0, Handler, nullptr},
  };
  muse_link_config_t cfg = GoodConfig(commands, 2);
  std::string why;
  CHECK(CheckConfig(cfg, why));
  std::string json = BuildRegister(cfg, "11111111-2222-4333-8444-555555555555", why);
  CHECK(!json.empty());
  cJSON* root = cJSON_Parse(json.c_str());
  CHECK(root != nullptr);
  auto text = [](const cJSON* o, const char* k) {
    const cJSON* i = cJSON_GetObjectItemCaseSensitive(o, k);
    return std::string(cJSON_IsString(i) ? i->valuestring : "<missing>");
  };
  const cJSON* params = cJSON_GetObjectItemCaseSensitive(root, "params");
  CHECK(text(root, "type") == "req" && text(root, "method") == "link.register");
  CHECK(text(root, "id") == "11111111-2222-4333-8444-555555555555");
  CHECK(text(params, "node_id") == "gadget-abcdef" && text(params, "display_name") == "墨水屏");
  CHECK(text(params, "platform") == "esp32" && text(params, "device_family") == "gadget");
  CHECK(text(params, "model_id") == "metalio-ink4-plus" && text(params, "version") == "1.2.3");
  CHECK(text(cJSON_GetObjectItemCaseSensitive(params, "metadata"), "model_name") ==
        "Metalio E-Ink4 Plus");
  CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(params, "is_wakeup_supported")));
  const cJSON* cmds = cJSON_GetObjectItemCaseSensitive(params, "commands_v2");
  CHECK(cJSON_GetArraySize(cmds) == 3);
  const cJSON* show = cJSON_GetObjectItemCaseSensitive(cmds, "intel.show");
  CHECK(text(show, "description") == "Show text on the e-ink screen.");
  CHECK(text(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(show, "required"),
                                              "text"),
             "type") == "string");
  CHECK(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(show, "optional")) == 0);
  CHECK(cJSON_GetObjectItemCaseSensitive(show, "timeout_ms")->valuedouble == 60000);
  const cJSON* plain = cJSON_GetObjectItemCaseSensitive(cmds, "plain");
  CHECK(cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(plain, "required")));
  CHECK(cJSON_GetObjectItemCaseSensitive(plain, "timeout_ms") == nullptr);
  const cJSON* guide = cJSON_GetObjectItemCaseSensitive(cmds, "device.guide");
  CHECK(cJSON_IsObject(guide) && cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(guide, "required")) == 0);
  cJSON_Delete(root);

  // 没有 guide 就不登记 device.guide。
  cfg.guide = nullptr;
  CHECK(BuildRegister(cfg, "x", why).find("device.guide") == std::string::npos);

  // required/optional 不是 JSON 对象：生成失败。
  muse_link_command_t bad[] = {{"bad", "d", "[1,2]", nullptr, 0, Handler, nullptr}};
  cfg = GoodConfig(bad, 1);
  why.clear();
  CHECK(BuildRegister(cfg, "x", why).empty() && !why.empty());
  bad[0].required_json = "{not json";
  CHECK(BuildRegister(cfg, "x", why).empty());

  // 配置校验。
  auto rejects = [&](void (*mutate)(muse_link_config_t&)) {
    muse_link_config_t c = GoodConfig(commands, 2);
    mutate(c);
    std::string w;
    return !CheckConfig(c, w) && !w.empty();
  };
  CHECK(rejects([](muse_link_config_t& c) { c.node_id = ""; }));
  CHECK(rejects([](muse_link_config_t& c) { c.display_name = nullptr; }));
  CHECK(rejects([](muse_link_config_t& c) { c.firmware_version = nullptr; }));
  CHECK(rejects([](muse_link_config_t& c) { c.model_id = "Metalio"; }));
  CHECK(rejects([](muse_link_config_t& c) { c.model_id = "a_b"; }));
  CHECK(rejects([](muse_link_config_t& c) { c.model_id = ""; }));
  CHECK(rejects([](muse_link_config_t& c) { c.model_name = "say \"hi\""; }));
  CHECK(rejects([](muse_link_config_t& c) { c.model_name = "back\\slash"; }));
  CHECK(rejects([](muse_link_config_t& c) { c.model_name = "墨水屏"; }));
  CHECK(rejects([](muse_link_config_t& c) { c.guide = ""; }));
  CHECK(rejects([](muse_link_config_t& c) { c.store.save = nullptr; }));
  static std::string long_guide(MUSE_LINK_GUIDE_MAX + 1, 'g');
  CHECK(rejects([](muse_link_config_t& c) { c.guide = long_guide.c_str(); }));
  static const muse_link_command_t dup[] = {{"a", "d", nullptr, nullptr, 0, Handler, nullptr},
                                            {"a", "d", nullptr, nullptr, 0, Handler, nullptr}};
  CHECK(rejects([](muse_link_config_t& c) { c.commands = dup; c.command_count = 2; }));
  static const muse_link_command_t own_guide[] = {
      {"device.guide", "d", nullptr, nullptr, 0, Handler, nullptr}};
  CHECK(rejects([](muse_link_config_t& c) { c.commands = own_guide; c.command_count = 1; }));
  static const muse_link_command_t no_handler[] = {{"a", "d", nullptr, nullptr, 0, nullptr, nullptr}};
  CHECK(rejects([](muse_link_config_t& c) { c.commands = no_handler; c.command_count = 1; }));

  uint8_t rnd[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  char uuid[37];
  FormatUuid(rnd, uuid);
  CHECK(std::strcmp(uuid, "ffffffff-ffff-4fff-bfff-ffffffffffff") == 0);
  CHECK(Printable("a\nb\x1b[0m") == "a?b?[0m");
}

// ---- fetch_vms 与 VM 选择 ---------------------------------------------------------

static void TestVms(const char* vectors_path) {
  const char body[] =
      "{\"vm_list\":["
      "{\"vm_name\":\"NoToken\",\"vm_url\":\"wss://a.example/\"},"
      "{\"vm_name\":\"Other\",\"vm_url\":\"wss://other-vm.example/\",\"vm_auth_token\":\"t1\"},"
      "\"junk\","
      "{\"vm_id\":\"vm-2\",\"vm_name\":\"Main\",\"vm_url\":\"wss://x.example/\","
      "\"vm_ws_url\":\"wss://ws.example/\",\"vm_auth_token\":\"t2\",\"default\":true}]}";
  std::vector<Vm> vms;
  CHECK(ParseVmList(body, sizeof(body) - 1, vms));
  CHECK(vms.size() == 2);
  if (vms.size() == 2) {
    CHECK(vms[0].name == "Other" && vms[0].auth_token == "t1" && !vms[0].is_default);
    CHECK(VmSessionId(vms[0]) == "other-vm");
    CHECK(vms[1].url == "wss://ws.example/" && vms[1].id == "vm-2" && vms[1].is_default);
    CHECK(SelectVm(vms, "") == &vms[1]);
    CHECK(SelectVm(vms, nullptr) == &vms[1]);
    CHECK(SelectVm(vms, "other-vm") == &vms[0]);
    CHECK(SelectVm(vms, "Other") == &vms[1]);  // 名字不是 id
    CHECK(SelectVm(vms, "gone") == &vms[1]);
  }
  const char err[] = "{\"error_title\":\"nope\",\"vm_list\":[]}";
  CHECK(!ParseVmList(err, sizeof(err) - 1, vms));
  CHECK(!ParseVmList("[]", 2, vms));
  CHECK(!ParseVmList("{}", 2, vms));
  CHECK(!ParseVmList("{\"vm_l", 6, vms));
  CHECK(ParseVmList("{\"vm_list\":[]}", 14, vms) && vms.empty() && SelectVm(vms, "x") == nullptr);
  Vm odd;
  odd.url = "wss://bad_label.example/";
  CHECK(VmSessionId(odd).empty());
  odd.url = "wss://nodot/";
  CHECK(VmSessionId(odd).empty());
  odd.url = "no-scheme.example";
  CHECK(VmSessionId(odd).empty());

  // SDK 公布的选择向量（ESP32 与 Linux 两个参考实现都对照它）。
  if (!vectors_path) {
    std::printf("NOTE: vm-select-v1.json not given; skipping the SDK's selection vectors\n");
    return;
  }
  std::ifstream in(vectors_path);
  std::stringstream ss;
  ss << in.rdbuf();
  cJSON* root = cJSON_Parse(ss.str().c_str());
  const cJSON* cases = cJSON_GetObjectItemCaseSensitive(root, "cases");
  CHECK(cJSON_IsArray(cases) && cJSON_GetArraySize(cases) > 0);
  int ran = 0;
  const cJSON* c;
  cJSON_ArrayForEach(c, cases) {
    std::vector<Vm> list;
    const cJSON* v;
    cJSON_ArrayForEach(v, cJSON_GetObjectItemCaseSensitive(c, "vms")) {
      Vm vm;
      auto get = [&](const char* k) {
        const cJSON* i = cJSON_GetObjectItemCaseSensitive(v, k);
        return std::string(cJSON_IsString(i) ? i->valuestring : "");
      };
      vm.id = get("vm_id");
      vm.name = get("vm_name");
      vm.url = get("vm_url");
      vm.is_default = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(v, "is_default"));
      list.push_back(vm);
    }
    const cJSON* pref = cJSON_GetObjectItemCaseSensitive(c, "preferred");
    const cJSON* expect = cJSON_GetObjectItemCaseSensitive(c, "expect");
    const Vm* chosen = SelectVm(list, cJSON_IsString(pref) ? pref->valuestring : nullptr);
    const cJSON* name = cJSON_GetObjectItemCaseSensitive(expect, "vm_name");
    const cJSON* sid = cJSON_GetObjectItemCaseSensitive(expect, "session_id");
    bool ok;
    if (!cJSON_IsObject(expect) || !cJSON_IsString(name)) {
      ok = chosen == nullptr;
    } else {
      ok = chosen && chosen->name == name->valuestring &&
           (!cJSON_IsString(sid) || VmSessionId(*chosen) == sid->valuestring);
    }
    if (!ok) {
      const cJSON* title = cJSON_GetObjectItemCaseSensitive(c, "name");
      std::printf("vector failed: %s\n", cJSON_IsString(title) ? title->valuestring : "?");
    }
    CHECK(ok);
    ran++;
  }
  std::printf("vm-select vectors: %d cases\n", ran);
  cJSON_Delete(root);
}

// ---- token、地址、退避 ------------------------------------------------------------

static void TestMisc() {
  CHECK(RefreshAuthorization("abc") == "Bearer hatch_refresh:abc");
  CHECK(RefreshAuthorization("hatch_refresh:abc") == "Bearer hatch_refresh:abc");
  CHECK(RefreshBody("gadget-1", nullptr) == "{\"device_id\":\"gadget-1\"}");
  CHECK(RefreshBody("gadget-1", "") == "{\"device_id\":\"gadget-1\"}");
  CHECK(RefreshBody("gadget-1", "mgst_x") == "{\"device_id\":\"gadget-1\",\"sdk_token\":\"mgst_x\"}");

  std::string a, r;
  const char plain[] = "{\"access_token\":\"A\",\"refresh_token\":\"R\"}";
  CHECK(ParseTokenPair(plain, sizeof(plain) - 1, a, r) && a == "A" && r == "R");
  const char wrapped[] = "{\"payload\":{\"access_token\":\"A2\",\"refresh_token\":\"R2\"}}";
  CHECK(ParseTokenPair(wrapped, sizeof(wrapped) - 1, a, r) && a == "A2" && r == "R2");
  const char half[] = "{\"access_token\":\"A\"}";
  CHECK(!ParseTokenPair(half, sizeof(half) - 1, a, r));
  CHECK(!ParseTokenPair("nope", 4, a, r));
  std::string huge = "{\"access_token\":\"" + std::string(MUSE_LINK_TOKEN_MAX + 1, 'a') +
                     "\",\"refresh_token\":\"R\"}";
  CHECK(!ParseTokenPair(huge.data(), huge.size(), a, r));

  std::string root, why;
  CHECK(ParseApiUrl(nullptr, false, root, why) && root == "https://api.muse.ai");
  CHECK(ParseApiUrl("https://api.example:8443/base/", false, root, why) &&
        root == "https://api.example:8443/base");
  CHECK(!ParseApiUrl("http://192.168.1.5:8780", false, root, why));
  CHECK(ParseApiUrl("http://192.168.1.5:8780", true, root, why) && root == "http://192.168.1.5:8780");
  CHECK(!ParseApiUrl("ftp://x", true, root, why));
  CHECK(!ParseApiUrl("https://", false, root, why));
  CHECK(!ParseApiUrl("https://a b", false, root, why));
  CHECK(!ParseApiUrl("https://user@host", false, root, why));

  Endpoint ep;
  CHECK(ParseNoiseHost(nullptr, false, ep, why) && ep.host == "hatch.metaaivm.com" && ep.port == 443 &&
        ep.tls && ep.HostHeader() == "hatch.metaaivm.com");
  CHECK(ParseNoiseHost("wss://edge.example:8443/", false, ep, why) && ep.host == "edge.example" &&
        ep.port == 8443 && ep.tls && ep.HostHeader() == "edge.example:8443");
  CHECK(ParseNoiseHost("edge.example:444", false, ep, why) && ep.port == 444 && ep.tls);
  CHECK(!ParseNoiseHost("ws://192.168.1.5:8781", false, ep, why));
  CHECK(ParseNoiseHost("ws://192.168.1.5:8781", true, ep, why) && !ep.tls && ep.port == 8781 &&
        ep.HostHeader() == "192.168.1.5:8781");
  CHECK(ParseNoiseHost("ws://h", true, ep, why) && ep.port == 80 && ep.HostHeader() == "h");
  CHECK(!ParseNoiseHost("https://h", true, ep, why));
  CHECK(!ParseNoiseHost("h:99999", false, ep, why));
  CHECK(!ParseNoiseHost("h:", false, ep, why));
  CHECK(!ParseNoiseHost("h\r\nX: y", false, ep, why));

  Backoff b;
  const uint32_t expect[] = {2000, 4000, 8000, 16000, 32000, 60000, 60000};
  for (uint32_t e : expect) CHECK(b.NextDelayMs() == e);
  b.Reset();
  b.floor_ms = kAuthBackoffMinMs;
  CHECK(b.NextDelayMs() == 15000 && b.NextDelayMs() == 15000 && b.NextDelayMs() == 15000 &&
        b.NextDelayMs() == 16000);
  for (int i = 0; i < 100; i++) CHECK(b.NextDelayMs() <= kBackoffMaxMs);
}

int main(int argc, char** argv) {
  TestWs();
  TestControlDecoder();
  TestRegister();
  TestVms(argc > 1 ? argv[1] : nullptr);
  TestMisc();
  std::printf("%s: %d checks, %d failed\n", g_failed ? "FAILED" : "PASSED", g_checks, g_failed);
  return g_failed ? 1 : 0;
}
