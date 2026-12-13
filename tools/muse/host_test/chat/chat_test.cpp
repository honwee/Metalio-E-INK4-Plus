// muse_chat.cc（Muse 对话业务层）的主机端到端测试：真实的 muse_link 会话层 + tools/muse/fake_vm.py，
// ESP-IDF / FreeRTOS / 音频 / NVS 换成 stubs/ 里的桩。覆盖：主聊天订阅与历史、文字发送与流式回复、
// 手机上的对话出现在本机、会话列表（从历史聚合）、打开旁聊、主聊天的提示订阅、新建旁聊（404 → 先发后订阅 →
// 补取历史）、语音便签（WAV + base64）、录音太短、语音模式下的 TTS（流式取 MP3 → minimp3 → PlayPcm）。
// 用法：chat_test <api_url> <noise_host>（由 run.sh 启动假服务）
// SPDX-License-Identifier: Apache-2.0
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "business/muse/muse_chat.h"
#include "muse_link.h"
#include "sysmgmt/audio/audio_runtime.h"

std::string HostNvsGet(const std::string& key);

static int g_failed = 0;
#define CHECK(cond)                                                 \
  do {                                                              \
    if (!(cond)) {                                                  \
      g_failed++;                                                   \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
    }                                                               \
  } while (0)

static bool WaitUntil(const std::function<bool()>& cond, int seconds) {
  for (int i = 0; i < seconds * 20; i++) {
    if (cond()) return true;
    usleep(50000);
  }
  return false;
}

static bool Load(muse_link_tokens_t* out, void*) {
  std::memset(out, 0, sizeof(*out));
  std::snprintf(out->access_token, sizeof(out->access_token), "fake-access-0");
  std::snprintf(out->refresh_token, sizeof(out->refresh_token), "fake-refresh-0");
  return true;
}
static bool Save(const muse_link_tokens_t*, void*) { return true; }
static void Clear(void*) {}

static void Marker(const char* path) {
  muse_link_request_t req = {};
  req.method = "POST";
  req.path = path;
  req.body = "{}";
  req.body_len = 2;
  req.timeout_ms = 10000;
  char buf[256];
  size_t len = 0;
  int status = 0;
  muse_link_request(&req, &status, buf, sizeof(buf), &len);
}

static const MuseChatEntry* Last(const std::vector<MuseChatEntry>& entries, MuseChatRole role) {
  for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
    if (it->role == role) return &*it;
  }
  return nullptr;
}

static const char kReply[] = "好的，这是假 Muse 的流式回复，第二句话在这里。";

// 等本机这一轮结束：回到 Idle，最后一条是完整的回复
static bool WaitTurnDone(int seconds) {
  return WaitUntil(
      [] {
        const MuseChatStatus st = MuseChatGetStatus();
        if (st.phase != MuseChatPhase::Idle) return false;
        const auto entries = MuseChatGetEntries();
        return !entries.empty() && entries.back().role == MuseChatRole::Assistant && entries.back().done &&
               entries.back().text == kReply;
      },
      seconds);
}

static void Dump(const char* what) {
  const MuseChatStatus st = MuseChatGetStatus();
  std::printf("  [%s] sub=%s phase=%s rec=%s err=%s entries=%u events=%u deltas=%u sends=%u sessions=%u watch=%d\n",
              what, MuseChatSubStateName(st.sub), MuseChatPhaseName(st.phase), MuseChatRecStateName(st.rec),
              MuseChatErrorName(st.error), st.entries, st.events, st.turn_deltas, st.sends, st.sessions,
              st.watch_state);
}

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <api_url> <noise_host>\n", argv[0]);
    return 2;
  }
  setvbuf(stdout, nullptr, _IOLBF, 0);
  muse_link_config_t cfg = {};
  cfg.api_url = argv[1];
  cfg.noise_host = argv[2];
  cfg.node_id = "gadget-chat01";
  cfg.display_name = "Chat test";
  cfg.model_id = "metalio-ink4-plus";
  cfg.model_name = "Metalio E-Ink4 Plus";
  cfg.firmware_version = "0.0.0-chattest";
  cfg.store = {Load, Save, Clear, nullptr};
  std::thread runner([&] { muse_link_run(&cfg); });
  CHECK(WaitUntil([] { return muse_link_get_state() == MUSE_LINK_STATE_REGISTERED; }, 30));

  // 1. 页面在前台：订阅主聊天并取历史（只要主聊天的两条，不混进旁聊）
  MuseChatSetForeground(true);
  CHECK(WaitUntil([] { return MuseChatGetStatus().sub == MuseChatSubState::Open; }, 15));
  CHECK(WaitUntil([] { return MuseChatGetEntries().size() == 2; }, 15));
  {
    const auto entries = MuseChatGetEntries();
    CHECK(entries.size() == 2 && entries[0].text == "今天有什么安排" && entries[0].role == MuseChatRole::User);
    CHECK(entries.size() == 2 && entries[1].role == MuseChatRole::Assistant && entries[1].done);
  }
  Dump("history");

  // 2. 发文字：流式回复累加，回复完成后回到 Idle
  CHECK(MuseChatSendText("第一句：你好") == MuseChatError::None);
  CHECK(MuseChatSendText("又一句") == MuseChatError::Busy);  // 上一条还没发出
  CHECK(WaitUntil([] { return MuseChatGetStatus().phase == MuseChatPhase::Replying; }, 15));
  CHECK(WaitTurnDone(20));
  {
    const MuseChatStatus st = MuseChatGetStatus();
    CHECK(st.turn_deltas == 4);
    CHECK(st.last_http_status == 200);
    const auto entries = MuseChatGetEntries();
    const MuseChatEntry* user = entries.size() >= 2 ? &entries[entries.size() - 2] : nullptr;
    CHECK(user && user->from_device && !user->pending && !user->failed && user->id == "fake-msg-1");
    CHECK(entries.back().parent == "fake-msg-1");
  }
  Dump("text");

  // 3. 手机上的一轮也出现在这里
  Marker("/chat-phase-remote");
  CHECK(WaitUntil(
      [] {
        const auto entries = MuseChatGetEntries();
        for (size_t i = 0; i + 1 < entries.size(); i++) {
          if (entries[i].text == "手机上的一句话" && !entries[i].from_device && entries[i + 1].done &&
              entries[i + 1].role == MuseChatRole::Assistant) {
            return true;
          }
        }
        return false;
      },
      20));

  // 4. 会话列表：主聊天在最前，两个旁聊（标题取第一条用户消息）
  MuseChatRefreshSessions();
  CHECK(WaitUntil([] { return !MuseChatGetStatus().sessions_loading; }, 20));
  {
    const auto sessions = MuseChatGetSessions();
    CHECK(sessions.size() == 3);
    CHECK(!sessions.empty() && sessions[0].main && sessions[0].messages >= 4);
    bool trip = false, notes = false;
    for (const auto& s : sessions) {
      trip |= s.id == "trip-123" && s.title.rfind("帮我规划", 0) == 0 && s.messages == 2;
      notes |= s.id == "notes-456";
    }
    CHECK(trip && notes);
  }
  Dump("sessions");

  // 5. 打开旁聊：订阅它、取它自己的历史；前台看旁聊时另开主聊天的提示订阅
  CHECK(MuseChatOpenSession("trip-123", "旅行计划"));
  CHECK(WaitUntil([] { return MuseChatGetStatus().sub == MuseChatSubState::Open; }, 15));
  CHECK(WaitUntil([] { return MuseChatGetEntries().size() == 2; }, 15));
  CHECK(MuseChatGetEntries().size() == 2 && MuseChatGetEntries()[0].text == "帮我规划一个上海三日旅行计划吧");
  CHECK(MuseChatGetStatus().title == "旅行计划");
  CHECK(WaitUntil([] { return MuseChatGetStatus().watch_state == 2; }, 15));
  Marker("/chat-phase-watch");
  CHECK(WaitUntil([] { return MuseChatGetStatus().main_unseen >= 2; }, 20));  // message.user + message.assistant
  Dump("side");

  // 6. 在旁聊里发：body 带 session_id，回复只来自这个会话
  CHECK(MuseChatSendText("旁聊里问一句") == MuseChatError::None);
  CHECK(WaitTurnDone(20));

  // 7. 新建旁聊：404（服务端还没有）→ 第一条消息创建它 → 再订阅、补取历史
  const std::string fresh = MuseChatNewSideChat("测试旁聊");
  CHECK(fresh.size() == 36);
  CHECK(WaitUntil([] { return MuseChatGetStatus().sub == MuseChatSubState::Missing; }, 15));
  CHECK(MuseChatGetEntries().empty());
  CHECK(MuseChatSendText("新旁聊第一句") == MuseChatError::None);
  CHECK(WaitTurnDone(25));
  CHECK(WaitUntil([] { return MuseChatGetStatus().sub == MuseChatSubState::Open; }, 15));
  {
    const auto entries = MuseChatGetEntries();
    int replies = 0;
    for (const auto& e : entries) replies += e.role == MuseChatRole::Assistant;
    CHECK(replies == 1);  // 流里收到的与补取的历史按 id 去重
  }
  CHECK(HostNvsGet("muse/chat_titles").find(fresh) != std::string::npos);
  MuseChatRefreshSessions();
  CHECK(WaitUntil([] { return !MuseChatGetStatus().sessions_loading; }, 20));
  {
    bool found = false;
    for (const auto& s : MuseChatGetSessions()) {
      found |= s.id == fresh && s.title == "测试旁聊" && s.messages >= 2;
    }
    CHECK(found);
  }
  Dump("new side chat");

  // 8. 语音便签（回到主聊天）：1.5 秒的 16kHz PCM → WAV → base64，转写回来替换本地占位
  CHECK(MuseChatOpenSession(""));
  CHECK(WaitUntil([] { return MuseChatGetStatus().sub == MuseChatSubState::Open; }, 15));
  CHECK(WaitUntil([] { return MuseChatGetStatus().watch_state == 0; }, 5));
  CHECK(MuseChatRecordStart() == MuseChatError::None);
  CHECK(WaitUntil([] { return MuseChatGetStatus().rec == MuseChatRecState::Recording; }, 5));
  usleep(1500000);
  CHECK(MuseChatGetStatus().level > 0);
  const uint32_t sends_before_voice = MuseChatGetStatus().sends;
  MuseChatRecordStop(true);
  // 先等这条语音真的发出去（否则上一轮的完成状态会让下面的等待立刻成立）
  CHECK(WaitUntil([&] { return MuseChatGetStatus().sends > sends_before_voice; }, 10));
  CHECK(WaitTurnDone(25));
  {
    const MuseChatStatus st = MuseChatGetStatus();
    CHECK(st.last_voice_bytes > 44 + 40000 && st.last_voice_bytes < 44 + 60000);
    const auto entries = MuseChatGetEntries();
    const MuseChatEntry* user = entries.size() >= 2 ? &entries[entries.size() - 2] : nullptr;
    CHECK(user && user->voice && user->text == "（语音转写）今天天气怎么样");
  }
  Dump("voice note");

  // 9. 太短的录音不发
  const uint32_t sends = MuseChatGetStatus().sends;
  CHECK(MuseChatRecordStart() == MuseChatError::None);
  CHECK(WaitUntil([] { return MuseChatGetStatus().rec == MuseChatRecState::Recording; }, 5));
  usleep(200000);
  MuseChatRecordStop(true);
  CHECK(WaitUntil([] { return MuseChatGetStatus().rec == MuseChatRecState::Idle; }, 5));
  CHECK(MuseChatGetStatus().error == MuseChatError::TooShort && MuseChatGetStatus().sends == sends);

  // 10. 语音模式：请求 voice 模态，回复后自动朗读（流式取 MP3 → minimp3 → PlayPcm）
  g_played_samples = 0;
  MuseChatSetVoiceMode(true);
  CHECK(MuseChatSendText("讲个笑话") == MuseChatError::None);
  CHECK(WaitTurnDone(25));
  CHECK(WaitUntil([] { return g_played_samples.load() > 30000 && !MuseChatGetStatus().tts_active; }, 20));
  CHECK(g_play_rate.load() == 24000);
  std::printf("  [tts] played %zu samples at %d Hz\n", g_played_samples.load(), g_play_rate.load());
  MuseChatSetVoiceMode(false);
  CHECK(g_audio_acquires.load() >= 3 && g_audio_releases.load() >= 3);

  Marker("/chat-done");
  usleep(300000);
  muse_link_stop();
  runner.join();
  std::printf("%s (chat): %d failed\n", g_failed ? "FAILED" : "PASSED", g_failed);
  return g_failed ? 1 : 0;
}
