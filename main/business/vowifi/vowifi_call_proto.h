#pragma once
// VoWiFi 通话通道的纯逻辑部分（不依赖 IDF，主机单测直接编译）：控制消息与媒体帧编解码、G.711、
// 抖动缓冲、16k↔8k 重采样、简单回声抑制。协议见 vohive 仓库 docs/remote-sim.md §11。
//
// 声音路径（设备侧）：
//   麦克风 16 kHz → 降采样 8 kHz → 回声抑制 → G.711 编码 → 媒体帧（20 ms，160 字节）→ WSS 上行
//   WSS 下行 → 媒体帧 → 自适应抖动缓冲（目标 120–500 ms，随到达抖动调整；缺帧衰减重复）→ 升采样 16 kHz → 扬声器

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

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
 * @brief 旧版固定抖动缓冲（80 ms 起播、160 ms 上限）。通话已改用 AdaptiveJitterBuffer；保留它只为媒体探测里
 *        用同一条到达记录做「旧算法 vs 新算法」的对比回放。
 *        下行抖动缓冲：按序号重排，攒够 target 帧才开始放；缺帧补静音（Pop 返回 false），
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

/**
 * @brief 自适应下行抖动缓冲（输出 8 kHz PCM）。
 *
 * 目标深度：按最近 8 s 内的到达时延变化（到达时刻 − RTP 时间戳）的最大跨度 + 40 ms 余量，夹在
 *   [min_ms, max_ms]；变大立即生效，变小每 2 s 最多降 20 ms（不追着一次平静就把缓冲撤掉）。
 * 播放：开头攒到目标深度才起播；缓冲空了（underrun）不推进序号、放补偿帧，攒到目标的一半（至少 60 ms）就恢复
 *   ——TCP 卡顿后积压的帧通常一次到齐，恢复后深度自然回到目标以上，多出的靠压缩消化；中间缺帧（上游丢了）补偿后跳过。
 * 补偿（PLC）：重复上一帧并逐帧衰减（0.9 → 0.6 → 0.3 → 静音），帧内线性过渡；恢复真实语音时 5 ms 交叉淡化。
 * 积压（深度超过目标 2 帧以上）：优先丢静音帧；仍超 5 帧以上时每 4 帧丢 1 帧语音并 5 ms 交叉淡化（约 25% 加速，
 *   简化版时间压缩）；只有超过硬上限（max_ms + 160 ms 或槽位用尽）才丢最旧帧（overflow）。
 * 单生产者（网络任务 Push）单消费者（音频任务 Pop）由调用方加锁。对象约 8 KB，设备上放 PSRAM。
 */
class AdaptiveJitterBuffer {
public:
    static constexpr int kSlots = 48;          // 960 ms
    static constexpr int kBlocks = 16;         // 抖动估计窗口：16 × 500 ms = 8 s
    static constexpr int kBlockMs = 500;
    static constexpr int kMarginMs = 40;
    static constexpr int kXfade = 40;          // 5 ms @ 8 kHz
    static constexpr int kSilenceLevel = 200;  // 平均幅度低于它算静音帧（约 -44 dBFS）

    struct Config {
        int initial_ms = 180;
        int min_ms = 120;
        int max_ms = 500;
    };
    struct Stats {
        uint32_t pushed = 0;
        uint32_t played = 0;           // 放出的真实语音帧
        uint32_t concealed = 0;        // 补偿帧（衰减重复/静音），含放空与上游丢帧
        uint32_t lost = 0;             // 其中上游丢帧（序号缺口，后面的帧已到）
        uint32_t underrun = 0;         // 缓冲放空的次数
        uint32_t late = 0;
        uint32_t duplicate = 0;
        uint32_t overflow = 0;         // 超硬上限丢弃
        uint32_t dropped_silence = 0;  // 积压时丢掉的静音帧
        uint32_t compressed = 0;       // 积压时压掉的语音帧（带交叉淡化）
        uint32_t resets = 0;
        uint32_t target_ms = 0;        // 当前目标深度
        uint32_t spread_ms = 0;        // 最近 8 s 时延跨度
        uint32_t avg_depth_ms = 0;     // 每次 Pop 时缓冲深度的平均
        uint32_t max_depth_ms = 0;
    };

    AdaptiveJitterBuffer();
    explicit AdaptiveJitterBuffer(const Config& cfg);
    void SetCodec(uint8_t codec) { codec_ = codec; }
    /** @param ts RTP 时间戳（8 kHz）；now_ms 本机到达时刻 */
    void Push(uint16_t seq, uint32_t ts, const uint8_t* payload, size_t len, uint32_t now_ms);
    /** @brief 写满 out[kFrameSamples8k]；返回 true 表示放的是真实语音（含压缩后的帧），false 为补偿或静音 */
    bool Pop(int16_t* out);
    /** @brief 清空缓冲与估计，保留累计统计 */
    void Reset();
    int Depth() const { return count_; }
    int TargetFrames() const { return (target_ms_ + 19) / 20; }
    Stats stats() const;

private:
    struct Slot {
        bool valid = false;
        uint16_t seq = 0;
        uint8_t data[kFrameBytes];
    };
    struct Block {
        bool valid = false;
        int32_t index = 0;  // now_ms / kBlockMs
        int32_t min_r = 0;
        int32_t max_r = 0;
    };
    void DropOldest();
    void Decode(const Slot& s, int16_t* pcm) const;
    void Conceal(int16_t* out);
    void Emit(const int16_t* pcm, int16_t* out);
    void UpdateTarget(uint32_t now_ms);
    int HardCapFrames() const { return cfg_.max_ms / 20 + 8; }

    Config cfg_;
    uint8_t codec_ = kCodecPcma;
    Slot slots_[kSlots];
    int count_ = 0;
    bool started_ = false;
    bool priming_ = true;
    bool resumed_once_ = false;  // 已经起播过：之后放空只需攒到目标的一半
    uint16_t next_ = 0;
    int target_ms_ = 0;
    // 时延估计
    bool have_base_ = false;
    uint32_t ts0_ = 0;
    uint32_t now0_ = 0;
    Block blocks_[kBlocks];
    uint32_t last_decrease_ms_ = 0;
    uint32_t first_ms_ = 0;
    int32_t spread_ms_ = 0;
    // 播放侧
    int16_t last_pcm_[kFrameSamples8k] = {};
    bool have_last_ = false;
    int plc_run_ = 0;          // 连续补偿帧数
    float plc_gain_ = 0;       // 上一补偿帧结束时的增益
    int since_compress_ = 0;
    uint64_t depth_sum_ = 0;
    uint32_t depth_pops_ = 0;
    uint32_t max_depth_ = 0;
    Stats stats_;
};

// ---------- 媒体探测（调试；vohive docs/remote-sim.md §11.8） ----------

inline constexpr uint8_t kMediaKindProbe = 0x02;
inline constexpr size_t kProbeFrameLen = kMediaHeaderLen + kFrameBytes;
inline constexpr uint32_t kProbeMaxSecs = 60;

struct ProbeFrame {
    uint16_t id = 0;
    uint16_t seq = 0;
    uint32_t send_ms = 0;  // 中继时钟，探测开始后的毫秒
};

/** @brief 解码探测帧（kind 0x02，版本 1，固定 170 字节） */
bool ParseProbeFrame(const uint8_t* data, size_t len, ProbeFrame& out);

/** @brief 设备发起探测的消息 {"type":"media_probe_start","secs":N}（secs 夹到 1–60） */
std::string EncodeProbeStart(uint32_t secs);

/** @brief 中继发来的探测状态（type=media_probe）；ended 时带中继侧统计（毫秒） */
struct ProbeReport {
    std::string state;   // started / rejected / ended
    std::string reason;  // rejected 时
    uint16_t probe = 0;
    uint32_t secs = 0;
    uint32_t sent = 0;
    uint32_t echoed = 0;
    float rtt[4] = {};     // p50 p90 p99 max
    float up_gap[4] = {};  // p50 p90 p99 max
    uint32_t up_burst[6] = {};
    float send_gap_max = 0;
};
bool ParseProbeReport(const char* data, size_t len, ProbeReport& out);

/** @brief 分位（最近秩），样本会被排序；空样本返回 0 */
float PercentileOf(std::vector<float>& samples, float p);

/** @brief 突发直方图分桶上界：1、2、3–4、5–8、9–16、17+；间隔 < 5 ms 的相邻帧算同一串 */
void BurstHistogram(const std::vector<float>& arrivals_ms, uint32_t (&out)[6]);

/** @brief 设备侧探测记录：每帧到达时刻；结束时算下行到达间隔、时延变化与两种抖动缓冲的回放结果 */
class ProbeRecorder {
public:
    struct Arrival {
        uint16_t seq;
        uint32_t send_ms;
        int64_t arrive_us;
    };
    struct PlayoutSim {
        uint32_t played = 0;
        uint32_t concealed = 0;
        uint32_t underrun = 0;
        uint32_t overflow = 0;
        uint32_t dropped = 0;  // 自适应：丢静音 + 压缩
        uint32_t gap_frames = 0;  // 开始放音后没有真实语音的帧数（听到的「断续」；最后一帧到达之后不算）
        uint32_t avg_depth_ms = 0;
        uint32_t target_ms = 0;
    };
    struct Summary {
        uint32_t received = 0;
        uint32_t duplicates = 0;
        uint32_t missing = 0;  // 序号范围内没到的帧
        float gap[4] = {};     // p50 p90 p99 max（毫秒）
        float delay[4] = {};   // 时延变化 p50 p90 p99 max（毫秒，相对最小时延）
        uint32_t burst[6] = {};
        PlayoutSim legacy;     // 旧版 JitterBuffer(4, 8)
        PlayoutSim adaptive;   // AdaptiveJitterBuffer 默认配置
    };

    void Begin(uint16_t id, size_t capacity);
    void SetId(uint16_t id) { id_ = id; }
    uint16_t id() const { return id_; }
    /** @return false 表示不是本次探测的帧或记录已满 */
    bool Record(const ProbeFrame& f, int64_t arrive_us);
    size_t count() const { return arrivals_.size(); }
    Summary Summarize() const;
    void Clear();

private:
    uint16_t id_ = 0;
    size_t cap_ = 0;
    std::vector<Arrival> arrivals_;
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
