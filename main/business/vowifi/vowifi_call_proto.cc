#include "business/vowifi/vowifi_call_proto.h"

#include <cJSON.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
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

// ---------- 自适应抖动缓冲 ----------

AdaptiveJitterBuffer::AdaptiveJitterBuffer() : AdaptiveJitterBuffer(Config()) {}

AdaptiveJitterBuffer::AdaptiveJitterBuffer(const Config& cfg) : cfg_(cfg) {
    cfg_.min_ms = std::clamp(cfg_.min_ms, 20, (kSlots - 8) * 20);
    cfg_.max_ms = std::clamp(cfg_.max_ms, cfg_.min_ms, (kSlots - 8) * 20);
    cfg_.initial_ms = std::clamp(cfg_.initial_ms, cfg_.min_ms, cfg_.max_ms);
    target_ms_ = cfg_.initial_ms;
}

void AdaptiveJitterBuffer::Reset() {
    for (Slot& s : slots_) {
        s.valid = false;
    }
    for (Block& b : blocks_) {
        b.valid = false;
    }
    count_ = 0;
    started_ = false;
    priming_ = true;
    resumed_once_ = false;
    have_base_ = false;
    have_last_ = false;
    plc_run_ = 0;
    plc_gain_ = 0;
    since_compress_ = 0;
    spread_ms_ = 0;
    target_ms_ = cfg_.initial_ms;
}

AdaptiveJitterBuffer::Stats AdaptiveJitterBuffer::stats() const {
    Stats st = stats_;
    st.target_ms = static_cast<uint32_t>(target_ms_);
    st.spread_ms = static_cast<uint32_t>(spread_ms_);
    st.avg_depth_ms = depth_pops_ != 0 ? static_cast<uint32_t>(depth_sum_ * 20 / depth_pops_) : 0;
    st.max_depth_ms = max_depth_ * 20;
    return st;
}

void AdaptiveJitterBuffer::DropOldest() {
    Slot& s = slots_[next_ % kSlots];
    if (s.valid && s.seq == next_) {
        s.valid = false;
        --count_;
    }
    ++stats_.overflow;
    ++next_;
}

void AdaptiveJitterBuffer::Decode(const Slot& s, int16_t* pcm) const {
    G711Decode(codec_, s.data, pcm, kFrameSamples8k);
}

// 时延 r = 到达时刻 − RTP 时间戳（都相对第一帧）；按 500 ms 分块记最小/最大，8 s 窗口内的最大跨度就是要吸收的抖动
void AdaptiveJitterBuffer::UpdateTarget(uint32_t now_ms) {
    int32_t lo = INT32_MAX;
    int32_t hi = INT32_MIN;
    int filled = 0;
    const int32_t current = static_cast<int32_t>(now_ms / kBlockMs);
    for (const Block& b : blocks_) {
        if (!b.valid || current - b.index >= kBlocks) {
            continue;
        }
        lo = std::min(lo, b.min_r);
        hi = std::max(hi, b.max_r);
        ++filled;
    }
    if (filled == 0) {
        return;
    }
    spread_ms_ = hi - lo;
    const int desired = std::clamp(static_cast<int>(spread_ms_) + kMarginMs, cfg_.min_ms, cfg_.max_ms);
    if (desired > target_ms_) {
        target_ms_ = desired;  // 变差：立即加深
        last_decrease_ms_ = now_ms;
    } else if (desired < target_ms_ && now_ms - first_ms_ >= 4000 && now_ms - last_decrease_ms_ >= 2000) {
        target_ms_ = std::max(desired, target_ms_ - 20);  // 变好：慢慢收
        last_decrease_ms_ = now_ms;
    }
}

void AdaptiveJitterBuffer::Push(uint16_t seq, uint32_t ts, const uint8_t* payload, size_t len, uint32_t now_ms) {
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
    }
    // 时延估计（迟到帧也算：它正说明网络在抖）
    if (!have_base_) {
        have_base_ = true;
        ts0_ = ts;
        now0_ = now_ms;
        first_ms_ = now_ms;
        last_decrease_ms_ = now_ms;
    }
    const int32_t r = static_cast<int32_t>(now_ms - now0_) - static_cast<int32_t>(ts - ts0_) / 8;
    const int32_t index = static_cast<int32_t>(now_ms / kBlockMs);
    Block& b = blocks_[index % kBlocks];
    if (!b.valid || b.index != index) {
        b = {true, index, r, r};
    } else {
        b.min_r = std::min(b.min_r, r);
        b.max_r = std::max(b.max_r, r);
    }
    UpdateTarget(now_ms);
    if (d < 0) {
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
    while (count_ > HardCapFrames()) {
        DropOldest();
    }
}

// 补偿帧：重复上一帧语音并逐帧衰减，帧内从上一增益线性过渡到本帧增益；没有历史就放静音
void AdaptiveJitterBuffer::Conceal(int16_t* out) {
    if (have_last_) {
        ++stats_.concealed;  // 通话开头起播前的静音不算
    }
    static constexpr float kGains[] = {0.9f, 0.6f, 0.3f};
    const float from = plc_run_ == 0 ? 1.0f : plc_gain_;
    const float to = plc_run_ < 3 ? kGains[plc_run_] : 0.0f;
    ++plc_run_;
    plc_gain_ = to;
    if (!have_last_ || from <= 0.0f) {
        std::memset(out, 0, kFrameSamples8k * sizeof(int16_t));
        return;
    }
    for (size_t i = 0; i < kFrameSamples8k; ++i) {
        const float g = from + (to - from) * static_cast<float>(i + 1) / static_cast<float>(kFrameSamples8k);
        out[i] = static_cast<int16_t>(std::lround(last_pcm_[i] * g));
    }
}

// 输出一帧真实语音；刚从补偿恢复时与补偿的延续交叉淡化，避免咔哒声
void AdaptiveJitterBuffer::Emit(const int16_t* pcm, int16_t* out) {
    if (plc_run_ > 0 && have_last_ && plc_gain_ > 0.0f) {
        for (int i = 0; i < kXfade; ++i) {
            const float w = static_cast<float>(i + 1) / static_cast<float>(kXfade + 1);
            out[i] = static_cast<int16_t>(std::lround(last_pcm_[i] * plc_gain_ * (1 - w) + pcm[i] * w));
        }
        std::memcpy(out + kXfade, pcm + kXfade, (kFrameSamples8k - kXfade) * sizeof(int16_t));
    } else {
        std::memcpy(out, pcm, kFrameSamples8k * sizeof(int16_t));
    }
    std::memcpy(last_pcm_, pcm, sizeof(last_pcm_));
    have_last_ = true;
    plc_run_ = 0;
    plc_gain_ = 0;
    ++stats_.played;
}

bool AdaptiveJitterBuffer::Pop(int16_t* out) {
    depth_sum_ += static_cast<uint64_t>(count_);
    ++depth_pops_;
    max_depth_ = std::max<uint32_t>(max_depth_, static_cast<uint32_t>(count_));
    if (!started_) {
        std::memset(out, 0, kFrameSamples8k * sizeof(int16_t));
        return false;
    }
    const int target = TargetFrames();
    if (priming_) {
        const int need = resumed_once_ ? std::max(3, target / 2) : target;
        if (count_ < need) {
            Conceal(out);
            return false;
        }
        priming_ = false;
        resumed_once_ = true;
    }
    ++since_compress_;
    int16_t pcm[kFrameSamples8k];
    // 积压：先丢静音帧，再考虑压缩语音
    if (count_ > target + 1) {
        Slot& head = slots_[next_ % kSlots];
        if (head.valid && head.seq == next_) {
            Decode(head, pcm);
            int64_t sum = 0;
            for (int16_t v : pcm) {
                sum += std::abs(static_cast<int32_t>(v));
            }
            if (sum < static_cast<int64_t>(kSilenceLevel) * static_cast<int64_t>(kFrameSamples8k)) {
                head.valid = false;
                --count_;
                ++next_;
                ++stats_.dropped_silence;
            } else if (count_ > target + 4 && since_compress_ >= 4) {
                Slot& after = slots_[static_cast<uint16_t>(next_ + 1) % kSlots];
                if (after.valid && after.seq == static_cast<uint16_t>(next_ + 1)) {
                    // 丢掉 head，放 after；after 的开头与 head 交叉淡化（head 紧接上一帧，过渡连续）
                    int16_t next_pcm[kFrameSamples8k];
                    Decode(after, next_pcm);
                    for (int i = 0; i < kXfade; ++i) {
                        const float w = static_cast<float>(i + 1) / static_cast<float>(kXfade + 1);
                        next_pcm[i] = static_cast<int16_t>(std::lround(pcm[i] * (1 - w) + next_pcm[i] * w));
                    }
                    head.valid = false;
                    after.valid = false;
                    count_ -= 2;
                    next_ = static_cast<uint16_t>(next_ + 2);
                    ++stats_.compressed;
                    since_compress_ = 0;
                    Emit(next_pcm, out);
                    return true;
                }
            }
        }
    }
    Slot& slot = slots_[next_ % kSlots];
    if (slot.valid && slot.seq == next_) {
        Decode(slot, pcm);
        slot.valid = false;
        --count_;
        ++next_;
        Emit(pcm, out);
        return true;
    }
    if (count_ == 0) {
        // 放空：不推进序号，补偿并重新攒到目标（网络卡顿后成串到达的帧仍按序播出，多出的积压靠压缩消化）
        ++stats_.underrun;
        priming_ = true;
        Conceal(out);
        return false;
    }
    // 中间缺了一帧（上游丢了）：补偿并跳过
    ++next_;
    ++stats_.lost;
    Conceal(out);
    return false;
}

// ---------- 媒体探测 ----------

bool ParseProbeFrame(const uint8_t* data, size_t len, ProbeFrame& out) {
    if (data == nullptr || len != kProbeFrameLen || data[0] != kMediaKindProbe || data[1] != 1) {
        return false;
    }
    out.id = static_cast<uint16_t>(data[2] << 8 | data[3]);
    out.seq = static_cast<uint16_t>(data[4] << 8 | data[5]);
    out.send_ms = static_cast<uint32_t>(data[6]) << 24 | static_cast<uint32_t>(data[7]) << 16 |
                  static_cast<uint32_t>(data[8]) << 8 | data[9];
    return true;
}

std::string EncodeProbeStart(uint32_t secs) {
    secs = std::clamp<uint32_t>(secs, 1, kProbeMaxSecs);
    return std::string("{\"type\":\"media_probe_start\",\"secs\":") + std::to_string(secs) + "}";
}

static double NumberOf(const cJSON* obj, const char* key) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(item) ? item->valuedouble : 0;
}

bool ParseProbeReport(const char* data, size_t len, ProbeReport& out) {
    out = ProbeReport();
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_ParseWithLength(data, len), cJSON_Delete);
    if (!root || !cJSON_IsObject(root.get()) || ShortString(root.get(), "type", 24) != "media_probe") {
        return false;
    }
    const cJSON* obj = root.get();
    out.state = ShortString(obj, "state", 16);
    out.reason = ShortString(obj, "reason", 24);
    out.probe = static_cast<uint16_t>(std::clamp(NumberOf(obj, "probe"), 0.0, 65535.0));
    out.secs = static_cast<uint32_t>(std::clamp(NumberOf(obj, "secs"), 0.0, 3600.0));
    out.sent = static_cast<uint32_t>(std::clamp(NumberOf(obj, "sent"), 0.0, 1e6));
    out.echoed = static_cast<uint32_t>(std::clamp(NumberOf(obj, "echoed"), 0.0, 1e6));
    static const char* kRtt[] = {"rtt_p50", "rtt_p90", "rtt_p99", "rtt_max"};
    static const char* kUp[] = {"up_gap_p50", "up_gap_p90", "up_gap_p99", "up_gap_max"};
    for (int i = 0; i < 4; ++i) {
        out.rtt[i] = static_cast<float>(NumberOf(obj, kRtt[i]));
        out.up_gap[i] = static_cast<float>(NumberOf(obj, kUp[i]));
    }
    const cJSON* bursts = cJSON_GetObjectItemCaseSensitive(obj, "up_burst");
    for (int i = 0; i < 6 && cJSON_IsArray(bursts); ++i) {
        const cJSON* v = cJSON_GetArrayItem(bursts, i);
        out.up_burst[i] = cJSON_IsNumber(v) ? static_cast<uint32_t>(std::clamp(v->valuedouble, 0.0, 1e6)) : 0;
    }
    out.send_gap_max = static_cast<float>(NumberOf(obj, "send_gap_max"));
    return !out.state.empty();
}

float PercentileOf(std::vector<float>& samples, float p) {
    if (samples.empty()) {
        return 0;
    }
    std::sort(samples.begin(), samples.end());
    int i = static_cast<int>(std::ceil(p / 100.0f * static_cast<float>(samples.size()))) - 1;
    i = std::clamp(i, 0, static_cast<int>(samples.size()) - 1);
    return samples[static_cast<size_t>(i)];
}

void BurstHistogram(const std::vector<float>& arrivals_ms, uint32_t (&out)[6]) {
    static const int kUpper[6] = {1, 2, 4, 8, 16, INT32_MAX};
    std::fill(std::begin(out), std::end(out), 0u);
    if (arrivals_ms.empty()) {
        return;
    }
    int run = 1;
    auto flush = [&] {
        for (int i = 0; i < 6; ++i) {
            if (run <= kUpper[i]) {
                ++out[i];
                break;
            }
        }
    };
    for (size_t i = 1; i < arrivals_ms.size(); ++i) {
        if (arrivals_ms[i] - arrivals_ms[i - 1] < 5.0f) {
            ++run;
        } else {
            flush();
            run = 1;
        }
    }
    flush();
}

void ProbeRecorder::Begin(uint16_t id, size_t capacity) {
    id_ = id;
    cap_ = capacity;
    arrivals_.clear();
    arrivals_.reserve(capacity);
}

void ProbeRecorder::Clear() {
    id_ = 0;
    cap_ = 0;
    std::vector<Arrival>().swap(arrivals_);
}

bool ProbeRecorder::Record(const ProbeFrame& f, int64_t arrive_us) {
    if (cap_ == 0 || arrivals_.size() >= cap_) {
        return false;
    }
    if (id_ == 0) {
        id_ = f.id;  // started 消息之前到的帧：以第一帧的 ID 为准
    }
    if (f.id != id_) {
        return false;
    }
    arrivals_.push_back({f.seq, f.send_ms, arrive_us});
    return true;
}

ProbeRecorder::Summary ProbeRecorder::Summarize() const {
    Summary sum;
    if (arrivals_.empty()) {
        return sum;
    }
    // 去重、下行到达间隔与时延变化（到达 − 发送，时钟差抵消在「相对最小值」里）
    std::vector<bool> seen(65536, false);
    std::vector<float> arrive_ms;
    std::vector<float> delays;
    arrive_ms.reserve(arrivals_.size());
    delays.reserve(arrivals_.size());
    const int64_t t0 = arrivals_.front().arrive_us;
    uint16_t max_seq = 0;
    for (const Arrival& a : arrivals_) {
        if (seen[a.seq]) {
            ++sum.duplicates;
            continue;
        }
        seen[a.seq] = true;
        max_seq = std::max(max_seq, a.seq);
        const float t = static_cast<float>(a.arrive_us - t0) / 1000.0f;
        arrive_ms.push_back(t);
        delays.push_back(t - static_cast<float>(a.send_ms));
    }
    sum.received = static_cast<uint32_t>(arrive_ms.size());
    sum.missing = static_cast<uint32_t>(max_seq) + 1 > sum.received ? max_seq + 1 - sum.received : 0;
    BurstHistogram(arrive_ms, sum.burst);
    std::vector<float> gaps;
    gaps.reserve(arrive_ms.size());
    for (size_t i = 1; i < arrive_ms.size(); ++i) {
        gaps.push_back(arrive_ms[i] - arrive_ms[i - 1]);
    }
    const float lowest = *std::min_element(delays.begin(), delays.end());
    for (float& d : delays) {
        d -= lowest;
    }
    static const float kP[3] = {50, 90, 99};
    for (int i = 0; i < 3; ++i) {
        sum.gap[i] = PercentileOf(gaps, kP[i]);
        sum.delay[i] = PercentileOf(delays, kP[i]);
    }
    sum.gap[3] = gaps.empty() ? 0 : gaps.back();  // PercentileOf 已排序
    sum.delay[3] = delays.back();

    // 回放：按到达记录，每 20 ms 取一帧，看旧/新抖动缓冲各会放出多少补偿帧
    uint8_t loud[kFrameBytes];
    for (size_t i = 0; i < kFrameBytes; ++i) {
        loud[i] = (i & 1) ? 0x9A : 0x1A;  // A 律 ±4000：按语音处理，不会被当静音丢掉
    }
    // 两个缓冲各 2.6 KB / 8 KB，放堆上（设备上在 vowifi 任务里算，栈很紧）
    std::unique_ptr<JitterBuffer> legacy_buf(new JitterBuffer(4, 8));
    JitterBuffer& legacy = *legacy_buf;
    std::unique_ptr<AdaptiveJitterBuffer> adaptive(new AdaptiveJitterBuffer());
    uint8_t enc[kFrameBytes];
    int16_t pcm[kFrameSamples8k];
    uint64_t legacy_depth = 0;
    uint32_t pops = 0;
    bool legacy_started = false;
    bool adaptive_started = false;
    size_t next = 0;
    const int64_t end_us = arrivals_.back().arrive_us + 1000000;
    for (int64_t clock = t0; clock <= end_us; clock += 20000) {
        while (next < arrivals_.size() && arrivals_[next].arrive_us <= clock) {
            const Arrival& a = arrivals_[next++];
            legacy.Push(a.seq, loud, kFrameBytes);
            adaptive->Push(a.seq, static_cast<uint32_t>(a.seq) * 160u, loud, kFrameBytes,
                           static_cast<uint32_t>((a.arrive_us - t0) / 1000));
        }
        legacy_depth += static_cast<uint64_t>(legacy.Depth());
        ++pops;
        const bool l = legacy.Pop(enc);
        const bool a = adaptive->Pop(pcm);
        legacy_started = legacy_started || l;
        adaptive_started = adaptive_started || a;
        const bool counting = clock <= arrivals_.back().arrive_us;  // 最后一帧到达之后的收尾不算
        sum.legacy.gap_frames += counting && legacy_started && !l ? 1 : 0;
        sum.adaptive.gap_frames += counting && adaptive_started && !a ? 1 : 0;
    }
    const JitterBuffer::Stats& ls = legacy.stats();
    sum.legacy.played = ls.played;
    sum.legacy.concealed = ls.concealed;
    sum.legacy.underrun = ls.underrun;
    sum.legacy.overflow = ls.overflow;
    sum.legacy.avg_depth_ms = pops != 0 ? static_cast<uint32_t>(legacy_depth * 20 / pops) : 0;
    sum.legacy.target_ms = 80;
    const AdaptiveJitterBuffer::Stats as = adaptive->stats();
    sum.adaptive.played = as.played;
    sum.adaptive.concealed = as.concealed;
    sum.adaptive.underrun = as.underrun;
    sum.adaptive.overflow = as.overflow;
    sum.adaptive.dropped = as.dropped_silence + as.compressed;
    sum.adaptive.avg_depth_ms = as.avg_depth_ms;
    sum.adaptive.target_ms = as.target_ms;
    return sum;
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
