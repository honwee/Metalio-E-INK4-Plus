#include "business/vowifi/vowifi_call_proto.h"

#include <cJSON.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace vowifi {

// ---------- 控制消息 ----------

bool CallNumberValid(const std::string& number) {
    if (number.empty() || number.size() > kCallNumberMax) {
        return false;
    }
    for (size_t i = 0; i < number.size(); ++i) {
        const char c = number[i];
        if (!((c >= '0' && c <= '9') || c == '*' || c == '#' || (c == '+' && i == 0))) {
            return false;
        }
    }
    return true;
}

static std::string ShortString(const cJSON* obj, const char* key, size_t max) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(item) || item->valuestring == nullptr) {
        return std::string();
    }
    const size_t n = std::strlen(item->valuestring);
    return n <= max ? std::string(item->valuestring, n) : std::string();
}

bool ParseCallMsg(const char* data, size_t len, CallMsg& out) {
    out = CallMsg();
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_ParseWithLength(data, len), cJSON_Delete);
    if (!root || !cJSON_IsObject(root.get())) {
        return false;
    }
    const cJSON* obj = root.get();
    out.type = ShortString(obj, "type", 24);
    if (out.type != kCallInvite && out.type != kCallState) {
        return false;
    }
    const cJSON* call = cJSON_GetObjectItemCaseSensitive(obj, "call");
    if (!cJSON_IsNumber(call) || call->valuedouble < 1 || call->valuedouble > 65535 ||
        call->valuedouble != std::floor(call->valuedouble)) {
        return false;
    }
    out.call = static_cast<uint16_t>(call->valuedouble);
    if (out.type == kCallInvite) {
        out.from = ShortString(obj, "from", kCallNumberMax);
        if (!out.from.empty() && !CallNumberValid(out.from)) {
            out.from.clear();
        }
        return true;
    }
    out.state = ShortString(obj, "state", 24);
    out.reason = ShortString(obj, "reason", 24);
    out.codec = ShortString(obj, "codec", 8);
    return !out.state.empty();
}

std::string EncodeCallMsg(const CallMsg& msg) {
    if (msg.call == 0) {
        return std::string();
    }
    const bool dial = msg.type == kCallDial;
    const bool dtmf = msg.type == kCallDtmf;
    if (!dial && !dtmf && msg.type != kCallAnswer && msg.type != kCallReject && msg.type != kCallHangup) {
        return std::string();
    }
    if (dial && !CallNumberValid(msg.to)) {
        return std::string();
    }
    if (dtmf && (msg.digit.size() != 1 || std::strchr("0123456789*#ABCD", msg.digit[0]) == nullptr)) {
        return std::string();
    }
    cJSON* obj = cJSON_CreateObject();
    if (obj == nullptr) {
        return std::string();
    }
    cJSON_AddStringToObject(obj, "type", msg.type.c_str());
    cJSON_AddNumberToObject(obj, "call", msg.call);
    if (dial) {
        cJSON_AddStringToObject(obj, "to", msg.to.c_str());
    }
    if (dtmf) {
        cJSON_AddStringToObject(obj, "digit", msg.digit.c_str());
    }
    std::string out;
    if (char* printed = cJSON_PrintUnformatted(obj)) {
        out = printed;
        cJSON_free(printed);
    }
    cJSON_Delete(obj);
    return out;
}

// ---------- 媒体帧 ----------

bool ParseMediaFrame(const uint8_t* data, size_t len, MediaFrame& out) {
    if (data == nullptr || len < kMediaHeaderLen || data[0] != kMediaKindAudio ||
        (data[1] != kCodecPcmu && data[1] != kCodecPcma)) {
        return false;
    }
    const size_t n = len - kMediaHeaderLen;
    if (n < 80 || n > 320) {
        return false;
    }
    out.codec = data[1];
    out.call = static_cast<uint16_t>(data[2] << 8 | data[3]);
    out.seq = static_cast<uint16_t>(data[4] << 8 | data[5]);
    out.ts = static_cast<uint32_t>(data[6]) << 24 | static_cast<uint32_t>(data[7]) << 16 |
             static_cast<uint32_t>(data[8]) << 8 | data[9];
    out.payload = data + kMediaHeaderLen;
    out.len = n;
    return out.call != 0;
}

size_t EncodeMediaFrame(const MediaFrame& f, uint8_t* out, size_t cap) {
    if (out == nullptr || f.call == 0 || f.len == 0 || cap < kMediaHeaderLen + f.len ||
        (f.codec != kCodecPcmu && f.codec != kCodecPcma)) {
        return 0;
    }
    out[0] = kMediaKindAudio;
    out[1] = f.codec;
    out[2] = static_cast<uint8_t>(f.call >> 8);
    out[3] = static_cast<uint8_t>(f.call);
    out[4] = static_cast<uint8_t>(f.seq >> 8);
    out[5] = static_cast<uint8_t>(f.seq);
    out[6] = static_cast<uint8_t>(f.ts >> 24);
    out[7] = static_cast<uint8_t>(f.ts >> 16);
    out[8] = static_cast<uint8_t>(f.ts >> 8);
    out[9] = static_cast<uint8_t>(f.ts);
    std::memcpy(out + kMediaHeaderLen, f.payload, f.len);
    return kMediaHeaderLen + f.len;
}

bool CodecFromName(const std::string& name, uint8_t& codec) {
    if (name == "PCMA") {
        codec = kCodecPcma;
        return true;
    }
    if (name == "PCMU") {
        codec = kCodecPcmu;
        return true;
    }
    return false;
}

// ---------- G.711（ITU-T G.711，与 Sun 参考实现一致） ----------

static int SegmentOf(int value, const int16_t* ends) {
    for (int i = 0; i < 8; ++i) {
        if (value <= ends[i]) {
            return i;
        }
    }
    return 8;
}

uint8_t LinearToAlaw(int16_t pcm) {
    static const int16_t kEnds[8] = {0x1F, 0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF};
    int value = pcm >> 3;
    int mask = 0xD5;
    if (value < 0) {
        mask = 0x55;
        value = -value - 1;
    }
    const int seg = SegmentOf(value, kEnds);
    if (seg >= 8) {
        return static_cast<uint8_t>(0x7F ^ mask);
    }
    int code = seg << 4;
    code |= seg < 2 ? (value >> 1) & 0x0F : (value >> seg) & 0x0F;
    return static_cast<uint8_t>(code ^ mask);
}

int16_t AlawToLinear(uint8_t code) {
    code ^= 0x55;
    int t = (code & 0x0F) << 4;
    const int seg = (code & 0x70) >> 4;
    if (seg == 0) {
        t += 8;
    } else if (seg == 1) {
        t += 0x108;
    } else {
        t += 0x108;
        t <<= seg - 1;
    }
    return static_cast<int16_t>((code & 0x80) ? t : -t);
}

uint8_t LinearToUlaw(int16_t pcm) {
    static const int16_t kEnds[8] = {0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF, 0x1FFF};
    constexpr int kBias = 0x84;
    constexpr int kClip = 8159;
    int value = pcm >> 2;
    int mask = 0xFF;
    if (value < 0) {
        value = -value;
        mask = 0x7F;
    }
    if (value > kClip) {
        value = kClip;
    }
    value += kBias >> 2;
    const int seg = SegmentOf(value, kEnds);
    if (seg >= 8) {
        return static_cast<uint8_t>(0x7F ^ mask);
    }
    const int code = (seg << 4) | ((value >> (seg + 1)) & 0x0F);
    return static_cast<uint8_t>(code ^ mask);
}

int16_t UlawToLinear(uint8_t code) {
    constexpr int kBias = 0x84;
    code = static_cast<uint8_t>(~code);
    int t = ((code & 0x0F) << 3) + kBias;
    t <<= (code & 0x70) >> 4;
    return static_cast<int16_t>((code & 0x80) ? (kBias - t) : (t - kBias));
}

void G711Encode(uint8_t codec, const int16_t* pcm, uint8_t* out, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        out[i] = codec == kCodecPcmu ? LinearToUlaw(pcm[i]) : LinearToAlaw(pcm[i]);
    }
}

void G711Decode(uint8_t codec, const uint8_t* in, int16_t* pcm, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        pcm[i] = codec == kCodecPcmu ? UlawToLinear(in[i]) : AlawToLinear(in[i]);
    }
}

// ---------- 抖动缓冲 ----------

JitterBuffer::JitterBuffer(int target, int max)
    : target_(std::clamp(target, 1, kSlots - 1)), max_(std::clamp(max, target_, kSlots - 1)) {}

void JitterBuffer::Reset() {
    for (Slot& s : slots_) {
        s.valid = false;
    }
    count_ = 0;
    started_ = false;
    priming_ = true;
}

void JitterBuffer::DropOldest() {
    Slot& s = slots_[next_ % kSlots];
    if (s.valid && s.seq == next_) {
        s.valid = false;
        --count_;
    }
    ++stats_.overflow;
    ++next_;
}

void JitterBuffer::Push(uint16_t seq, const uint8_t* payload, size_t len) {
    if (payload == nullptr || len != kFrameBytes) {
        return;  // 服务器按 ptime=20 转发，其他长度当作异常丢弃
    }
    if (!started_) {
        started_ = true;
        priming_ = true;
        next_ = seq;
    }
    int d = static_cast<int16_t>(static_cast<uint16_t>(seq - next_));
    if (d < -100 || d >= 100) {
        // 对端换了一条流（序号大跳变）：从新流重新开始
        Reset();
        ++stats_.resets;
        started_ = true;
        next_ = seq;
        d = 0;
    } else if (d < 0) {
        ++stats_.late;
        return;
    }
    while (d >= kSlots) {
        DropOldest();
        --d;
    }
    Slot& slot = slots_[seq % kSlots];
    if (slot.valid) {
        ++stats_.duplicate;
        return;
    }
    slot.valid = true;
    slot.seq = seq;
    std::memcpy(slot.data, payload, kFrameBytes);
    ++count_;
    ++stats_.pushed;
    while (count_ > max_) {
        DropOldest();
    }
}

bool JitterBuffer::Pop(uint8_t* out) {
    if (!started_) {
        return false;
    }
    if (priming_) {
        if (count_ < target_) {
            return false;
        }
        priming_ = false;
    }
    Slot& slot = slots_[next_ % kSlots];
    if (slot.valid && slot.seq == next_) {
        std::memcpy(out, slot.data, kFrameBytes);
        slot.valid = false;
        --count_;
        ++next_;
        ++stats_.played;
        return true;
    }
    if (count_ == 0) {
        // 缓冲空了：不推进序号，重新攒够再放（网络卡顿后的一串帧会被整段播出，积压由 max_ 限制）
        ++stats_.underrun;
        priming_ = true;
        return false;
    }
    ++stats_.concealed;  // 中间缺了一帧：补静音并跳过
    ++next_;
    return false;
}

// ---------- 重采样 ----------

static const int16_t kLowpass[31] = {39,    54,   -44,   -138, 34,   323,  72,   -609,  -397, 957,  1133,
                                     -1296, -2819, 1544, 10175, 14712, 10175, 1544, -2819, -1296, 1133, 957,
                                     -397,  -609, 72,    323,  34,   -138, -44,  54,    39};

static int16_t Saturate(int32_t v) {
    return static_cast<int16_t>(std::clamp<int32_t>(v, -32768, 32767));
}

void Downsampler2::Reset() {
    std::memset(hist_, 0, sizeof(hist_));
}

void Downsampler2::Process(const int16_t* in, size_t n, int16_t* out) {
    constexpr size_t kHist = 30;
    int16_t buf[kHist + 2 * kFrameSamples8k];
    size_t done = 0;
    while (done < n) {
        const size_t chunk = std::min(n - done, kFrameSamples8k);
        std::memcpy(buf, hist_, sizeof(hist_));
        std::memcpy(buf + kHist, in + 2 * done, 2 * chunk * sizeof(int16_t));
        for (size_t k = 0; k < chunk; ++k) {
            const size_t p = kHist + 2 * k + 1;
            int32_t acc = 0;
            for (size_t j = 0; j < 31; ++j) {
                acc += static_cast<int32_t>(kLowpass[j]) * buf[p - j];
            }
            out[done + k] = Saturate((acc + (1 << 14)) >> 15);
        }
        std::memcpy(hist_, buf + 2 * chunk, sizeof(hist_));
        done += chunk;
    }
}

void Upsampler2::Reset() {
    std::memset(hist_, 0, sizeof(hist_));
}

void Upsampler2::Process(const int16_t* in, size_t n, int16_t* out) {
    constexpr size_t kHist = 15;
    int16_t buf[kHist + kFrameSamples8k];
    size_t done = 0;
    while (done < n) {
        const size_t chunk = std::min(n - done, kFrameSamples8k);
        std::memcpy(buf, hist_, sizeof(hist_));
        std::memcpy(buf + kHist, in + done, chunk * sizeof(int16_t));
        for (size_t t = 0; t < 2 * chunk; ++t) {
            const size_t q = 2 * kHist + t;  // 补零后序列里的位置
            int32_t acc = 0;
            for (size_t j = (q & 1); j < 31; j += 2) {  // 只有偶数位置非零
                acc += static_cast<int32_t>(kLowpass[j]) * buf[(q - j) / 2];
            }
            out[2 * done + t] = Saturate((acc + (1 << 13)) >> 14);  // ×2 补偿补零的能量损失
        }
        std::memcpy(hist_, buf + chunk, sizeof(hist_));
        done += chunk;
    }
}

// ---------- 回声抑制 ----------

static float MeanAbs(const int16_t* x, size_t n) {
    if (n == 0) {
        return 0;
    }
    int64_t sum = 0;
    for (size_t i = 0; i < n; ++i) {
        sum += std::abs(static_cast<int32_t>(x[i]));
    }
    return static_cast<float>(sum) / static_cast<float>(n);
}

void EchoSuppressor::Reset() {
    far_env_ = 0;
    gain_ = 1.0f;
    hold_ = 0;
}

void EchoSuppressor::Process(const int16_t* far, int16_t* near, size_t n) {
    constexpr float kFarActive = 200.0f;  // 远端「在说话」的平均幅度门限（约 -44 dBFS）
    constexpr float kCoupling = 2.0f;     // 假设的回声路径增益上限（扬声器紧挨麦克风）
    constexpr int kHoldFrames = 10;       // 远端停后继续抑制 200 ms（播放缓冲 + 声学延迟）
    constexpr float kFloor = 0.1f;        // 抑制时 -20 dB
    const float far_level = far != nullptr ? MeanAbs(far, n) : 0.0f;
    if (far_level > kFarActive) {
        hold_ = kHoldFrames;
        far_env_ = std::max(far_level, far_env_);
    } else if (hold_ > 0) {
        --hold_;
    }
    if (hold_ == 0) {
        far_env_ = 0;
    } else {
        far_env_ *= 0.9f;
        far_env_ = std::max(far_env_, far_level);
    }
    const float near_level = MeanAbs(near, n);
    const bool echo_only = hold_ > 0 && near_level < far_env_ * kCoupling;
    const float target = echo_only ? kFloor : 1.0f;
    // 压下来快（本帧内到位），放开慢（约 3 帧），帧内线性过渡避免咔哒声
    const float next = target < gain_ ? target : gain_ + (target - gain_) * 0.4f;
    for (size_t i = 0; i < n; ++i) {
        const float g = gain_ + (next - gain_) * static_cast<float>(i + 1) / static_cast<float>(n);
        near[i] = static_cast<int16_t>(std::lround(near[i] * g));
    }
    gain_ = next;
}

}  // namespace vowifi
