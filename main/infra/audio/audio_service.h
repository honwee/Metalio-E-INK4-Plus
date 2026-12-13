#ifndef AUDIO_SERVICE_H
#define AUDIO_SERVICE_H

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include "boards/common/audio/audio_codec.h"

// 麦克风采集与喇叭播放的最小 PCM 服务（不含任何编解码）：
//   采集：MIC -> audio_input 任务 -> 16 kHz 单声道 PCM 回调
//   播放：PlayPcm 入队 -> audio_output 任务 -> 喇叭（按需线性重采样到硬件输出采样率）
// 启停与占用仲裁由 sysmgmt/audio/audio_runtime.h 的 AudioRuntime 负责，调用方先 Acquire 再用本服务。

class AudioService {
public:
    static constexpr int kCaptureSampleRate = 16000;  // 采集输出固定 16 kHz、单声道、PCM16
    static constexpr int kCaptureFrameMs = 60;        // 每次回调交付的时长

    /**
     * @brief 采集回调：在 audio_input 任务中调用，每次交付 kCaptureFrameMs 的 16 kHz 单声道 PCM16。
     *        结束时（达到时长、回调返回 false、StopCapture、读麦失败或服务停止）会再调用一次 (nullptr, 0)，恰好一次。
     *        数据只在回调期间有效；回调须尽快返回（不要做网络或 SD 写入，应拷走后交给别的任务），
     *        且不能在回调里调用 StartCapture / StopCapture / Stop。返回 false 表示结束采集。
     */
    using PcmCallback = std::function<bool(const int16_t* pcm, size_t samples)>;

    AudioService() = default;
    ~AudioService();

    /** @brief 绑定音频硬件并创建资源；失败返回 false */
    bool Initialize(AudioCodec* codec);

    /** @brief 启动 audio_input / audio_output 任务；已启动时不重复创建 */
    void Start();

    /** @brief 结束采集与播放，等待工作任务退出后释放 I2S */
    void Stop();

    /** @brief 查询工作任务是否已启动 */
    bool IsStarted() const {
        return !service_stopped_;
    }

    /**
     * @brief 开始采集 16 kHz 单声道 PCM。
     * @param on_pcm 采集回调，约定见 PcmCallback。
     * @param max_ms 最长采集时长，到达后自动结束；0 表示不限，直到回调返回 false 或 StopCapture。
     * @param error 可选：失败原因（服务未启动、麦克风占用、硬件不支持）。
     * @return 已开始采集返回 true。
     */
    bool StartCapture(PcmCallback on_pcm, uint32_t max_ms = 0, std::string* error = nullptr);

    /** @brief 结束采集并等到结束回调 (nullptr, 0) 交付完毕后返回；未在采集时立即返回。不可在采集回调里调用。 */
    void StopCapture();

    /** @brief 查询是否正在采集（含录音自检） */
    bool IsCapturing() const;

    /**
     * @brief 播放一段单声道 PCM16；sample_rate 与硬件输出不同时线性重采样。
     * @param wait 队列已满时是否阻塞等待空位；false 时队满直接返回 false。
     * @return 已入队返回 true；服务未启动、参数无效或内存不足返回 false。
     */
    bool PlayPcm(std::vector<int16_t>&& pcm, int sample_rate, bool wait = true);

    /** @brief 清空播放队列并尽快停止当前播放（最多再输出一个 60 ms 块） */
    void StopPlayback();

    /** @brief 播放队列已空且没有正在输出的数据 */
    bool IsPlaybackIdle() const;

    /** @brief 录音自检：开启时录到内存（最长 10 秒），关闭时把录音交给播放队列回放 */
    void EnableAudioTesting(bool enable);

private:
    static constexpr uint32_t kTestingMaxMs = 10000;
    static constexpr size_t kMaxPlaybackItems = 8;
    static constexpr uint32_t kPowerTimeoutMs = 15000;
    static constexpr uint32_t kPowerCheckIntervalMs = 1000;
    static constexpr EventBits_t kEventCapture = 1 << 0;      // 采集进行中
    static constexpr EventBits_t kEventTesting = 1 << 1;      // 录音自检进行中
    static constexpr EventBits_t kEventCaptureIdle = 1 << 2;  // 采集已结束并交付结束回调
    static constexpr EventBits_t kEventInputExited = 1 << 4;
    static constexpr EventBits_t kEventOutputExited = 1 << 5;

    AudioCodec* codec_ = nullptr;
    bool codec_started_ = false;
    EventGroupHandle_t event_group_ = nullptr;
    esp_timer_handle_t power_timer_ = nullptr;
    TaskHandle_t input_task_ = nullptr;
    TaskHandle_t output_task_ = nullptr;
    std::atomic<bool> service_stopped_{true};
    std::atomic<bool> input_warmup_{false};  // 开始采集后先丢弃 120 ms，避开上电噪声

    std::mutex capture_mutex_;         // 串行化 StartCapture / StopCapture
    PcmCallback capture_callback_;     // 仅在 kEventCapture 置位期间由 audio_input 任务访问
    uint32_t capture_limit_samples_ = 0;
    uint32_t captured_samples_ = 0;
    std::atomic<bool> capture_stop_{false};

    mutable std::mutex queue_mutex_;  // 保护播放队列、自检缓冲及播放状态
    std::condition_variable queue_cv_;
    std::deque<std::vector<int16_t>> playback_queue_;
    std::vector<int16_t> testing_buffer_;
    bool playing_ = false;               // 输出任务正持有一段数据
    uint32_t playback_generation_ = 0;   // StopPlayback 递增，输出任务据此中断当前段

    std::atomic<int64_t> last_input_time_us_{0};
    std::atomic<int64_t> last_output_time_us_{0};

    bool ReadFrame(std::vector<int16_t>& mono, size_t samples);
    void FinishCapture();
    void InputTask();
    void OutputTask();
    void ParkStoppedTask(EventBits_t bit);
    void KeepPowerTimer();
    void CheckPower();
};

#endif
