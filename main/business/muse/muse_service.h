#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include "sdkconfig.h"

/**
 * Muse 服务：开机联网后起一个任务跑 muse_link（会话层），注册 ink.brief / ink.push / ink.set_location /
 * ink.status 四条命令。
 *
 * 线程模型：
 *   - 会话任务 muse_link（内部 RAM 栈 12KB）：muse_link_run()、凭据回调（NVS）、状态回调、
 *     命令 handler、读 SD 上的 SDK token / 开发配置，都在这个任务里；
 *   - 其余接口任意任务可调，只读原子量或内存快照，不阻塞。
 */

enum class MuseLinkState : uint8_t {
    NotStarted,   // 服务任务还没起（开机联网之前）
    Unpaired,     // 没有凭据
    Connecting,   // 刷新 token / 查询 VM / 握手 / 注册
    Connected,    // 已注册，Muse 可以推送
    Waiting,      // 连接失败或断开，等待重连
    AuthFailed,   // 配对已失效，凭据已清除
    Removed,      // 用户在 Muse 里移除了本设备，凭据已清除
    ConfigError,  // 配置不被会话层接受（多半是开发配置里的地址不对），等待重新配对或改配置
};

struct MuseServiceStatus {
    MuseLinkState state = MuseLinkState::NotStarted;
    bool dev_override = false;       // 正在用 SD 上 muse_dev.txt 的地址
    bool sdk_token_present = false;  // SD 上有 SDK token
    uint32_t retry_in_s = 0;         // Waiting / Unpaired 时距下次尝试的秒数
    uint32_t registered_for_s = 0;   // 本次会话已注册多久
    uint32_t sessions = 0;           // 累计注册成功的会话数
    uint32_t invokes = 0;            // 累计收到的命令调用数
    uint32_t pushes = 0;             // 本次开机经 ink.push 收到的消息数
    uint32_t stack_free_bytes = 0;   // 会话任务栈的历史最小剩余；0 = 任务未起
    int last_run_error = 0;          // muse_link_run() 最近一次返回的错误码（muse_link_err_t）
    bool server_unavailable = false; // Waiting 且最近一次断开是服务器拒绝升级（HTTP 5xx）：Muse 侧故障
    char vm_name[48] = {};           // 当前（或上次）所连 VM 的标识（会话层给的，通常是 UUID），可能为空
    char muse_name[64] = {};         // Muse 的名字（GET /identity 的 name，缓存在 NVS），可能为空
};

/** @brief 起服务任务并请求加载收件箱；重复调用无副作用。Wi-Fi 启动之后调用。 */
void MuseServiceStart();

/** @brief 凭据或地址变了（配对完成、解除配对、换了开发配置）：停掉当前会话，重读配置后重连。 */
void MuseServiceReload();

MuseServiceStatus MuseServiceGetStatus();

/** @brief 状态的英文短名（日志与调试通道用）。 */
const char* MuseLinkStateName(MuseLinkState state);

/** @brief 解除配对：在存储任务里清凭据并重启会话。投递失败返回 false。可在 UI 任务调用。 */
bool MuseUnpair();

#if CONFIG_MUSE_LINK_DEV_INSECURE
/**
 * @brief 仅开发构建：直接写入一组凭据（连本机假 VM 时代替蓝牙配对），在存储任务里落盘后重启会话。
 *        node_id 用本机默认 ID；地址由 SD 上的 muse_dev.txt 决定。投递失败返回 false。
 */
bool MuseDevInjectCredentials(const char* access_token, const char* refresh_token);
#endif

/**
 * @brief 「保持在线」开关（NVS 命名空间 muse，键 keep_online，默认开）。只读内存里的值，任意任务可调；
 *        开机后由会话任务读出，读出之前返回默认值。
 */
bool MuseKeepOnlineEnabled();

/** @brief 改「保持在线」开关：内存里立即生效，落盘在存储任务里做。可在 UI 任务调用。 */
void MuseSetKeepOnline(bool enabled);

/**
 * @brief 在当前会话上向 Muse 的 VM 发一个 HTTP 请求并等完整响应（同步，最长 timeout_ms）。
 *        请求头 x-request-id、x-app-id（以及有 body 时的 Content-Type）由会话层自动带上。
 *        不能在会话任务（命令 handler、凭据回调）里调用。
 * @param body 可为空；非空时按 application/json 发送
 * @param status_out HTTP 状态码
 * @param resp 响应体缓冲（不补结尾 0），实际长度写入 resp_len
 * @return muse_link_err_t 的数值；0 表示成功
 */
int MuseServiceRequest(const char* method, const char* path, const char* body, uint32_t timeout_ms, int* status_out,
                       char* resp, size_t resp_cap, size_t* resp_len);

/** @brief 界面报告 Muse 页面是否在前台（供 ink.status 与紧急提示判断）。 */
void MuseSetPageForeground(bool foreground);
bool MuseIsPageForeground();

enum class MusePushResult : uint8_t {
    Ok,
    MissingText,   // 没有 text 或为空
    TextTooLong,   // 正文超过 kMuseTextMaxBytes
    BadParams,     // 参数不是合法 JSON 对象，或字段类型不对
    NoMemory,
};

/**
 * @brief 按 ink.push 的参数 JSON 存入一条消息；Muse 的调用与调试通道的本地注入共用这条路径。
 * @param params_json 参数对象的 JSON 文本
 * @param id 非空时写入新消息的 id
 */
MusePushResult MusePushFromJson(const char* params_json, uint32_t* id = nullptr);

struct MuseBriefPushInfo {
    uint32_t id = 0;        // 收件箱里对应记录的 id；记录没存成时为 0
    uint32_t brief_id = 0;  // 简报的 id
    uint32_t sections = 0;
    uint32_t items = 0;
};

/**
 * @brief 按 ink.brief 的参数 JSON 存入一期结构化简报，并在收件箱里记一条；Muse 的调用与调试通道的
 *        本地注入共用这条路径。上限见 muse_brief.h。
 * @param error 失败时写入给 Muse 看的英文原因（哪里超限、怎么改）
 */
bool MuseBriefPushFromJson(const char* params_json, std::string& error, MuseBriefPushInfo* info = nullptr);

/**
 * @brief 「待机显示简报」（NVS 命名空间 muse，键 standby_brief）：-1 = 用户没设过，0 = 关，1 = 开。
 *        没设过时由待机页按「没选待机壁纸就显示」决定，不改用户原来的待机样式。任意任务可调。
 */
int MuseStandbyBriefPref();
void MuseSetStandbyBriefPref(bool enabled);

// 简报方向取值，与 display_orient.h 的方向一致，-1 为自动（按重力方向）。
inline constexpr int kMuseBriefOrientAuto = -1;
inline constexpr int kMuseBriefOrientPortrait = 0;    // 竖屏
inline constexpr int kMuseBriefOrientLandLeft = 1;    // 横屏
inline constexpr int kMuseBriefOrientLandRight = 2;   // 横屏（反向）

/**
 * @brief 待机方向（NVS 键 brief_orient，即旧版的单一「简报方向」，升级后继承旧值）：只影响待机简报，默认自动。
 *        内存值，任意任务可调；改动在存储任务里落盘。
 */
int MuseStandbyOrientPref();
void MuseSetStandbyOrientPref(int orient);

/**
 * @brief 应用内简报方向（NVS 键 app_orient）：只影响 Muse 应用里的简报看板，默认竖屏（旧设置不迁移过来）。
 *        界面提供竖屏 / 自动 / 横屏；取值同上。
 */
int MuseAppBriefOrientPref();
void MuseSetAppBriefOrientPref(int orient);

// 待机轮播（NVS 键 brief_carousel）：待机期间每隔几分钟换到桌面简报的下一页；0 = 关闭。
inline constexpr int kMuseCarouselOptions[] = {0, 2, 5, 10, 15};
inline constexpr int kMuseCarouselDefaultMinutes = 5;

/** @brief 待机轮播间隔（分钟），0 = 关闭。只读内存里的值，任意任务可调。 */
int MuseCarouselMinutes();

/** @brief 改待机轮播间隔：只接受 kMuseCarouselOptions 里的值；内存里立即生效，落盘在存储任务里做。 */
void MuseSetCarouselMinutes(int minutes);

/** @brief 自动方向最近一次在 Muse 页面确认的方向（开机后为竖屏）；待机页在自动模式下用它定版面。 */
int MuseBriefLastOrient();
void MuseSetBriefLastOrient(int orient);

/**
 * @brief Muse 页面在前台、会话在等网而网络没起来时，主动把网络拉起来（限频，网络任务里执行，不阻塞调用方）。
 *        只持有 ForegroundNetwork 需求不够：电源策略只在「它自己停过网」时才恢复网络，
 *        开机拉网失败或蜂窝模组中途掉线时没有任何人重试。UI 任务周期调用即可。
 */
void MuseServiceEnsureNetwork();
