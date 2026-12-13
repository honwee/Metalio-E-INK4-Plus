#pragma once
// VoWiFi 通话通道（设备侧）：通话控制与媒体经远程 SIM 那条已认证的 WSS 收发（vohive docs/remote-sim.md §11），
// 声音走本机蓝牙音频芯片的麦克风/扬声器（不经 4G 模组的 ES8311 通路）。
//
// 线程模型：
//   vowifi 任务（会话）：VowifiCallOnTyped / OnBinary 收、VowifiCallPump 发——TLS 读写只在这个任务里；
//   电话任务（phone_call）：VowifiCallSend 入队控制消息、VowifiCallTakeEvent 取事件、开停音频；
//   vw_audio 任务：每 20 ms 读一帧麦克风、写一帧扬声器（节拍来自 I2S），上行帧入队、下行帧从抖动缓冲取。
// 通话状态机在 business/telephony/phone_call.cc（复用电话页、来电页、通话记录与电源占用）。

#include <cstdint>
#include <string>
#include "business/vowifi/vowifi_call_proto.h"
#include "business/vowifi/vowifi_session.h"

struct VowifiCallEvent {
    enum class Kind : uint8_t { Invite, State, LinkDown, AudioFailed };
    Kind kind = Kind::State;
    uint16_t call = 0;
    std::string from;    // Invite：主叫号码（可能为空）
    std::string state;   // State：dialing / ringing / connected / ended
    std::string reason;  // State=ended
    std::string codec;   // State=connected
};

/** @brief 能否走 VoWiFi：中继已连接且服务器 IMS 已注册 */
bool VowifiCallReady();

/** @brief 中继当前是否已连接（通话中掉线判断用） */
bool VowifiCallLinkUp();

/** @brief 设置「有新事件」通知；在 vowifi 或 vw_audio 任务里调用，不得阻塞 */
void VowifiCallSetListener(void (*listener)());

/** @brief 取一条事件（先进先出），没有返回 false */
bool VowifiCallTakeEvent(VowifiCallEvent& ev);

/** @brief 清空事件与待发队列（一通电话开始前） */
void VowifiCallReset();

/** @brief 生成设备侧去电 ID（非 0） */
uint16_t VowifiCallNewId();

/** @brief 控制消息入队，由 vowifi 任务发出；参数不合法或队列满返回 false */
bool VowifiCallSend(const vowifi::CallMsg& msg);

/** @brief 接通后开音频任务；codec 为 PCMA/PCMU。失败时会收到 AudioFailed 事件 */
bool VowifiCallStartAudio(uint16_t call, uint8_t codec);

/** @brief 停音频任务并归还音频硬件（阻塞到任务退出，最长约 1 s） */
void VowifiCallStopAudio();

/** @brief 上行静音（发静音帧，保持时间轴） */
void VowifiCallSetMuted(bool muted);
bool VowifiCallMuted();

// ---- 网络调优（TCP_NODELAY、非阻塞读、合并发送、通话中提升 vowifi 任务优先级） ----
/** @brief 当前是否启用调优；媒体探测可临时关掉以测「修复前」的表现 */
bool VowifiNetTuned();

// ---- 媒体探测（调试，vohive docs/remote-sim.md §11.8） ----
struct VowifiProbeResult {
    enum class State : uint8_t { Idle, Requested, Running, Done, Failed };
    State state = State::Idle;
    std::string reason;        // Failed / rejected 的原因（固定短词）
    uint32_t secs = 0;
    bool legacy_net = false;   // 本次探测关闭了网络调优（对比「修复前」）
    uint16_t probe = 0;
    uint32_t echo_dropped = 0; // 回送队列满丢掉的帧
    vowifi::ProbeRecorder::Summary down;  // 设备侧：下行到达统计与抖动缓冲回放
    bool have_relay = false;
    vowifi::ProbeReport relay;            // 中继侧：往返与上行到达统计
};
const char* VowifiProbeStateName(VowifiProbeResult::State s);
/**
 * @brief 发起一次探测（经现有会话发 media_probe_start）；通话中、未连接或已有探测时返回 false 并给出原因
 * @param secs 1–60
 * @param legacy_net true 时探测期间关闭网络调优（Nagle 打开、阻塞读、逐帧写、不提升优先级）
 */
bool VowifiProbeStart(uint32_t secs, bool legacy_net, const char** reason);
VowifiProbeResult VowifiProbeGet();

// ---- 供 vowifi 会话（DeviceHost）调用 ----
void VowifiCallOnTyped(const char* text, size_t len);
void VowifiCallOnBinary(const uint8_t* data, size_t len);
/** @return 下一读等待片（ms）；<0 表示发送失败 */
int VowifiCallPump(vowifi::FrameSink& sink);
void VowifiCallOnLink(bool up);
