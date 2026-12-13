// muse_chat.cc 主机测试的桩实现：FreeRTOS（std::thread）、任务队列、NVS、音频、会话层请求。
// SPDX-License-Identifier: Apache-2.0
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

#include "business/muse/muse_brief.h"
#include "business/muse/muse_service.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "infra/storage/settings.h"
#include "infra/tasks/task_create.h"
#include "muse_link.h"
#include "sysmgmt/audio/audio_runtime.h"
#include "sysmgmt/tasks/task_executor.h"

// ---- FreeRTOS -------------------------------------------------------------------------

struct HostTask {
    std::mutex mu;
    std::condition_variable cv;
    uint32_t count = 0;
};

struct TaskExit {};

static thread_local HostTask* t_task = nullptr;

TaskHandle_t xTaskGetCurrentTaskHandle() {
    if (!t_task) {
        t_task = new HostTask;  // 主线程等：只为了能收通知
    }
    return t_task;
}

void xTaskNotifyGive(TaskHandle_t task) {
    std::lock_guard<std::mutex> lock(task->mu);
    task->count++;
    task->cv.notify_all();
}

uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks) {
    HostTask* task = xTaskGetCurrentTaskHandle();
    std::unique_lock<std::mutex> lock(task->mu);
    task->cv.wait_for(lock, std::chrono::milliseconds(ticks), [task] { return task->count > 0; });
    const uint32_t value = task->count;
    task->count = clear ? 0 : (task->count ? task->count - 1 : 0);
    return value;
}

void vTaskDelay(TickType_t ticks) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ticks));
}

void vTaskDeleteWithCaps(TaskHandle_t) {
    throw TaskExit{};
}

BaseType_t FirmwareCreateTask(TaskFunction_t entry, const char*, uint32_t, void* argument, UBaseType_t,
                              TaskHandle_t* handle, BaseType_t, uint32_t) {
    auto* task = new HostTask;
    if (handle) {
        *handle = task;
    }
    std::thread([entry, argument, task] {
        t_task = task;
        try {
            entry(argument);
        } catch (const TaskExit&) {
        }
    }).detach();
    return pdPASS;
}

struct HostSemaphore {
    std::mutex mu;
    std::condition_variable cv;
    bool given = false;
};

SemaphoreHandle_t xSemaphoreCreateBinary() {
    return new HostSemaphore;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s) {
    std::lock_guard<std::mutex> lock(s->mu);
    s->given = true;
    s->cv.notify_all();
    return pdTRUE;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks) {
    std::unique_lock<std::mutex> lock(s->mu);
    if (!s->cv.wait_for(lock, std::chrono::milliseconds(ticks), [s] { return s->given; })) {
        return pdFALSE;
    }
    s->given = false;
    return pdTRUE;
}

void vSemaphoreDelete(SemaphoreHandle_t s) {
    delete s;
}

// ---- 任务队列：每个领域一个串行线程 -----------------------------------------------------

namespace {
struct Worker {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::function<void()>> queue;
    bool started = false;
};
Worker g_workers[8];
}  // namespace

bool TaskExecutor::Schedule(std::function<void()> callback, TaskDomain domain) {
    Worker& w = g_workers[static_cast<int>(domain)];
    std::lock_guard<std::mutex> lock(w.mu);
    w.queue.push_back(std::move(callback));
    if (!w.started) {
        w.started = true;
        std::thread([&w] {
            for (;;) {
                std::function<void()> job;
                {
                    std::unique_lock<std::mutex> lock(w.mu);
                    w.cv.wait(lock, [&w] { return !w.queue.empty(); });
                    job = std::move(w.queue.front());
                    w.queue.pop_front();
                }
                job();
            }
        }).detach();
    }
    w.cv.notify_all();
    return true;
}

// ---- NVS --------------------------------------------------------------------------------

static std::mutex g_nvs_mu;
static std::map<std::string, std::string> g_nvs;

Settings::Settings(const std::string& ns, bool) : ns_(ns) {}

bool Settings::GetBool(const std::string& key, bool default_value) {
    std::lock_guard<std::mutex> lock(g_nvs_mu);
    auto it = g_nvs.find(ns_ + "/" + key);
    return it == g_nvs.end() ? default_value : it->second == "1";
}

bool Settings::SetBool(const std::string& key, bool value) {
    std::lock_guard<std::mutex> lock(g_nvs_mu);
    g_nvs[ns_ + "/" + key] = value ? "1" : "0";
    return true;
}

std::string Settings::GetString(const std::string& key, const std::string& default_value) {
    std::lock_guard<std::mutex> lock(g_nvs_mu);
    auto it = g_nvs.find(ns_ + "/" + key);
    return it == g_nvs.end() ? default_value : it->second;
}

bool Settings::SetString(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lock(g_nvs_mu);
    g_nvs[ns_ + "/" + key] = value;
    return true;
}

std::string HostNvsGet(const std::string& key) {
    std::lock_guard<std::mutex> lock(g_nvs_mu);
    auto it = g_nvs.find(key);
    return it == g_nvs.end() ? std::string() : it->second;
}

// ---- 音频 -------------------------------------------------------------------------------

std::atomic<int> g_audio_acquires{0};
std::atomic<int> g_audio_releases{0};
std::atomic<size_t> g_played_samples{0};
std::atomic<int> g_play_rate{0};

static std::mutex g_cap_mu;
static std::thread g_cap_thread;
static std::atomic<bool> g_cap_stop{false};

AudioRuntime& AudioRuntime::GetInstance() {
    static AudioRuntime runtime;
    return runtime;
}

bool AudioRuntime::Acquire(AudioClient, std::function<bool()> still_needed) {
    if (still_needed && !still_needed()) {
        return false;
    }
    g_audio_acquires++;
    return true;
}

void AudioRuntime::RequestRelease(AudioClient) {
    g_audio_releases++;
}

bool AudioService::StartCapture(PcmCallback on_pcm, uint32_t max_ms, std::string*) {
    std::lock_guard<std::mutex> lock(g_cap_mu);
    if (g_cap_thread.joinable()) {
        return false;
    }
    g_cap_stop = false;
    g_cap_thread = std::thread([on_pcm, max_ms] {
        int16_t frame[960];
        uint32_t done_ms = 0;
        double phase = 0;
        while (!g_cap_stop && (max_ms == 0 || done_ms < max_ms)) {
            for (int16_t& s : frame) {
                s = static_cast<int16_t>(3000 * std::sin(phase));
                phase += 2 * M_PI * 300 / 16000;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            done_ms += 60;
            if (!on_pcm(frame, 960)) {
                break;
            }
        }
        on_pcm(nullptr, 0);
    });
    return true;
}

void AudioService::StopCapture() {
    std::lock_guard<std::mutex> lock(g_cap_mu);
    g_cap_stop = true;
    if (g_cap_thread.joinable()) {
        g_cap_thread.join();
    }
}

bool AudioService::PlayPcm(std::vector<int16_t>&& pcm, int sample_rate, bool) {
    g_played_samples += pcm.size();
    g_play_rate = sample_rate;
    return true;
}

// ---- 业务层的其他依赖 ----------------------------------------------------------------------

size_t MuseUtf8Prefix(const std::string& text, size_t max_bytes) {
    size_t n = std::min(text.size(), max_bytes);
    while (n > 0 && n < text.size() && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80) {
        --n;
    }
    return n;
}

int MuseServiceRequest(const char* method, const char* path, const char* body, uint32_t timeout_ms, int* status_out,
                       char* resp, size_t resp_cap, size_t* resp_len) {
    muse_link_request_t request = {};
    request.method = method;
    request.path = path;
    request.body = body;
    request.body_len = body ? std::strlen(body) : 0;
    request.timeout_ms = timeout_ms;
    return static_cast<int>(muse_link_request(&request, status_out, resp, resp_cap, resp_len));
}
