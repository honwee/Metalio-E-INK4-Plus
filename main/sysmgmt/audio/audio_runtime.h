#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>
#include "infra/audio/audio_service.h"

// Muse 对话（按住说话 / 播放回复）的用法：
//   1. 在音频工作线程（TaskDomain::Audio 等，非 UI 线程，可能阻塞等待蓝牙音频芯片就绪）调用
//      AudioRuntime::GetInstance().Acquire(AudioClient::Muse)，失败表示硬件未就绪或被占用。
//   2. 录音：Service().StartCapture(on_pcm, max_ms)；on_pcm 在 audio_input 任务里拿到 16 kHz 单声道 PCM16，
//      结束时收到一次 (nullptr, 0)。Service().StopCapture() 提前结束（会等结束回调交付完）。
//   3. 播放：Service().PlayPcm(std::move(pcm), sample_rate)；Service().StopPlayback() 打断；IsPlaybackIdle() 查询。
//      MP3 文件可直接用 business/local_audio 的 AppAudioPlay（与本服务互斥，不必 Acquire）。
//   4. 用完 RequestRelease(AudioClient::Muse)（非阻塞）或 Release（阻塞）。
//   来电时电话模块直接接管 codec，Muse 侧应在来电/通话期间先结束录放音。
enum class AudioClient : uint32_t {
    Muse = 1,         // Muse 语音（原百问对话的占位位，数值不变）
    // 2 录音测试、4 老化测试已随出厂测试移除，数值保留不复用
    AppPlayback = 16, // 本地文件播放（来电铃声等），由播放工作任务持有
};

class AudioRuntime {
public:
    /** @brief 获取共享音频资源的唯一所有者 */
    static AudioRuntime& GetInstance();

    /** @brief 获取采集和播放接口；使用前须取得调用方占用 */
    AudioService& Service() {
        return service_;
    }

    /** @brief 申请音频占用，等待期间失效的请求不保留资源 */
    bool Acquire(AudioClient client, std::function<bool()> still_needed = {});

    /** @brief 归还音频占用，最后一个调用方退出后停止服务 */
    void Release(AudioClient client);

    /** @brief 非阻塞归还占用；投递失败时保留请求，由系统节拍重试 */
    void RequestRelease(AudioClient client);

    /** @brief 申请本地播放独占权；可显式跳过 Idle 检查，仍保留实际占用和硬件检查，仅供内部 RAM 栈任务调用 */
    bool AcquireLocalPlayback(void* owner, bool skip_idle_check = false);

    /** @brief 申请固定 16kHz 录音独占权，复用本地音频所有权管理；skip_idle_check 同 AcquireLocalPlayback（VoWiFi 通话用） */
    bool AcquireLocalRecording(void* owner, bool skip_idle_check = false);

    /** @brief 读取一帧麦克风 PCM 并剔除回采声道；失去所有权时返回 false */
    bool ReadLocalRecording(void* owner, std::vector<int16_t>& pcm);

    /** @brief 在仍持有独占权时写入单声道 PCM；系统音频申请后返回 false */
    bool WriteLocalPlayback(void* owner, std::vector<int16_t>& pcm);

    /** @brief 释放本地播放独占权；不会释放其他调用方已经接管的硬件 */
    void ReleaseLocalPlayback(void* owner);

    /** @brief 查询本地播放或录音是否仍占有音频硬件，供待机收尾等待 */
    bool HasLocalPlayback() const {
        return local_playback_owner_.load(std::memory_order_acquire) != nullptr;
    }

    /** @brief 尝试交付尚未完成的释放请求 */
    void RetryPendingReleases();

    /** @brief 在音频模块就绪后启动共享服务 */
    void EnsureStarted();

    /**
     * @brief 升级、关机或重启前停止服务
     * @param force 为 true 时忽略老化占用，并清理未完全启动的硬件；普通停用保留占用以便失败后恢复
     */
    void StopIfRunning(bool force = false);

    /** @brief 启动收尾时仅清理没有调用方持有的服务 */
    void StopIfUnused();

    /** @brief 查询服务是否已完成启动 */
    bool IsRunning() const {
        return running_.load(std::memory_order_acquire);
    }

    /** @brief 查询全部音频占用、工作线程及在途释放，供待机排空 */
    bool HasWork() const;

private:
    AudioRuntime() = default;
    void ReleaseClients(uint32_t clients);

    void DropLocalPlayback(bool release_hardware);

    AudioService service_;                      // 共享采集与播放服务
    std::recursive_mutex mutex_;                // 串行化服务启动、占用和释放
    std::atomic<uint32_t> clients_{0};          // 调用方占用位，收尾前保留联网调用方标记
    std::atomic<void*> local_playback_owner_{nullptr};  // 受音频服务锁保护的本地播放归属
    std::atomic<bool> running_{false};          // 启动完成状态
    bool initialized_ = false;                  // 编解码器与硬件接口是否已绑定
    std::atomic<uint32_t> release_pending_{0};  // 尚未交付的释放请求
    std::atomic<bool> release_queued_{false};   // 合并释放任务
};
