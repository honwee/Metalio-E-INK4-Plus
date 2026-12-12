#include "business/muse/muse_store.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <vector>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_rom_crc.h>
#include <nvs.h>
#include <nvs_flash.h>
#include "sdkconfig.h"
#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_paths.h"
#include "muse_link.h"

static constexpr const char* kTag = "MuseStore";
static constexpr const char* kNamespace = "muse";
static constexpr const char* kCredKey = "cred";
static constexpr uint32_t kBlobMagic = 0x3153554d;  // "MUS1"
static constexpr size_t kFieldCount = 6;
static constexpr size_t kUrlMax = 255;
static constexpr size_t kNodeIdMax = 32;
static constexpr size_t kSdkTokenMax = 96;
static constexpr size_t kSdFileMax = 1024;

// blob 布局：头 + 六段不带结尾 0 的字符串（顺序见 Pack）+ 对前面全部内容的 CRC32。
struct __attribute__((packed)) BlobHeader {
    uint32_t magic;
    uint8_t version;
    uint8_t reserved[3];
    int64_t saved_at;
    uint16_t length[kFieldCount];
};

static std::mutex s_mutex;           // 保护下面的内存快照，并串行化 NVS 读写
static MuseCredentials s_cache;      // 已配对时的凭据（堆上；token 只在内存与 NVS 里）
static bool s_loaded = false;
static bool s_paired = false;
static bool s_read_failed = false;
static std::atomic<uint32_t> s_generation{1};
static uint32_t s_nvs_free = 0;
static uint32_t s_blob_bytes = 0;

// 给界面与调试通道的快照单独加锁：s_mutex 在写 Flash 期间一直被持有，UI 任务不能等它。
static std::mutex s_info_mutex;
static MuseStoreInfo s_info;

static std::mutex s_sd_mutex;
static MuseSdConfig s_sd;

static const std::string* Fields(const MuseCredentials& c, size_t index) {
    const std::string* fields[kFieldCount] = {&c.access_token, &c.refresh_token, &c.node_id,
                                              &c.preferred_vm_id, &c.api_url, &c.noise_host};
    return fields[index];
}

static bool Pack(const MuseCredentials& c, std::vector<uint8_t>& out) {
    if (c.access_token.empty() || c.access_token.size() > MUSE_LINK_TOKEN_MAX || c.refresh_token.empty() ||
        c.refresh_token.size() > MUSE_LINK_TOKEN_MAX || c.node_id.empty() || c.node_id.size() > kNodeIdMax ||
        c.preferred_vm_id.size() > MUSE_LINK_VM_ID_MAX || c.api_url.size() > kUrlMax ||
        c.noise_host.size() > kUrlMax) {
        return false;
    }
    BlobHeader header{};
    header.magic = kBlobMagic;
    header.version = 1;
    header.saved_at = c.access_token_saved_at;
    size_t total = sizeof(header);
    for (size_t i = 0; i < kFieldCount; ++i) {
        header.length[i] = static_cast<uint16_t>(Fields(c, i)->size());
        total += Fields(c, i)->size();
    }
    out.resize(total + sizeof(uint32_t));
    std::memcpy(out.data(), &header, sizeof(header));
    size_t offset = sizeof(header);
    for (size_t i = 0; i < kFieldCount; ++i) {
        std::memcpy(out.data() + offset, Fields(c, i)->data(), Fields(c, i)->size());
        offset += Fields(c, i)->size();
    }
    const uint32_t crc = esp_rom_crc32_le(0, out.data(), offset);
    std::memcpy(out.data() + offset, &crc, sizeof(crc));
    return true;
}

static bool Unpack(const uint8_t* data, size_t size, MuseCredentials& out) {
    BlobHeader header{};
    if (size < sizeof(header) + sizeof(uint32_t)) {
        return false;
    }
    std::memcpy(&header, data, sizeof(header));
    size_t total = sizeof(header);
    for (size_t i = 0; i < kFieldCount; ++i) {
        total += header.length[i];
    }
    if (header.magic != kBlobMagic || header.version != 1 || total + sizeof(uint32_t) != size) {
        return false;
    }
    uint32_t crc = 0;
    std::memcpy(&crc, data + total, sizeof(crc));
    if (crc != esp_rom_crc32_le(0, data, total)) {
        return false;
    }
    std::string* fields[kFieldCount] = {&out.access_token, &out.refresh_token, &out.node_id,
                                        &out.preferred_vm_id, &out.api_url, &out.noise_host};
    size_t offset = sizeof(header);
    for (size_t i = 0; i < kFieldCount; ++i) {
        fields[i]->assign(reinterpret_cast<const char*>(data) + offset, header.length[i]);
        offset += header.length[i];
    }
    out.access_token_saved_at = header.saved_at;
    return !out.access_token.empty() && !out.refresh_token.empty() && !out.node_id.empty();
}

static void WipeString(std::string& text) {
    // 释放前覆盖，token 不在已释放的堆里多留一份
    volatile char* p = text.data();
    for (size_t i = 0; i < text.size(); ++i) {
        p[i] = 0;
    }
    text.clear();
}

static void WipeCredentials(MuseCredentials& c) {
    WipeString(c.access_token);
    WipeString(c.refresh_token);
    c = {};
}

// 调用方持有 s_mutex
static void UpdateNvsStatsLocked() {
    nvs_stats_t stats{};
    if (nvs_get_stats(nullptr, &stats) == ESP_OK) {
        s_nvs_free = static_cast<uint32_t>(stats.free_entries);
    }
}

// 调用方持有 s_mutex：把当前状态发布给不碰 Flash 的读者
static void PublishInfoLocked() {
    MuseStoreInfo info;
    info.loaded = s_loaded;
    info.paired = s_paired;
    info.read_failed = s_read_failed;
    info.nvs_free_entries = s_nvs_free;
    info.blob_bytes = s_blob_bytes;
    if (s_paired) {
        std::snprintf(info.node_id, sizeof(info.node_id), "%s", s_cache.node_id.c_str());
    }
    std::lock_guard<std::mutex> lock(s_info_mutex);
    s_info = info;
}

// 只在第一次调用时读 Flash
static void LoadOnceLocked();

// 调用方持有 s_mutex
static void EnsureLoadedLocked() {
    if (s_loaded) {
        return;
    }
    LoadOnceLocked();
    PublishInfoLocked();
}

static void LoadOnceLocked() {
    s_loaded = true;
    s_paired = false;
    s_read_failed = false;
    nvs_handle_t handle = 0;
    esp_err_t result = nvs_open(kNamespace, NVS_READONLY, &handle);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        UpdateNvsStatsLocked();
        return;
    }
    if (result != ESP_OK) {
        s_read_failed = true;
        ESP_LOGE(kTag, "operation=load stage=open code=0x%x", static_cast<unsigned>(result));
        return;
    }
    size_t size = 0;
    result = nvs_get_blob(handle, kCredKey, nullptr, &size);
    if (result == ESP_OK && size > 0 && size <= 8192) {
        std::vector<uint8_t> blob(size);
        result = nvs_get_blob(handle, kCredKey, blob.data(), &size);
        if (result == ESP_OK) {
            MuseCredentials loaded;
            if (Unpack(blob.data(), size, loaded)) {
                s_cache = std::move(loaded);
                s_paired = true;
                s_blob_bytes = static_cast<uint32_t>(size);
            } else {
                // 内容损坏：按未配对处理（blob 的改写是原子的，正常不会走到这里）
                ESP_LOGE(kTag, "operation=load stage=decode result=invalid bytes=%u", static_cast<unsigned>(size));
            }
        }
        std::fill(blob.begin(), blob.end(), 0);
    }
    if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND) {
        s_read_failed = true;
        ESP_LOGE(kTag, "operation=load stage=read code=0x%x", static_cast<unsigned>(result));
    }
    nvs_close(handle);
    UpdateNvsStatsLocked();
    ESP_LOGI(kTag, "operation=load paired=%d blob_bytes=%u nvs_free_entries=%u", s_paired,
             static_cast<unsigned>(s_blob_bytes), static_cast<unsigned>(s_nvs_free));
}

// 调用方持有 s_mutex。blob 为空表示删除。
static bool WriteBlobLocked(const std::vector<uint8_t>* blob) {
    nvs_handle_t handle = 0;
    esp_err_t result = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (result != ESP_OK) {
        ESP_LOGE(kTag, "operation=write stage=open code=0x%x", static_cast<unsigned>(result));
        return false;
    }
    if (blob) {
        result = nvs_set_blob(handle, kCredKey, blob->data(), blob->size());
    } else {
        result = nvs_erase_key(handle, kCredKey);
        if (result == ESP_ERR_NVS_NOT_FOUND) {
            result = ESP_OK;
        }
    }
    if (result == ESP_OK) {
        result = nvs_commit(handle);
    }
    nvs_close(handle);
    UpdateNvsStatsLocked();
    if (result != ESP_OK) {
        // 常见原因：NVS 分区只有 16KB，放不下新旧两份 blob（ESP_ERR_NVS_NOT_ENOUGH_SPACE = 0x1105）
        ESP_LOGE(kTag, "operation=write stage=%s code=0x%x bytes=%u nvs_free_entries=%u", blob ? "set" : "erase",
                 static_cast<unsigned>(result), static_cast<unsigned>(blob ? blob->size() : 0),
                 static_cast<unsigned>(s_nvs_free));
        return false;
    }
    return true;
}

bool MuseStoreLoad(MuseCredentials& out) try {
    std::lock_guard<std::mutex> lock(s_mutex);
    EnsureLoadedLocked();
    if (!s_paired) {
        out = {};
        return false;
    }
    out = s_cache;
    return true;
} catch (const std::bad_alloc&) {
    out = {};
    return false;
}

bool MuseStoreSave(const MuseCredentials& credentials) try {
    std::vector<uint8_t> blob;
    if (!Pack(credentials, blob)) {
        ESP_LOGE(kTag, "operation=save result=invalid_fields");
        return false;
    }
    MuseCredentials copy = credentials;
    std::lock_guard<std::mutex> lock(s_mutex);
    EnsureLoadedLocked();
    const bool ok = WriteBlobLocked(&blob);
    std::fill(blob.begin(), blob.end(), 0);
    if (!ok) {
        WipeCredentials(copy);
        PublishInfoLocked();
        return false;
    }
    WipeCredentials(s_cache);
    s_cache = std::move(copy);
    s_paired = true;
    s_read_failed = false;
    s_blob_bytes = static_cast<uint32_t>(blob.size());
    s_generation.fetch_add(1);
    PublishInfoLocked();
    ESP_LOGI(kTag, "operation=save result=ok blob_bytes=%u nvs_free_entries=%u", static_cast<unsigned>(s_blob_bytes),
             static_cast<unsigned>(s_nvs_free));
    return true;
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=save result=no_memory");
    return false;
}

bool MuseStoreUpdateTokens(const char* access_token, const char* refresh_token, int64_t saved_at,
                           uint32_t generation) try {
    if (!access_token || !refresh_token) {
        return false;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    EnsureLoadedLocked();
    if (!s_paired || generation != s_generation.load()) {
        ESP_LOGW(kTag, "operation=rotate result=stale");
        return false;
    }
    MuseCredentials next = s_cache;
    next.access_token = access_token;
    next.refresh_token = refresh_token;
    next.access_token_saved_at = saved_at;
    std::vector<uint8_t> blob;
    const bool ok = Pack(next, blob) && WriteBlobLocked(&blob);
    std::fill(blob.begin(), blob.end(), 0);
    if (!ok) {
        WipeCredentials(next);
        PublishInfoLocked();
        return false;
    }
    WipeCredentials(s_cache);
    s_cache = std::move(next);
    s_blob_bytes = static_cast<uint32_t>(blob.size());
    PublishInfoLocked();
    // 轮换不改代次：同一会话接下来的轮换仍然有效
    return true;
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=rotate result=no_memory");
    return false;
}

bool MuseStoreClear(uint32_t generation) {
    std::lock_guard<std::mutex> lock(s_mutex);
    EnsureLoadedLocked();
    if (generation != 0 && generation != s_generation.load()) {
        ESP_LOGW(kTag, "operation=clear result=stale");
        return false;
    }
    const bool ok = WriteBlobLocked(nullptr);
    if (ok) {
        WipeCredentials(s_cache);
        s_paired = false;
        s_read_failed = false;
        s_blob_bytes = 0;
        s_generation.fetch_add(1);
        ESP_LOGI(kTag, "operation=clear result=ok");
    }
    PublishInfoLocked();
    return ok;
}

uint32_t MuseStoreGeneration() {
    return s_generation.load();
}

MuseStoreInfo MuseStoreGetInfo() {
    std::lock_guard<std::mutex> lock(s_info_mutex);
    return s_info;
}

std::string MuseStoreDefaultNodeId() {
    uint8_t mac[6] = {};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        return "gadget-000000";
    }
    char text[24];
    std::snprintf(text, sizeof(text), "gadget-%02x%02x%02x", mac[3], mac[4], mac[5]);
    return text;
}

// ---- SD 上的 SDK token 与开发配置 ------------------------------------------------

enum class SdRead { Ok, Missing, Failed };

// 读整个小文件；调用方持有 SD 事务。
static SdRead ReadSmallFile(const char* path, std::string& out) {
    out.clear();
    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(path, "rb"), std::fclose);
    if (!file) {
        return errno == ENOENT ? SdRead::Missing : SdRead::Failed;
    }
    char buffer[256];
    for (;;) {
        const size_t n = std::fread(buffer, 1, sizeof(buffer), file.get());
        if (n == 0) {
            break;
        }
        if (out.size() + n > kSdFileMax) {
            return SdRead::Failed;
        }
        out.append(buffer, n);
    }
    return std::ferror(file.get()) ? SdRead::Failed : SdRead::Ok;
}

// 取出第 index 行（从 0 起），去掉 BOM、首尾空白与回车。
static std::string Line(const std::string& text, int index) {
    size_t start = 0;
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) {
        start = 3;
    }
    for (int i = 0; i < index; ++i) {
        const size_t newline = text.find('\n', start);
        if (newline == std::string::npos) {
            return {};
        }
        start = newline + 1;
    }
    size_t end = text.find('\n', start);
    if (end == std::string::npos) {
        end = text.size();
    }
    while (start < end && (text[start] == ' ' || text[start] == '\t')) {
        ++start;
    }
    while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r')) {
        --end;
    }
    return text.substr(start, end - start);
}

static bool IsPrintableAscii(const std::string& text) {
    for (const char c : text) {
        if (c <= 0x20 || c >= 0x7f) {
            return false;
        }
    }
    return !text.empty();
}

static bool StartsWith(const std::string& text, const char* prefix) {
    return text.compare(0, std::strlen(prefix), prefix) == 0;
}

bool MuseStoreRefreshSdConfig() try {
    MuseSdConfig next;
    {
        SdAccessTransaction access;
        if (!access) {
            ESP_LOGW(kTag, "operation=sd_config stage=access code=%s", StorageErrorName(access.Error().code));
            std::lock_guard<std::mutex> lock(s_sd_mutex);
            s_sd.read_ok = false;
            return false;
        }
        std::string text;
        const SdRead token = ReadSmallFile(SD_PATH_MUSE_SDK_TOKEN, text);
        if (token == SdRead::Failed) {
            ESP_LOGW(kTag, "operation=sd_config stage=sdk_token result=read_failed");
            std::lock_guard<std::mutex> lock(s_sd_mutex);
            s_sd.read_ok = false;
            return false;
        }
        if (token == SdRead::Ok) {
            std::string line = Line(text, 0);
            if (IsPrintableAscii(line) && line.size() <= kSdkTokenMax && StartsWith(line, "mgst_")) {
                next.sdk_token = std::move(line);
            } else {
                ESP_LOGW(kTag, "operation=sd_config stage=sdk_token result=invalid bytes=%u",
                         static_cast<unsigned>(line.size()));
            }
        }
        const SdRead dev = ReadSmallFile(SD_PATH_MUSE_DEV, text);
        if (dev == SdRead::Ok) {
            std::string api = Line(text, 0);
            std::string noise = Line(text, 1);
            const bool plain = StartsWith(api, "http://") || StartsWith(noise, "ws://");
            bool accepted = IsPrintableAscii(api) && IsPrintableAscii(noise) && api.size() <= kUrlMax &&
                            noise.size() <= kUrlMax && (StartsWith(api, "https://") || StartsWith(api, "http://"));
#if !CONFIG_MUSE_LINK_DEV_INSECURE
            // 发布构建不接受明文地址：设备 token 会在网络上裸奔
            accepted = accepted && !plain;
#endif
            if (accepted) {
                next.dev_api_url = std::move(api);
                next.dev_noise_host = std::move(noise);
            } else {
                ESP_LOGW(kTag, "operation=sd_config stage=dev result=rejected plain=%d", plain);
            }
        }
    }
    next.read_ok = true;
    ESP_LOGI(kTag, "operation=sd_config sdk_token=%d dev_override=%d", !next.sdk_token.empty(),
             !next.dev_api_url.empty());
    std::lock_guard<std::mutex> lock(s_sd_mutex);
    s_sd = std::move(next);
    return true;
} catch (const std::bad_alloc&) {
    ESP_LOGE(kTag, "operation=sd_config result=no_memory");
    return false;
}

MuseSdConfig MuseStoreGetSdConfig() {
    std::lock_guard<std::mutex> lock(s_sd_mutex);
    return s_sd;
}
