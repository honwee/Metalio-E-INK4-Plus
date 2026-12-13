#pragma once
// VoWiFi 通话通道的纯逻辑部分（不依赖 IDF，主机单测直接编译）：控制消息与媒体帧编解码、G.711、
// 抖动缓冲、16k↔8k 重采样、简单回声抑制。协议见 vohive 仓库 docs/remote-sim.md §11。
//
// 声音路径（设备侧）：
//   麦克风 16 kHz → 降采样 8 kHz → 回声抑制 → G.711 编码 → 媒体帧（20 ms，160 字节）→ WSS 上行
//   WSS 下行 → 媒体帧 → 抖动缓冲（80 ms 目标）→ G.711 解码 → 升采样 16 kHz → 扬声器

#include <cstddef>
#include <cstdint>
#include <string>

namespace vowifi {

// ---------- 控制消息 ----------

inline constexpr const char* kCallInvite = "call_invite";  // 服务器→设备：来电
inline constexpr const char* kCallDial = "call_dial";      // 设备→服务器：去电
inline constexpr const char* kCallAnswer = "call_answer";
inline constexpr const char* kCallReject = "call_reject";
inline constexpr const char* kCallHangup = "call_hangup";
inline constexpr const char* kCallState = "call_state";  // 服务器→设备：dialing/ringing/connected/ended
inline constexpr const char* kCallDtmf = "dtmf";

inline constexpr size_t kCallNumberMax = 32;

struct CallMsg {
    std::string type;
    uint16_t call = 0;
    std::string from;    // call_invite：主叫号码（可能为空）
    std::string to;      // call_dial：被叫号码
    std::string state;   // call_state
    std::string reason;  // call_state=ended
    std::string codec;   // call_state=connected：PCMA / PCMU
    std::string digit;   // dtmf
};

/** @brief 号码：1–32 个字符，只含数字 * #，+ 只能在开头 */
bool CallNumberValid(const std::string& number);

/**
 * @brief 解析服务器发来的通话控制（只接受 call_invite / call_state）
 * @note 号码不合法时清空 from（按隐藏号码处理），不整体丢弃
 */
bool ParseCallMsg(const char* data, size_t len, CallMsg& out);

/** @brief 编码设备发出的通话控制（call_dial / call_answer / call_reject / call_hangup / dtmf）；参数不合法返回空串 */
std::string EncodeCallMsg(const CallMsg& msg);

// ---------- 媒体帧 ----------

inline constexpr uint8_t kMediaKindAudio = 0x01;
inline constexpr size_t kMediaHeaderLen = 10;
inline constexpr size_t kFrameBytes = 160;    // 20 ms @ 8 kHz G.711
inline constexpr size_t kFrameSamples8k = 160;
inline constexpr size_t kFrameSamples16k = 320;
inline constexpr uint8_t kCodecPcmu = 0;
inline constexpr uint8_t kCodecPcma = 8;

struct MediaFrame {
    uint8_t codec = kCodecPcma;
    uint16_t call = 0;
    uint16_t seq = 0;
    uint32_t ts = 0;
    const uint8_t* payload = nullptr;  // 解码时指向输入缓冲，不复制
    size_t len = 0;
};

/** @brief 解码一帧；载荷 80–320 字节、编码为 PCMU/PCMA、call 非 0 */
bool ParseMediaFrame(const uint8_t* data, size_t len, MediaFrame& out);

/** @brief 编码一帧到 out（容量至少 kMediaHeaderLen + f.len），返回写入字节数，失败返回 0 */
size_t EncodeMediaFrame(const MediaFrame& f, uint8_t* out, size_t cap);

/** @brief "PCMA"/"PCMU" → 载荷类型；不认识返回 false */
bool CodecFromName(const std::string& name, uint8_t& codec);

// ---------- G.711 ----------

uint8_t LinearToAlaw(int16_t pcm);
int16_t AlawToLinear(uint8_t code);
uint8_t LinearToUlaw(int16_t pcm);
int16_t UlawToLinear(uint8_t code);
void G711Encode(uint8_t codec, const int16_t* pcm, uint8_t* out, size_t n);
void G711Decode(uint8_t codec, const uint8_t* in, int16_t* pcm, size_t n);

// ---------- 抖动缓冲 ----------

/**
 * @brief 下行抖动缓冲：按序号重排，攒够 target 帧才开始放；缺帧补静音（Pop 返回 false），
 *        迟到/重复丢弃，积压超过上限丢最旧的（限制延迟），序号大跳变（对端换流）时重置。
 *        单生产者（网络任务）单消费者（音频任务）由调用方加锁。
 */
class JitterBuffer {
public:
    static constexpr int kSlots = 16;
    struct Stats {
        uint32_t pushed = 0;
        uint32_t played = 0;
        uint32_t concealed = 0;  // 缺帧补静音
        uint32_t underrun = 0;   // 缓冲空了（重新攒）
        uint32_t late = 0;
        uint32_t duplicate = 0;
        uint32_t overflow = 0;
        uint32_t resets = 0;
    };

    /** @param target 起播/重新起播前攒的帧数（4 = 80 ms）；max 为积压上限（超出丢最旧） */
    explicit JitterBuffer(int target = 4, int max = 8);

    void Push(uint16_t seq, const uint8_t* payload, size_t len);
    /** @return true 并写满 out[kFrameBytes]；false 表示这一帧应放静音 */
    bool Pop(uint8_t* out);
    void Reset();
    int Depth() const { return count_; }
    const Stats& stats() const { return stats_; }

private:
    struct Slot {
        bool valid = false;
        uint16_t seq = 0;
        uint8_t data[kFrameBytes];
    };
    void DropOldest();

    int target_;
    int max_;
    Slot slots_[kSlots];
    int count_ = 0;
    bool started_ = false;
    bool priming_ = true;
    uint16_t next_ = 0;
    Stats stats_;
};

// ---------- 重采样（16 kHz ↔ 8 kHz，31 阶 FIR 低通，截止约 3.6 kHz） ----------

class Downsampler2 {
public:
    /** @brief in 有 2n 个 16 kHz 样本，out 得到 n 个 8 kHz 样本 */
    void Process(const int16_t* in, size_t n, int16_t* out);
    void Reset();

private:
    int16_t hist_[30] = {};
};

class Upsampler2 {
public:
    /** @brief in 有 n 个 8 kHz 样本，out 得到 2n 个 16 kHz 样本 */
    void Process(const int16_t* in, size_t n, int16_t* out);
    void Reset();

private:
    int16_t hist_[15] = {};
};

// ---------- 回声抑制 ----------

/**
 * @brief 免提回声抑制（不是自适应回声消除）：远端在说话、而近端麦克风电平没有明显高于
 *        「远端电平 × 回声路径增益」时，把上行衰减约 20 dB；远端电平带 200 ms 拖尾以覆盖
 *        播放缓冲与声学延迟。代价是双讲时近端被压低（半双工感）。
 */
class EchoSuppressor {
public:
    /** @brief far 为本帧送去播放的 8 kHz 样本，near 为本帧麦克风 8 kHz 样本（原地衰减） */
    void Process(const int16_t* far, int16_t* near, size_t n);
    float gain() const { return gain_; }
    void Reset();

private:
    float far_env_ = 0;
    float gain_ = 1.0f;
    int hold_ = 0;
};

}  // namespace vowifi
