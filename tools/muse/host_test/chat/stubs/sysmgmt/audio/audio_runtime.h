// 主机测试桩：录音给一段 300Hz 的正弦（实时节奏），播放只计数。
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
enum class AudioClient : uint32_t { Muse = 1 };
class AudioService {
public:
    using PcmCallback = std::function<bool(const int16_t* pcm, size_t samples)>;
    bool StartCapture(PcmCallback on_pcm, uint32_t max_ms = 0, std::string* error = nullptr);
    void StopCapture();
    bool PlayPcm(std::vector<int16_t>&& pcm, int sample_rate, bool wait = true);
    void StopPlayback() {}
    bool IsPlaybackIdle() const { return true; }
};
class AudioRuntime {
public:
    static AudioRuntime& GetInstance();
    AudioService& Service() { return service_; }
    bool Acquire(AudioClient client, std::function<bool()> still_needed = {});
    void RequestRelease(AudioClient client);
private:
    AudioService service_;
};
// 测试里看的计数
extern std::atomic<int> g_audio_acquires;
extern std::atomic<int> g_audio_releases;
extern std::atomic<size_t> g_played_samples;
extern std::atomic<int> g_play_rate;
