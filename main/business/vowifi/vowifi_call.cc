#include "business/vowifi/vowifi_call.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <vector>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "boards/common/audio/bluetooth/bluetooth_audio.h"
#include "business/vowifi/vowifi_service.h"
#include "infra/tasks/task_create.h"
#include "sysmgmt/audio/audio_runtime.h"

static constexpr const char* kTag = "VoWiFiCall";
static constexpr size_t kMaxEvents = 16;
static constexpr size_t kMaxTexts = 16;
static constexpr size_t kMaxUplinkFrames = 25;  // 500 ms：网络一时写不出去时先攒着，拥塞时丢最旧的
static constexpr size_t kMaxProbeEchoes = 100;  // 探测回送队列（2 s）
static constexpr int kIdleSliceMs = 500;
static constexpr int kCallSliceMs = 10;          // 通话中读等待片：上行帧最多多等 10 ms
static constexpr uint32_t kAudioStackBytes = 6 * 1024;
static constexpr UBaseType_t kAudioPriority = 8;
// 通话/探测中 vowifi 任务（TLS 收发）的优先级：原来是 3，会被界面刷新等任务压住，下行成串处理、上行帧积压被丢
static constexpr UBaseType_t kBoostPriority = 7;
static constexpr uint64_t kProbeStartWaitMs = 5000;  // 发出 start 后等中继 started 的上限
static constexpr uint64_t kProbeGraceMs = 8000;      // 预定时长之外再等 ended 的时间

using UplinkFrame = std::vector<uint8_t>;

static std::mutex s_mutex;                // 保护以下队列与抖动缓冲
static std::deque<VowifiCallEvent> s_events;
static std::deque<std::string> s_texts;   // 待发控制消息
static std::deque<UplinkFrame> s_uplink;  // 待发上行媒体帧
// 自适应抖动缓冲约 8 KB，首次通话时放进 PSRAM（音频任务每 20 ms 访问一次，PSRAM 足够快）
static vowifi::AdaptiveJitterBuffer* s_jitter = nullptr;
static void (*s_listener)() = nullptr;
static uint32_t s_uplink_peak = 0;

static std::atomic<bool> s_net_tune{true};
// 媒体探测：结果快照与待发回送在 s_mutex 下；记录器只在 vowifi 任务里用
static VowifiProbeResult s_probe;
static bool s_probe_start_pending = false;
static bool s_probe_abort = false;
static uint64_t s_probe_deadline_ms = 0;
static std::deque<UplinkFrame> s_probe_echo;
static std::atomic<bool> s_probe_active{false};
static vowifi::ProbeRecorder s_probe_rec;
// 优先级提升只在 vowifi 任务里改
static bool s_boosted = false;
static UBaseType_t s_base_priority = 0;

static std::atomic<bool> s_link_up{false};
static std::atomic<uint16_t> s_media_call{0};   // 正在收发媒体的通话 ID，0 = 无
static std::atomic<uint8_t> s_media_codec{vowifi::kCodecPcma};
static std::atomic<bool> s_muted{false};
static std::atomic<bool> s_audio_stop{false};
static std::atomic<bool> s_audio_running{false};
static uint32_t s_uplink_dropped = 0;

static void Notify() {
    void (*listener)() = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        listener = s_listener;
    }
    if (listener != nullptr) {
        listener();
    }
}

static void PushEvent(VowifiCallEvent&& ev) {
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_events.size() >= kMaxEvents) {
            s_events.pop_front();
        }
        s_events.push_back(std::move(ev));
    }
    Notify();
}

bool VowifiCallReady() {
    const VowifiSnapshot snap = VowifiGetSnapshot();
    return snap.link == VowifiLinkState::Connected && snap.server_state == "registered" && s_link_up.load();
}

bool VowifiCallLinkUp() {
    return s_link_up.load();
}

void VowifiCallSetListener(void (*listener)()) {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_listener = listener;
}

bool VowifiCallTakeEvent(VowifiCallEvent& ev) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_events.empty()) {
        return false;
    }
    ev = std::move(s_events.front());
    s_events.pop_front();
    return true;
}

void VowifiCallReset() {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_events.clear();
    s_texts.clear();
    s_uplink.clear();
}

uint16_t VowifiCallNewId() {
    uint16_t id = 0;
    while (id == 0) {
        id = static_cast<uint16_t>(esp_random());
    }
    return id;
}

bool VowifiCallSend(const vowifi::CallMsg& msg) {
    std::string text = vowifi::EncodeCallMsg(msg);
    if (text.empty()) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_texts.size() >= kMaxTexts) {
            return false;
        }
        s_texts.push_back(std::move(text));
    }
    ESP_LOGI(kTag, "operation=send type=%s call=%u", msg.type.c_str(), static_cast<unsigned>(msg.call));  // 不记号码
    return true;
}

void VowifiCallSetMuted(bool muted) {
    s_muted.store(muted);
}

bool VowifiCallMuted() {
    return s_muted.load();
}

// ---------- 会话侧（vowifi 任务） ----------

static void OnProbeReport(const vowifi::ProbeReport& rep);
static void OnProbeFrame(const uint8_t* data, size_t len);

void VowifiCallOnTyped(const char* text, size_t len) {
    static constexpr char kProbeType[] = "\"media_probe\"";
    if (std::search(text, text + len, kProbeType, kProbeType + sizeof(kProbeType) - 1) != text + len) {
        vowifi::ProbeReport rep;
        if (vowifi::ParseProbeReport(text, len, rep)) {
            OnProbeReport(rep);
            return;
        }
    }
    vowifi::CallMsg msg;
    if (!vowifi::ParseCallMsg(text, len, msg)) {
        return;  // status 以外、不认识的 type：忽略
    }
    VowifiCallEvent ev;
    ev.call = msg.call;
    if (msg.type == vowifi::kCallInvite) {
        ev.kind = VowifiCallEvent::Kind::Invite;
        ev.from = std::move(msg.from);
        ESP_LOGI(kTag, "operation=invite call=%u has_number=%d", static_cast<unsigned>(msg.call), ev.from.empty() ? 0 : 1);
    } else {
        ev.kind = VowifiCallEvent::Kind::State;
        ev.state = std::move(msg.state);
        ev.reason = std::move(msg.reason);
        ev.codec = std::move(msg.codec);
        ESP_LOGI(kTag, "operation=state call=%u state=%s reason=%s", static_cast<unsigned>(msg.call), ev.state.c_str(),
                 ev.reason.c_str());
    }
    PushEvent(std::move(ev));
}

void VowifiCallOnBinary(const uint8_t* data, size_t len) {
    if (len != 0 && data[0] == vowifi::kMediaKindProbe) {
        OnProbeFrame(data, len);
        return;
    }
    vowifi::MediaFrame f;
    const uint16_t call = s_media_call.load();
    if (call == 0 || !vowifi::ParseMediaFrame(data, len, f) || f.call != call || f.codec != s_media_codec.load()) {
        return;
    }
    const uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_jitter != nullptr) {
        s_jitter->Push(f.seq, f.ts, f.payload, f.len, now_ms);
    }
}

bool VowifiNetTuned() {
    return s_net_tune.load();
}

// 在 vowifi 任务里调用
static void BoostPriority(bool want) {
    if (want == s_boosted) {
        return;
    }
    if (want) {
        s_base_priority = uxTaskPriorityGet(nullptr);
        vTaskPrioritySet(nullptr, std::max(kBoostPriority, s_base_priority));
    } else {
        vTaskPrioritySet(nullptr, s_base_priority);
    }
    s_boosted = want;
    ESP_LOGI(kTag, "operation=net_priority boosted=%d", want ? 1 : 0);
}

// ---------- 媒体探测（vowifi 任务） ----------

const char* VowifiProbeStateName(VowifiProbeResult::State s) {
    switch (s) {
        case VowifiProbeResult::State::Requested: return "requested";
        case VowifiProbeResult::State::Running: return "running";
        case VowifiProbeResult::State::Done: return "done";
        case VowifiProbeResult::State::Failed: return "failed";
        default: return "idle";
    }
}

static unsigned Ms(float v) {
    return static_cast<unsigned>(v + 0.5f);
}

static void FinishProbe(bool ok, const char* reason) {
    s_probe_active.store(false);
    const vowifi::ProbeRecorder::Summary sum = s_probe_rec.Summarize();
    s_probe_rec.Clear();
    VowifiProbeResult res;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_probe.down = sum;
        s_probe.state = ok ? VowifiProbeResult::State::Done : VowifiProbeResult::State::Failed;
        s_probe.reason = reason != nullptr ? reason : "";
        s_probe_echo.clear();
        s_probe_start_pending = false;
        s_probe_abort = false;
        res = s_probe;
    }
    s_net_tune.store(true);
    // 只有计数与毫秒，不含号码与地址
    ESP_LOGI(kTag,
             "operation=media_probe result=%s reason=%s probe=%u secs=%u net=%s rx=%u missing=%u dup=%u "
             "echo_dropped=%u gap_ms=%u/%u/%u/%u delay_ms=%u/%u/%u/%u burst=%u,%u,%u,%u,%u,%u",
             ok ? "done" : "failed", res.reason.c_str(), unsigned(res.probe), unsigned(res.secs),
             res.legacy_net ? "legacy" : "tuned", unsigned(sum.received), unsigned(sum.missing),
             unsigned(sum.duplicates), unsigned(res.echo_dropped), Ms(sum.gap[0]), Ms(sum.gap[1]), Ms(sum.gap[2]),
             Ms(sum.gap[3]), Ms(sum.delay[0]), Ms(sum.delay[1]), Ms(sum.delay[2]), Ms(sum.delay[3]),
             unsigned(sum.burst[0]), unsigned(sum.burst[1]), unsigned(sum.burst[2]), unsigned(sum.burst[3]),
             unsigned(sum.burst[4]), unsigned(sum.burst[5]));
    ESP_LOGI(kTag,
             "operation=media_probe_playout legacy_gap=%u legacy_underrun=%u legacy_overflow=%u adaptive_gap=%u "
             "adaptive_underrun=%u adaptive_overflow=%u adaptive_dropped=%u adaptive_target_ms=%u "
             "adaptive_avg_depth_ms=%u legacy_avg_depth_ms=%u",
             unsigned(sum.legacy.gap_frames), unsigned(sum.legacy.underrun), unsigned(sum.legacy.overflow),
             unsigned(sum.adaptive.gap_frames), unsigned(sum.adaptive.underrun), unsigned(sum.adaptive.overflow),
             unsigned(sum.adaptive.dropped), unsigned(sum.adaptive.target_ms), unsigned(sum.adaptive.avg_depth_ms),
             unsigned(sum.legacy.avg_depth_ms));
    if (res.have_relay) {
        const vowifi::ProbeReport& r = res.relay;
        ESP_LOGI(kTag,
                 "operation=media_probe_relay sent=%u echoed=%u rtt_ms=%u/%u/%u/%u up_gap_ms=%u/%u/%u/%u "
                 "up_burst=%u,%u,%u,%u,%u,%u send_gap_max_ms=%u",
                 unsigned(r.sent), unsigned(r.echoed), Ms(r.rtt[0]), Ms(r.rtt[1]), Ms(r.rtt[2]), Ms(r.rtt[3]),
                 Ms(r.up_gap[0]), Ms(r.up_gap[1]), Ms(r.up_gap[2]), Ms(r.up_gap[3]), unsigned(r.up_burst[0]),
                 unsigned(r.up_burst[1]), unsigned(r.up_burst[2]), unsigned(r.up_burst[3]), unsigned(r.up_burst[4]),
                 unsigned(r.up_burst[5]), Ms(r.send_gap_max));
    }
}

static void OnProbeReport(const vowifi::ProbeReport& rep) {
    const uint64_t now = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (!s_probe_active.load()) {
        return;  // 已超时收尾后迟到的消息
    }
    if (rep.state == "started") {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_probe.state = VowifiProbeResult::State::Running;
        s_probe.probe = rep.probe;
        s_probe.secs = rep.secs;
        s_probe_deadline_ms = now + static_cast<uint64_t>(rep.secs) * 1000 + kProbeGraceMs;
        if (s_probe_rec.id() == 0) {
            s_probe_rec.SetId(rep.probe);
        }
        ESP_LOGI(kTag, "operation=media_probe stage=started probe=%u secs=%u", unsigned(rep.probe), unsigned(rep.secs));
    } else if (rep.state == "rejected") {
        FinishProbe(false, rep.reason.empty() ? "rejected" : rep.reason.c_str());
    } else if (rep.state == "ended") {
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            s_probe.relay = rep;
            s_probe.have_relay = true;
        }
        FinishProbe(true, "");
    }
}

static void OnProbeFrame(const uint8_t* data, size_t len) {
    if (!s_probe_active.load()) {
        return;
    }
    vowifi::ProbeFrame f;
    if (!vowifi::ParseProbeFrame(data, len, f) || !s_probe_rec.Record(f, esp_timer_get_time())) {
        return;
    }
    UplinkFrame echo(data, data + len);  // 原样回送
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_probe_echo.size() >= kMaxProbeEchoes) {
        s_probe_echo.pop_front();
        ++s_probe.echo_dropped;
    }
    s_probe_echo.push_back(std::move(echo));
}

// 每个读等待片调用：发出待发的 start、处理超时与被通话打断
static void ProbeTick() {
    const uint64_t now = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    bool begin = false;
    bool expired = false;
    bool aborted = false;
    uint32_t secs = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_probe_start_pending) {
            s_probe_start_pending = false;
            begin = true;
            secs = s_probe.secs;
        } else if (s_probe_active.load()) {
            aborted = s_probe_abort;
            expired = now > s_probe_deadline_ms;
        }
    }
    if (begin) {
        s_probe_rec.Begin(0, static_cast<size_t>(secs) * 50 + 50);
        std::lock_guard<std::mutex> lock(s_mutex);
        s_texts.push_back(vowifi::EncodeProbeStart(secs));
        s_probe_deadline_ms = now + kProbeStartWaitMs + static_cast<uint64_t>(secs) * 1000 + kProbeGraceMs;
        s_probe_active.store(true);
        ESP_LOGI(kTag, "operation=media_probe stage=request secs=%u net=%s", unsigned(secs),
                 s_net_tune.load() ? "tuned" : "legacy");
        return;
    }
    if (aborted) {
        FinishProbe(false, "call_started");
    } else if (expired) {
        FinishProbe(false, "timeout");
    }
}

bool VowifiProbeStart(uint32_t secs, bool legacy_net, const char** reason) {
    const char* why = nullptr;
    if (secs == 0 || secs > vowifi::kProbeMaxSecs) {
        why = "bad_secs";
    } else if (!s_link_up.load()) {
        why = "link_down";
    } else if (s_media_call.load() != 0 || s_audio_running.load()) {
        why = "in_call";
    }
    if (why == nullptr) {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_probe_active.load() || s_probe_start_pending) {
            why = "in_progress";
        } else {
            s_probe = VowifiProbeResult();
            s_probe.state = VowifiProbeResult::State::Requested;
            s_probe.secs = secs;
            s_probe.legacy_net = legacy_net;
            s_probe_start_pending = true;
            s_probe_abort = false;
            s_probe_echo.clear();
            s_net_tune.store(!legacy_net);
        }
    }
    if (reason != nullptr) {
        *reason = why;
    }
    return why == nullptr;
}

VowifiProbeResult VowifiProbeGet() {
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_probe;
}

int VowifiCallPump(vowifi::FrameSink& sink) {
    ProbeTick();
    const bool busy = s_media_call.load() != 0 || s_probe_active.load();
    const bool tuned = s_net_tune.load();
    BoostPriority(busy && tuned);
    // 调优时把此刻已排队的帧合并成一次写（一条 TLS 记录）；不为凑批等待
    if (tuned) {
        sink.BeginBatch();
    }
    for (;;) {
        std::string text;
        UplinkFrame frame;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            if (!s_texts.empty()) {
                text = std::move(s_texts.front());
                s_texts.pop_front();
            } else if (!s_uplink.empty()) {
                frame = std::move(s_uplink.front());
                s_uplink.pop_front();
            } else if (!s_probe_echo.empty()) {
                frame = std::move(s_probe_echo.front());
                s_probe_echo.pop_front();
            } else {
                break;
            }
        }
        if (!text.empty() ? !sink.SendText(text) : !sink.SendBinary(frame.data(), frame.size())) {
            return -1;
        }
    }
    if (tuned && !sink.EndBatch()) {
        return -1;
    }
    return busy ? kCallSliceMs : kIdleSliceMs;
}

void VowifiCallOnLink(bool up) {
    if (s_link_up.exchange(up) == up) {
        return;
    }
    ESP_LOGI(kTag, "operation=link up=%d", up ? 1 : 0);
    if (!up) {
        BoostPriority(false);  // 在 vowifi 任务里：会话已结束，回到原优先级
        bool probing = false;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            s_uplink.clear();  // 断线期间的上行帧没意义；控制消息保留到重连后发
            probing = s_probe_active.load() || s_probe_start_pending;
        }
        if (probing) {
            s_probe_active.store(true);  // 让 FinishProbe 统一收尾
            FinishProbe(false, "link_down");
        }
        VowifiCallEvent ev;
        ev.kind = VowifiCallEvent::Kind::LinkDown;
        PushEvent(std::move(ev));
    }
}

// ---------- 音频任务 ----------

static uint8_t s_owner_tag;  // AudioRuntime 本地播放/录音的所有者标识

static void QueueUplink(uint16_t call, uint8_t codec, uint16_t seq, uint32_t ts, const uint8_t* payload) {
    UplinkFrame frame(vowifi::kMediaHeaderLen + vowifi::kFrameBytes);
    vowifi::MediaFrame f;
    f.codec = codec;
    f.call = call;
    f.seq = seq;
    f.ts = ts;
    f.payload = payload;
    f.len = vowifi::kFrameBytes;
    if (vowifi::EncodeMediaFrame(f, frame.data(), frame.size()) == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_link_up.load()) {
        return;
    }
    if (s_uplink.size() >= kMaxUplinkFrames) {
        s_uplink.pop_front();
        ++s_uplink_dropped;
    }
    s_uplink.push_back(std::move(frame));
    s_uplink_peak = std::max<uint32_t>(s_uplink_peak, static_cast<uint32_t>(s_uplink.size()));
}

static void LogAudioStats(const char* when, uint32_t frames) {
    vowifi::AdaptiveJitterBuffer::Stats st;
    uint32_t up_dropped = 0;
    uint32_t up_peak = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_jitter != nullptr) {
            st = s_jitter->stats();
        }
        up_dropped = s_uplink_dropped;
        up_peak = s_uplink_peak;
    }
    ESP_LOGI(kTag,
             "operation=audio_stats when=%s frames=%u played=%u concealed=%u lost=%u underrun=%u late=%u overflow=%u "
             "dropped_silence=%u compressed=%u resets=%u target_ms=%u avg_depth_ms=%u max_depth_ms=%u spread_ms=%u "
             "up_dropped=%u up_queue_peak=%u net=%s",
             when, unsigned(frames), unsigned(st.played), unsigned(st.concealed), unsigned(st.lost), unsigned(st.underrun),
             unsigned(st.late), unsigned(st.overflow), unsigned(st.dropped_silence), unsigned(st.compressed),
             unsigned(st.resets), unsigned(st.target_ms), unsigned(st.avg_depth_ms), unsigned(st.max_depth_ms),
             unsigned(st.spread_ms), unsigned(up_dropped), unsigned(up_peak), s_net_tune.load() ? "tuned" : "legacy");
}

static void AudioTask(void* arg) {
    const uint16_t call = static_cast<uint16_t>(reinterpret_cast<uintptr_t>(arg));
    const uint8_t codec = s_media_codec.load();
    auto still = [] { return !s_audio_stop.load(); };
    bool acquired = false;
    // 来电铃声刚停时本地播放可能还在归还，最多等 2 s
    if (BluetoothAudio_WaitModeReady(3000, still)) {
        for (int i = 0; i < 20 && still(); ++i) {
            if (AudioRuntime::GetInstance().AcquireLocalRecording(&s_owner_tag, true)) {
                acquired = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    if (!acquired) {
        ESP_LOGE(kTag, "operation=audio stage=acquire result=failed");
        if (still()) {
            VowifiCallEvent ev;
            ev.kind = VowifiCallEvent::Kind::AudioFailed;
            ev.call = call;
            PushEvent(std::move(ev));
        }
    } else {
        ESP_LOGI(kTag, "operation=audio result=started call=%u codec=%u", static_cast<unsigned>(call),
                 static_cast<unsigned>(codec));
        vowifi::Downsampler2 down;
        vowifi::Upsampler2 up;
        vowifi::EchoSuppressor echo;
        std::vector<int16_t> mic;
        std::vector<int16_t> speaker(vowifi::kFrameSamples16k);
        int16_t near8[vowifi::kFrameSamples8k];
        int16_t far8[vowifi::kFrameSamples8k];
        uint16_t seq = static_cast<uint16_t>(esp_random());
        uint32_t ts = esp_random();
        uint32_t frames = 0;
        while (still()) {
            // 读一帧麦克风（阻塞约 20 ms，节拍来自 I2S；麦克风与扬声器同一时钟）
            if (!AudioRuntime::GetInstance().ReadLocalRecording(&s_owner_tag, mic) ||
                mic.size() < vowifi::kFrameSamples16k) {
                ESP_LOGW(kTag, "operation=audio stage=read result=lost");
                VowifiCallEvent ev;
                ev.kind = VowifiCallEvent::Kind::AudioFailed;
                ev.call = call;
                PushEvent(std::move(ev));
                break;
            }
            // 下行：抖动缓冲取一帧（已解码；缺帧时是上一帧的衰减重复或静音）
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                s_jitter->Pop(far8);
            }
            // 上行：16k→8k、回声抑制、静音、编码
            down.Process(mic.data(), vowifi::kFrameSamples8k, near8);
            echo.Process(far8, near8, vowifi::kFrameSamples8k);
            if (s_muted.load()) {
                std::memset(near8, 0, sizeof(near8));
            }
            uint8_t up_enc[vowifi::kFrameBytes];
            vowifi::G711Encode(codec, near8, up_enc, vowifi::kFrameSamples8k);
            QueueUplink(call, codec, seq++, ts, up_enc);
            ts += vowifi::kFrameSamples8k;
            // 播放：8k→16k
            up.Process(far8, vowifi::kFrameSamples8k, speaker.data());
            speaker.resize(vowifi::kFrameSamples16k);
            if (!AudioRuntime::GetInstance().WriteLocalPlayback(&s_owner_tag, speaker)) {
                ESP_LOGW(kTag, "operation=audio stage=write result=lost");
                break;
            }
            if (++frames % 500 == 0) {  // 每 10 s 一行统计
                LogAudioStats("periodic", frames);
            }
        }
        LogAudioStats("end", frames);
        AudioRuntime::GetInstance().ReleaseLocalPlayback(&s_owner_tag);
        ESP_LOGI(kTag, "operation=audio result=stopped frames=%u", unsigned(frames));
    }
    s_audio_running.store(false);
    vTaskDelete(nullptr);
}

bool VowifiCallStartAudio(uint16_t call, uint8_t codec) {
    if (call == 0 || s_audio_running.load()) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_jitter == nullptr) {
            void* mem = heap_caps_malloc(sizeof(vowifi::AdaptiveJitterBuffer), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (mem == nullptr) {
                mem = heap_caps_malloc(sizeof(vowifi::AdaptiveJitterBuffer), MALLOC_CAP_8BIT);
            }
            if (mem == nullptr) {
                ESP_LOGE(kTag, "operation=audio stage=jitter_alloc result=no_memory");
                return false;
            }
            s_jitter = new (mem) vowifi::AdaptiveJitterBuffer();
        } else {
            s_jitter->~AdaptiveJitterBuffer();  // 新一通：统计也从零开始
            new (s_jitter) vowifi::AdaptiveJitterBuffer();
        }
        s_jitter->SetCodec(codec);
        s_uplink.clear();
        s_uplink_dropped = 0;
        s_uplink_peak = 0;
        if (s_probe_active.load() || s_probe_start_pending) {
            s_probe_abort = true;  // 通话优先：探测由 vowifi 任务收尾
            s_probe_start_pending = false;
        }
    }
    s_media_codec.store(codec);
    s_media_call.store(call);
    s_audio_stop.store(false);
    s_audio_running.store(true);
    // 内部 RAM 栈：codec 启动会读 NVS
    if (FirmwareCreateTask(AudioTask, "vw_audio", kAudioStackBytes, reinterpret_cast<void*>(uintptr_t(call)),
                           kAudioPriority, nullptr, tskNO_AFFINITY, 0) != pdPASS) {
        s_audio_running.store(false);
        s_media_call.store(0);
        ESP_LOGE(kTag, "operation=audio stage=create_task result=no_memory");
        return false;
    }
    return true;
}

void VowifiCallStopAudio() {
    s_media_call.store(0);
    s_audio_stop.store(true);
    for (int i = 0; i < 100 && s_audio_running.load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    s_muted.store(false);
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_jitter != nullptr) {
        s_jitter->Reset();
    }
    s_uplink.clear();
}
