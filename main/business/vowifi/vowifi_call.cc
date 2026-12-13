#include "business/vowifi/vowifi_call.h"

#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>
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
static constexpr size_t kMaxUplinkFrames = 8;   // 160 ms；积压时丢最旧的，保持低延迟
static constexpr int kIdleSliceMs = 500;
static constexpr int kCallSliceMs = 10;          // 通话中读等待片：上行帧最多多等 10 ms
static constexpr uint32_t kAudioStackBytes = 6 * 1024;
static constexpr UBaseType_t kAudioPriority = 8;
static constexpr int kJitterTargetFrames = 4;    // 80 ms
static constexpr int kJitterMaxFrames = 8;       // 160 ms

using UplinkFrame = std::vector<uint8_t>;

static std::mutex s_mutex;                // 保护以下队列与抖动缓冲
static std::deque<VowifiCallEvent> s_events;
static std::deque<std::string> s_texts;   // 待发控制消息
static std::deque<UplinkFrame> s_uplink;  // 待发上行媒体帧
static vowifi::JitterBuffer s_jitter(kJitterTargetFrames, kJitterMaxFrames);
static void (*s_listener)() = nullptr;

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

void VowifiCallOnTyped(const char* text, size_t len) {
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
    vowifi::MediaFrame f;
    const uint16_t call = s_media_call.load();
    if (call == 0 || !vowifi::ParseMediaFrame(data, len, f) || f.call != call || f.codec != s_media_codec.load()) {
        return;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    s_jitter.Push(f.seq, f.payload, f.len);
}

int VowifiCallPump(vowifi::FrameSink& sink) {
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
            } else {
                break;
            }
        }
        if (!text.empty() ? !sink.SendText(text) : !sink.SendBinary(frame.data(), frame.size())) {
            return -1;
        }
    }
    return s_media_call.load() != 0 ? kCallSliceMs : kIdleSliceMs;
}

void VowifiCallOnLink(bool up) {
    if (s_link_up.exchange(up) == up) {
        return;
    }
    ESP_LOGI(kTag, "operation=link up=%d", up ? 1 : 0);
    if (!up) {
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            s_uplink.clear();  // 断线期间的上行帧没意义；控制消息保留到重连后发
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
        uint8_t enc[vowifi::kFrameBytes];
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
            // 下行：抖动缓冲取一帧，缺帧放静音
            bool have = false;
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                have = s_jitter.Pop(enc);
            }
            if (have) {
                vowifi::G711Decode(codec, enc, far8, vowifi::kFrameSamples8k);
            } else {
                std::memset(far8, 0, sizeof(far8));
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
                vowifi::JitterBuffer::Stats st;
                {
                    std::lock_guard<std::mutex> lock(s_mutex);
                    st = s_jitter.stats();
                }
                ESP_LOGI(kTag,
                         "operation=audio_stats played=%u concealed=%u underrun=%u late=%u overflow=%u resets=%u "
                         "up_dropped=%u",
                         unsigned(st.played), unsigned(st.concealed), unsigned(st.underrun), unsigned(st.late),
                         unsigned(st.overflow), unsigned(st.resets), unsigned(s_uplink_dropped));
            }
        }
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
        s_jitter.Reset();
        s_uplink.clear();
        s_uplink_dropped = 0;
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
    s_jitter.Reset();
    s_uplink.clear();
}
