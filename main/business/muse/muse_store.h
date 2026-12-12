#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

/**
 * Muse 凭据与配置存储。
 *
 * 凭据（两个 token、node_id、preferred_vm_id、api_url、noise_host、落盘时间）打包成一个
 * NVS blob（命名空间 muse，键 cred）。NVS 对单个 blob 的改写是「先写完新版本、再写索引、
 * 最后擦旧版本」，掉电后要么是完整的新值、要么是完整的旧值，所以两个 token 不会出现
 * 一新一旧；分成多个键则做不到这一点（nvs_commit 不提供跨键事务）。
 *
 * 线程规则：凡标注「NVS」的函数只能在内部 RAM 栈的任务里调用（Muse 会话任务、配对任务、
 * TaskDomain::Storage），不能在 UI 任务或 PSRAM 栈任务里调用；标注「SD」的函数不能在 UI
 * 任务里调用。其余函数只读内存快照，任意任务可调。token 不写日志。
 */

struct MuseCredentials {
    std::string access_token;
    std::string refresh_token;
    std::string node_id;          // 配对时确定的设备 ID，如 gadget-1a2b3c
    std::string preferred_vm_id;  // 可为空
    std::string api_url;          // 空 = 用 muse_link 的默认地址
    std::string noise_host;       // 空 = 用 muse_link 的默认主机
    int64_t access_token_saved_at = 0;  // Unix 秒；0 = 未知
};

/** @brief NVS：读出凭据到内存快照（只在第一次真正读 Flash）；未配对或读失败时 out 为空并返回 false。 */
bool MuseStoreLoad(MuseCredentials& out);

/** @brief NVS：原子替换整组凭据（配对成功时用）；失败时已存的凭据保持原样。 */
bool MuseStoreSave(const MuseCredentials& credentials);

/**
 * @brief NVS：token 轮换后落盘，其余字段沿用已存的值。
 * @param generation 调用方读凭据时记下的代次；期间凭据被配对或解除配对改写过则拒绝，
 *                   避免旧会话的轮换结果覆盖新配对。
 */
bool MuseStoreUpdateTokens(const char* access_token, const char* refresh_token, int64_t saved_at,
                           uint32_t generation);

/**
 * @brief NVS：清除凭据（解除配对、配对失效）。
 * @param generation 非 0 时只在代次仍相同时才清除（旧会话的失效通知不能清掉刚完成的新配对）。
 */
bool MuseStoreClear(uint32_t generation = 0);

/** @brief 凭据代次：每次保存或清除后递增。 */
uint32_t MuseStoreGeneration();

struct MuseStoreInfo {
    bool loaded = false;        // 已经读过 NVS
    bool paired = false;        // 持有凭据
    bool read_failed = false;   // NVS 读失败（存储错误），此时按「已配对」对待配对协议
    char node_id[40] = {};      // 已配对时为落盘的 ID，否则为空
    uint32_t nvs_free_entries = 0;  // 最近一次读写后 NVS 的空闲条目数（每条 32 字节）；0 = 未知
    uint32_t blob_bytes = 0;        // 已存凭据 blob 的字节数
};

/** @brief 供界面与调试通道读取的快照，不碰 Flash。 */
MuseStoreInfo MuseStoreGetInfo();

/** @brief 未配对时用的默认设备 ID：gadget- 加 Wi-Fi STA MAC 后三字节，与配对组件的派生规则一致。 */
std::string MuseStoreDefaultNodeId();

struct MuseSdConfig {
    bool read_ok = false;       // 最近一次读 SD 是否成功（卡在、可访问）
    std::string sdk_token;      // muse_sdk_token.txt 的第一行；没有文件则为空
    std::string dev_api_url;    // muse_dev.txt 第一行；没有文件或不被接受则为空
    std::string dev_noise_host; // muse_dev.txt 第二行
};

/** @brief SD：重新读取 SDK token 与开发配置；读卡失败时保留上一次的结果并返回 false。 */
bool MuseStoreRefreshSdConfig();

/** @brief 最近一次从 SD 读到的配置（内存快照）。 */
MuseSdConfig MuseStoreGetSdConfig();
