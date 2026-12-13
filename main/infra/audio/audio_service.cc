#include <algorithm>
#include <new>
#include <utility>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/idf_additions.h>
#include "infra/tasks/task_create.h"
#include "audio_service.h"

#define TAG "AudioService"

// 线性插值重采样，仅用于播放端（如 24 kHz 语音降到 16 kHz 硬件）。
static std::vector<int16_t> Resample(const std::vector<int16_t>& in, int from, int to) {
    if (in.empty() || from == to) {
        return in;
    }
    const size_t out_size = static_cast<size_t>(static_cast<uint64_t>(in.size()) * to / from);
    std::vector<int16_t> out(out_size);
    for (size_t i = 0; i < out_size; ++i) {
        const uint64_t pos = static_cast<uint64_t>(i) * from;  // 以 1/to 为单位的源位置
        const size_t index = static_cast<size_t>(pos / to);
        const int32_t frac = static_cast<int32_t>(pos % to);
        const int32_t a = in[std::min(index, in.size() - 1)];
        const int32_t b = in[std::min(index + 1, in.size() - 1)];
        out[i] = static_cast<int16_t>(a + (b - a) * frac / to);
    }
    return out;
}

AudioService::~AudioService() {
    if (!service_stopped_) {
        Stop();
    }
    if (power_timer_ != nullptr) {
        esp_timer_delete(power_timer_);
    }
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
}

bool AudioService::Initialize(AudioCodec* codec) {
    if (codec == nullptr) {
        ESP_LOGE(TAG, "operation=initialize stage=codec result=unavailable");
        return false;
    }
    if (power_timer_ != nullptr) {
        if (codec_ != codec) {
            ESP_LOGE(TAG, "operation=initialize result=codec_changed");
            return false;
        }
        return true;
    }
    if (event_group_ == nullptr) {
        event_group_ = xEventGroupCreate();
        if (event_group_ == nullptr) {
            ESP_LOGE(TAG, "operation=initialize stage=event_group result=no_memory");
            return false;
        }
        xEventGroupSetBits(event_group_, kEventCaptureIdle);
    }
    const esp_timer_create_args_t args = {
        .callback = [](void* arg) { static_cast<AudioService*>(arg)->CheckPower(); },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "audio_power_timer",
        .skip_unhandled_events = true,
    };
    const auto result = esp_timer_create(&args, &power_timer_);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "operation=initialize stage=power_timer code=%d", static_cast<int>(result));
        return false;
    }
    codec_ = codec;
    return true;
}

void AudioService::Start() {
    if (!service_stopped_) {
        return;
    }
    if (codec_ == nullptr || event_group_ == nullptr || power_timer_ == nullptr) {
        ESP_LOGE(TAG, "Start failed: codec not initialized");
        return;
    }
    if (!codec_started_ || !codec_->HardwareReady()) {
        codec_->Start();
        codec_started_ = codec_->HardwareReady();
    }
    if (!codec_->HardwareReady()) {
        ESP_LOGE(TAG, "Audio start deferred: I2S resources unavailable");
        return;
    }
    xEventGroupClearBits(event_group_, kEventInputExited | kEventOutputExited | kEventCapture | kEventTesting);
    xEventGroupSetBits(event_group_, kEventCaptureIdle);
    service_stopped_ = false;
    if (esp_timer_start_periodic(power_timer_, kPowerCheckIntervalMs * 1000) != ESP_OK) {
        ESP_LOGE(TAG, "operation=start stage=power_timer result=failed");
        Stop();
        return;
    }
    // 栈放 PSRAM：内部 DRAM 碎片时创建任务易失败；TCB 仍在内部
    constexpr UBaseType_t kStackCaps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    if (FirmwareCreateTask(
            [](void* arg) {
                auto* self = static_cast<AudioService*>(arg);
                self->InputTask();
                self->ParkStoppedTask(kEventInputExited);
            },
            "audio_input", 4096, this, 8, &input_task_, tskNO_AFFINITY, kStackCaps) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create audio_input");
        input_task_ = nullptr;
        Stop();
        return;
    }
    if (FirmwareCreateTask(
            [](void* arg) {
                auto* self = static_cast<AudioService*>(arg);
                self->OutputTask();
                self->ParkStoppedTask(kEventOutputExited);
            },
            "audio_output", 3072, this, configMAX_PRIORITIES - 2, &output_task_, tskNO_AFFINITY,
            kStackCaps) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create audio_output");
        output_task_ = nullptr;
        Stop();
        return;
    }
    ESP_LOGI(TAG, "Audio tasks started");
}

void AudioService::Stop() {
    if (service_stopped_ && input_task_ == nullptr && output_task_ == nullptr) {
        if (codec_) {
            codec_->ReleaseHardware();
        }
        return;
    }
    if (power_timer_) {
        esp_timer_stop_blocking(power_timer_, portMAX_DELAY);
    }
    service_stopped_ = true;
    capture_stop_ = true;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        playback_queue_.clear();
        testing_buffer_.clear();
        ++playback_generation_;
        queue_cv_.notify_all();
    }
    // 唤醒在等事件的输入任务；它看到 service_stopped_ 后交付采集结束回调再退出。
    xEventGroupSetBits(event_group_, kEventTesting);
    EventBits_t expected = 0;
    if (input_task_) {
        expected |= kEventInputExited;
    }
    if (output_task_) {
        expected |= kEventOutputExited;
    }
    while (expected &&
           (xEventGroupWaitBits(event_group_, expected, pdFALSE, pdTRUE, pdMS_TO_TICKS(2000)) & expected) != expected) {
        ESP_LOGW(TAG, "Waiting for audio workers to finish before releasing I2S");
    }
    if (input_task_) {
        vTaskDeleteWithCaps(input_task_);
    }
    if (output_task_) {
        vTaskDeleteWithCaps(output_task_);
    }
    input_task_ = output_task_ = nullptr;
    xEventGroupClearBits(event_group_, kEventCapture | kEventTesting);
    xEventGroupSetBits(event_group_, kEventCaptureIdle);
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        playing_ = false;
    }
    if (codec_) {
        codec_->ReleaseHardware();
    }
}

bool AudioService::StartCapture(PcmCallback on_pcm, uint32_t max_ms, std::string* error) try {
    std::lock_guard<std::mutex> lock(capture_mutex_);
    const auto fail = [error](const char* message) {
        if (error) {
            *error = message;
        }
        return false;
    };
    if (error) {
        error->clear();
    }
    if (service_stopped_ || codec_ == nullptr) {
        return fail("audio service not started");
    }
    if (!on_pcm) {
        return fail("callback missing");
    }
    if (codec_->input_sample_rate() != kCaptureSampleRate ||
        (codec_->input_channels() != 1 && codec_->input_channels() != 2)) {
        return fail("unsupported microphone format");
    }
    if (xEventGroupGetBits(event_group_) & (kEventCapture | kEventTesting)) {
        return fail("microphone busy");
    }
    capture_callback_ = std::move(on_pcm);
    capture_limit_samples_ = static_cast<uint32_t>(static_cast<uint64_t>(max_ms) * kCaptureSampleRate / 1000);
    captured_samples_ = 0;
    capture_stop_ = false;
    input_warmup_ = true;
    xEventGroupClearBits(event_group_, kEventCaptureIdle);
    xEventGroupSetBits(event_group_, kEventCapture);
    return true;
} catch (const std::bad_alloc&) {
    ESP_LOGE(TAG, "operation=start_capture result=no_memory");
    return false;
}

void AudioService::StopCapture() {
    if (event_group_ == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(capture_mutex_);
    if ((xEventGroupGetBits(event_group_) & kEventCapture) == 0) {
        return;
    }
    capture_stop_ = true;
    while ((xEventGroupWaitBits(event_group_, kEventCaptureIdle, pdFALSE, pdTRUE, pdMS_TO_TICKS(2000)) &
            kEventCaptureIdle) == 0) {
        ESP_LOGW(TAG, "Waiting for capture to finish");
    }
}

bool AudioService::IsCapturing() const {
    return event_group_ != nullptr && (xEventGroupGetBits(event_group_) & (kEventCapture | kEventTesting));
}

bool AudioService::PlayPcm(std::vector<int16_t>&& pcm, int sample_rate, bool wait) try {
    if (codec_ == nullptr || sample_rate <= 0 || pcm.empty()) {
        return false;
    }
    std::vector<int16_t> data = sample_rate == codec_->output_sample_rate()
                                    ? std::move(pcm)
                                    : Resample(pcm, sample_rate, codec_->output_sample_rate());
    std::unique_lock<std::mutex> lock(queue_mutex_);
    if (playback_queue_.size() >= kMaxPlaybackItems) {
        if (!wait) {
            return false;
        }
        queue_cv_.wait(lock, [this] { return service_stopped_ || playback_queue_.size() < kMaxPlaybackItems; });
    }
    if (service_stopped_) {
        return false;
    }
    playback_queue_.push_back(std::move(data));
    queue_cv_.notify_all();
    return true;
} catch (const std::bad_alloc&) {
    ESP_LOGE(TAG, "operation=play_pcm result=no_memory");
    return false;
}

void AudioService::StopPlayback() {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    playback_queue_.clear();
    ++playback_generation_;
    queue_cv_.notify_all();
}

bool AudioService::IsPlaybackIdle() const {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return playback_queue_.empty() && !playing_;
}

void AudioService::EnableAudioTesting(bool enable) {
    if (event_group_ == nullptr) {
        return;
    }
    if (enable) {
        if (service_stopped_ || (xEventGroupGetBits(event_group_) & kEventCapture)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            testing_buffer_.clear();
        }
        input_warmup_ = true;
        xEventGroupSetBits(event_group_, kEventTesting);
        return;
    }
    xEventGroupClearBits(event_group_, kEventTesting);
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (!testing_buffer_.empty() && !service_stopped_) {
        // 自检录音与硬件同为 16 kHz；回放时整段入队。
        playback_queue_.push_back(std::move(testing_buffer_));
        queue_cv_.notify_all();
    }
    testing_buffer_ = {};
}

void AudioService::KeepPowerTimer() {
    esp_timer_stop(power_timer_);
    esp_timer_start_periodic(power_timer_, kPowerCheckIntervalMs * 1000);
}

bool AudioService::ReadFrame(std::vector<int16_t>& mono, size_t samples) {
    if (!codec_->input_enabled()) {
        KeepPowerTimer();
        codec_->EnableInput(true);
    }
    const int channels = codec_->input_channels();
    mono.resize(samples * channels);
    if (!codec_->InputData(mono)) {
        return false;
    }
    if (channels == 2) {
        // 双声道输入为「麦克风 + 播放参考」，只取麦克风声道。
        for (size_t i = 0; i < samples; ++i) {
            mono[i] = mono[i * 2];
        }
        mono.resize(samples);
    }
    last_input_time_us_.store(esp_timer_get_time());
    return true;
}

void AudioService::FinishCapture() {
    // 仅由输入任务调用：先交付结束回调，再撤销采集状态，StopCapture 等的就是这一步。
    if (capture_callback_) {
        try {
            capture_callback_(nullptr, 0);
        } catch (...) {
            ESP_LOGE(TAG, "operation=capture_end_callback result=exception");
        }
    }
    capture_callback_ = nullptr;
    xEventGroupClearBits(event_group_, kEventCapture);
    xEventGroupSetBits(event_group_, kEventCaptureIdle);
}

void AudioService::InputTask() {
    constexpr size_t kFrameSamples = kCaptureSampleRate * kCaptureFrameMs / 1000;
    std::vector<int16_t> frame;
    uint32_t failures = 0;
    for (;;) {
        const EventBits_t bits =
            xEventGroupWaitBits(event_group_, kEventCapture | kEventTesting, pdFALSE, pdFALSE, portMAX_DELAY);
        if (service_stopped_) {
            if (bits & kEventCapture) {
                FinishCapture();
            }
            break;
        }
        if (input_warmup_.exchange(false)) {
            vTaskDelay(pdMS_TO_TICKS(120));
            continue;
        }
        try {
            if (bits & kEventCapture) {
                bool keep = !capture_stop_.load();
                if (keep && !ReadFrame(frame, kFrameSamples)) {
                    if (++failures == 1 || failures % 64 == 0) {
                        ESP_LOGE(TAG, "operation=capture stage=read result=failed count=%lu",
                                 static_cast<unsigned long>(failures));
                    }
                    keep = false;
                }
                if (keep) {
                    keep = capture_callback_(frame.data(), frame.size());
                    captured_samples_ += frame.size();
                    if (capture_limit_samples_ != 0 && captured_samples_ >= capture_limit_samples_) {
                        keep = false;
                    }
                }
                if (!keep || capture_stop_.load()) {
                    FinishCapture();
                }
                continue;
            }
            if (bits & kEventTesting) {
                if (!ReadFrame(frame, kFrameSamples)) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                    continue;
                }
                bool full = false;
                {
                    std::lock_guard<std::mutex> lock(queue_mutex_);
                    if (xEventGroupGetBits(event_group_) & kEventTesting) {
                        testing_buffer_.insert(testing_buffer_.end(), frame.begin(), frame.end());
                        full = testing_buffer_.size() >= kTestingMaxMs * kCaptureSampleRate / 1000;
                    }
                }
                if (full) {
                    ESP_LOGW(TAG, "Audio testing buffer is full, stopping audio testing");
                    EnableAudioTesting(false);
                }
            }
        } catch (const std::bad_alloc&) {
            ESP_LOGE(TAG, "operation=capture result=no_memory");
            if (bits & kEventCapture) {
                FinishCapture();
            } else {
                xEventGroupClearBits(event_group_, kEventTesting);
            }
        } catch (...) {
            ESP_LOGE(TAG, "operation=capture result=callback_exception");
            if (bits & kEventCapture) {
                FinishCapture();
            }
        }
    }
    ESP_LOGI(TAG, "Audio input task stopped");
}

void AudioService::OutputTask() {
    constexpr size_t kChunk = 960;  // 60 ms @ 16 kHz，StopPlayback 最多再响这么久
    std::vector<int16_t> chunk;
    for (;;) {
        std::vector<int16_t> data;
        uint32_t generation;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            playing_ = false;
            queue_cv_.wait(lock, [this] { return service_stopped_ || !playback_queue_.empty(); });
            if (service_stopped_) {
                break;
            }
            data = std::move(playback_queue_.front());
            playback_queue_.pop_front();
            playing_ = true;
            generation = playback_generation_;
            queue_cv_.notify_all();
        }
        try {
            if (!codec_->output_enabled()) {
                KeepPowerTimer();
                codec_->EnableOutput(true);
            }
            for (size_t offset = 0; offset < data.size() && !service_stopped_; offset += kChunk) {
                {
                    std::lock_guard<std::mutex> lock(queue_mutex_);
                    if (generation != playback_generation_) {
                        break;
                    }
                }
                const size_t count = std::min(kChunk, data.size() - offset);
                chunk.assign(data.begin() + offset, data.begin() + offset + count);
                codec_->OutputData(chunk);
                last_output_time_us_.store(esp_timer_get_time());
            }
        } catch (...) {
            ESP_LOGE(TAG, "operation=playback result=exception");
        }
    }
    ESP_LOGI(TAG, "Audio output task stopped");
}

void AudioService::ParkStoppedTask(EventBits_t bit) {
    xEventGroupSetBits(event_group_, bit);
    // 所有者收到信号后可能立刻删除本任务；这里不再做任何资源操作。
    for (;;) {
        vTaskSuspend(nullptr);
    }
}

void AudioService::CheckPower() {
    const int64_t now = esp_timer_get_time();
    if ((now - last_input_time_us_.load()) / 1000 > kPowerTimeoutMs && codec_->input_enabled() && !IsCapturing()) {
        codec_->EnableInput(false);
    }
    if ((now - last_output_time_us_.load()) / 1000 > kPowerTimeoutMs && codec_->output_enabled() &&
        IsPlaybackIdle()) {
        codec_->EnableOutput(false);
    }
    if (!codec_->input_enabled() && !codec_->output_enabled()) {
        esp_timer_stop(power_timer_);
    }
}
