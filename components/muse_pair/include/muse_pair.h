/*
 * muse_pair：Muse Gadget 蓝牙配对（Muse Link setup v5）的对外 C 接口。
 *
 * 协议核心是原样 vendoring 的 muse-gadget-sdk xplat/mg_link_setup（components/mg_link_setup，
 * Apache-2.0）；本组件是它在 ESP-IDF / NimBLE 上的宿主胶水，为「自己连 Wi-Fi 直连 Muse」的
 * 设备而写：只提供配对服务，不提供 musegadgets（mgcommands）服务。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 独占模式：muse_pair_start() 自己初始化 NimBLE、注册配对服务并开始广播，muse_pair_stop()
 * 断开并释放整个协议栈。调用 start 之前，宿主必须保证没有别的模块在用 NimBLE（翻页器）。
 *
 * 线程约定（重要）：
 *   - muse_pair_start() / muse_pair_poll() / muse_pair_stop() 必须在同一个宿主任务里调用，
 *     该任务不能是 UI 任务，也不能是 NimBLE 主机任务；栈在内部 RAM，建议不小于
 *     MUSE_PAIR_TASK_STACK_MIN（P-256、AES-GCM 与宿主的落盘都在这个栈上跑）。
 *   - 所有宿主回调（muse_pair_host_t 的各项）和事件回调都只在调用 muse_pair_poll() 的
 *     那个任务里触发（muse_pair_stop() 收尾时的最后几个事件在调用 stop 的任务里，即同一个
 *     任务）。NimBLE 主机任务里不会调用任何宿主代码。
 *   - 宿主回调（is_online、commit 等）执行期间组件持有内部锁：回调里不要调用任何
 *     muse_pair_* 函数。事件回调在锁外触发，里面可以调用 muse_pair_confirm() /
 *     muse_pair_dismiss() / muse_pair_get_status()，但不要调用 start / stop / poll。
 *   - muse_pair_confirm() / muse_pair_dismiss() / muse_pair_get_status() /
 *     muse_pair_get_state() 任意任务可调，不阻塞（确认与取消在下一次 poll 生效）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUSE_PAIR_TASK_STACK_MIN 8192 /* 调用 muse_pair_poll() 的任务栈下限（内部 RAM） */
#define MUSE_PAIR_NAME_MAX 29         /* 广播名上限：扫描响应 31 字节减去 2 字节头 */
#define MUSE_PAIR_NODE_ID_MAX 32
#define MUSE_PAIR_TOKEN_MAX 2047      /* 单个 token 的最大字节数，与 MUSE_LINK_TOKEN_MAX 一致 */
#define MUSE_PAIR_KEY_LEN 32          /* token proof key K 的长度 */

typedef enum {
    MUSE_PAIR_OK = 0,
    MUSE_PAIR_ERR_INVALID_CONFIG, /* 配置缺字段（见日志） */
    MUSE_PAIR_ERR_BUSY,           /* 已在运行 */
    MUSE_PAIR_ERR_NO_MEM,
    MUSE_PAIR_ERR_BLE,            /* NimBLE 初始化或 GATT 注册失败（见日志） */
} muse_pair_err_t;

/* 广播里厂商数据的标志位（protocols/README.md，Gadget setup v2 的表）。App 对两类设备的处理
 * 不同，哪一种适合本设备要到真机上确认，所以做成运行期可选。 */
typedef enum {
    MUSE_PAIR_ADV_WIFI_DEVICE = 0, /* 0x00 未配对 / 0x01 已配对：自己连 Wi-Fi 的设备（默认） */
    MUSE_PAIR_ADV_BLE_GADGET,      /* 0x02 未配对 / 0x03 已配对：BLE gadget */
} muse_pair_adv_mode_t;

/* 默认广播名的样式（device_name 为 NULL 时用）。XXXXXX 是身份地址后三字节的大写十六进制，
 * 与 node_id「gadget-xxxxxx」的六位一致。ESP32 参考固件带连字符，Linux 参考实现不带。 */
typedef enum {
    MUSE_PAIR_NAME_HYPHEN = 0, /* MuseGadget-XXXXXX（默认，同 ESP32 参考固件） */
    MUSE_PAIR_NAME_PLAIN,      /* MuseGadgetXXXXXX（同 Linux 参考实现） */
} muse_pair_name_style_t;

/* 身份地址的来源。node_id、device_info 的 mac / device_id、默认广播名都由它派生；
 * 它不改变实际的蓝牙广播地址（始终是芯片的蓝牙公共地址）。一旦配对，node_id 就跟着凭据
 * 落盘，之后换来源不会改已配对的 id，但新配对会得到新 id。 */
typedef enum {
    MUSE_PAIR_ADDR_WIFI_STA = 0, /* Wi-Fi STA MAC（默认，同 ESP32 参考固件的 SDK 板） */
    MUSE_PAIR_ADDR_BT,           /* 蓝牙公共地址 */
    MUSE_PAIR_ADDR_CUSTOM,       /* 用 custom_addr */
} muse_pair_addr_source_t;

/* ---- 凭据 ---------------------------------------------------------------- */

/* commit() 收到的内容。所有指针只在回调期间有效，要保存的必须在回调里拷走。
 * 与 muse_link 的对应关系：
 *   access_token / refresh_token -> muse_link_tokens_t 的同名字段（这里不以 0 结尾，按长度拷）
 *   preferred_vm_id              -> muse_link_tokens_t.preferred_vm_id（NULL = 清掉已存的）
 *   node_id                      -> muse_link_config_t.node_id
 *   api_url_v2                   -> muse_link_config_t.api_url（NULL = 用默认值）
 *   noise_host                   -> muse_link_config_t.noise_host（NULL = 用默认值）
 * 手机发来的 ssid / password 不在这里：组件直接丢弃，不落盘。 */
typedef struct {
    const char *access_token; /* 不以 0 结尾 */
    size_t access_len;        /* 1..1024 */
    const char *refresh_token; /* 不以 0 结尾 */
    size_t refresh_len;        /* 1..MUSE_PAIR_TOKEN_MAX */
    const char *node_id;         /* 这组 token 所属的设备 ID，如 "gadget-1a2b3c"；以 0 结尾 */
    const char *preferred_vm_id; /* 配对时 App 所连的 VM；没有时为 NULL */
    const char *api_url_v2;      /* 只会是 Muse 的地址（核心已校验）；没有时为 NULL */
    const char *api_url;         /* 旧字段，只有老固件用；通常忽略。没有时为 NULL */
    const char *noise_host;      /* 只会是 Muse 的主机名；没有时为 NULL */
    const char *username;        /* 账号名（原样）；没有时为 NULL */
    const uint8_t *token_proof_key; /* K，MUSE_PAIR_KEY_LEN 字节；本设备不提供 mgcommands，可以不存 */
    bool wifi_skipped;           /* true = 手机没有带网络（token-only 配对） */
} muse_pair_creds_t;

/* ---- 宿主回调 -------------------------------------------------------------- */

/* 都在调用 muse_pair_poll() 的任务里执行，执行期间不要调用 muse_pair_* 函数。 */
typedef struct {
    /* 设备当前是否已联网（能访问 Muse）。手机在配对里带了网络时用它代替「加入网络」：
     * 在线 -> 报已连接并继续落盘；不在线 -> 向手机报 wifi_failed（reason=timeout）。必填。 */
    bool (*is_online)(void *ctx);
    /* 当前网络的名字（SSID），写入 out（最多 cap = 32 字节，不必以 0 结尾），返回名字的字节数；
     * 返回 0、超过 cap 或回调为 NULL 时用 "Current connection"。只在已联网、手机请求 Wi-Fi
     * 列表时调用。名字必须是合法 UTF-8，否则核心会把这一项去掉（手机看到空列表）。 */
    size_t (*current_network_name)(char *out, size_t cap, void *ctx);
    /* 原子地用这组凭据替换已存的那组。只有确实落盘成功才返回 0；失败返回非 0，并且原来的
     * 凭据（如果有）必须保持原样。返回 0 之后手机才会收到 auth_ok。必填。 */
    int (*commit)(const muse_pair_creds_t *creds, void *ctx);
    /* 清除已存凭据（手机在已确认的会话里发来 unpair）。成功返回 0。
     * 为 NULL 时 unpair 被拒绝（error_storage）。 */
    int (*erase)(void *ctx);
    /* 设备当前是否持有凭据（已配对）。已配对时再来的配对是「重新配对」，同样要在设备上确认。
     * 凭据读不出来（存储错误）时也要返回 true。必填。 */
    bool (*is_set_up)(void *ctx);
    /* SDK token（mgst_...，最长 96 字节，不必以 0 结尾），长度写入 *len；没有则返回 NULL。
     * 可为 NULL（等同于没有）。token 不要放进仓库。 */
    const char *(*sdk_token)(size_t *len, void *ctx);
    void *ctx;
} muse_pair_host_t;

/* ---- 事件 ---------------------------------------------------------------- */

typedef enum {
    MUSE_PAIR_EV_CONNECTED = 1,   /* 手机已连上 */
    MUSE_PAIR_EV_DISCONNECTED,    /* 手机断开（组件会自动重新广播，直到 stop） */
    MUSE_PAIR_EV_CONFIRM_REQUEST, /* 等待确认：显示「在设备上确认与 Muse 配对」，带确认与取消 */
    MUSE_PAIR_EV_CONFIRMED,       /* 已确认，等手机发来凭据：收起确认界面 */
    MUSE_PAIR_EV_NO_SDK_TOKEN,    /* 固件里没有 SDK token（配对仍会继续，App 会提示） */
    MUSE_PAIR_EV_PROVISIONED,     /* 配对成功：凭据已落盘（commit 返回了 0），auth_ok 正在发出 */
    MUSE_PAIR_EV_COMPLETE,        /* auth_ok 已交给协议栈；再等约 1 秒或等到 DISCONNECTED 就可以 stop */
    MUSE_PAIR_EV_FAILED,          /* 这次尝试失败，原因见 reason；会话可能还在（手机可以重试） */
    MUSE_PAIR_EV_SESSION_ENDED,   /* 配对会话没有成功就结束了（超时、出错、手机重来或断开）：收起确认界面 */
    MUSE_PAIR_EV_UNPAIRED,        /* 手机在已确认的会话里要求解除配对，erase 已成功 */
} muse_pair_event_t;

typedef enum {
    MUSE_PAIR_FAIL_NONE = 0,
    MUSE_PAIR_FAIL_DISMISSED, /* 在设备上取消了确认（muse_pair_dismiss()） */
    MUSE_PAIR_FAIL_TIMEOUT,   /* 确认后手机没有在时限内发来凭据 */
    MUSE_PAIR_FAIL_STORAGE,   /* commit 返回了失败，原凭据保留 */
    MUSE_PAIR_FAIL_OFFLINE,   /* 手机带了网络，但设备当前不在线（is_online 返回 false） */
} muse_pair_fail_t;

/* reason 只在 MUSE_PAIR_EV_FAILED 时有意义。 */
typedef void (*muse_pair_event_cb_t)(muse_pair_event_t event, muse_pair_fail_t reason, void *ctx);

/* ---- 配置 ---------------------------------------------------------------- */

typedef struct {
    muse_pair_addr_source_t addr_source;
    uint8_t custom_addr[6];        /* addr_source 为 CUSTOM 时用；高字节在前（打印顺序） */
    const char *firmware_version;  /* 必填，最长 32 字节；出现在 device_info 与握手摘要里 */
    const char *device_name;       /* 完整广播名，最长 MUSE_PAIR_NAME_MAX；NULL = 按 name_style 派生 */
    muse_pair_name_style_t name_style;
    muse_pair_adv_mode_t adv_mode;
    muse_pair_host_t host;
    muse_pair_event_cb_t on_event; /* 可为 NULL */
    void *event_ctx;
} muse_pair_config_t;

/* ---- 运行 ---------------------------------------------------------------- */

/* 初始化 NimBLE、注册配对服务并开始广播。会阻塞几百毫秒（控制器与主机栈初始化）。
 * 配置里的字符串在返回前已拷贝；回调指针及其 ctx 必须在 muse_pair_stop() 返回前保持有效。
 * 调用前：翻页器等其他 NimBLE 使用者必须已经完全释放协议栈。 */
muse_pair_err_t muse_pair_start(const muse_pair_config_t *config);

/* 驱动配对：处理收到的消息、确认、超时、待发通知，并派发事件。start 成功后周期调用，
 * 返回建议的下次调用间隔（毫秒，20~100）。未运行时返回 100。 */
uint32_t muse_pair_poll(void);

/* 断开手机、停止广播并释放 NimBLE（阻塞，通常几百毫秒，最长约 3 秒）。未运行时返回 OK。
 * 进行中的会话直接放弃；已经落盘的凭据不受影响。
 * 返回 MUSE_PAIR_OK 后宿主才可以恢复翻页器。返回 MUSE_PAIR_ERR_BLE 表示协议栈没能停下来
 * （组件仍处于运行状态，不再广播）：稍后再调一次 stop，期间不要启动翻页器。 */
muse_pair_err_t muse_pair_stop(void);

/* 屏幕上点了「确认」。只在等待确认期间有效（返回 true，下一次 poll 生效）；
 * 其他时候返回 false，什么都不做。重新配对同样由它确认，所以不要把它绑到对话键上。 */
bool muse_pair_confirm(void);

/* 屏幕上点了「取消」/ 返回。只在等待确认期间有效（返回 true）：手机收到超时，连接断开，
 * 已存的凭据保留。 */
bool muse_pair_dismiss(void);

/* ---- 状态查询（任意任务可调，不阻塞） ---------------------------------------- */

typedef enum {
    MUSE_PAIR_STATE_STOPPED = 0,
    MUSE_PAIR_STATE_STARTING,      /* 协议栈已启动，等待与控制器同步 */
    MUSE_PAIR_STATE_ADVERTISING,   /* 广播中，等手机来连 */
    MUSE_PAIR_STATE_CONNECTED,     /* 手机已连上，还没开始配对（或上一次尝试已结束） */
    MUSE_PAIR_STATE_PAIRING,       /* 握手中 */
    MUSE_PAIR_STATE_AWAIT_CONFIRM, /* 等待在设备上确认 */
    MUSE_PAIR_STATE_CONFIRMED,     /* 已确认，等手机发凭据 */
    MUSE_PAIR_STATE_PROVISIONED,   /* 配对成功 */
} muse_pair_state_t;

typedef struct {
    muse_pair_state_t state;
    muse_pair_fail_t last_fail;                /* 最近一次失败原因；新的配对开始时清零 */
    bool set_up;                               /* 广播里用的「已配对」标志（start 时与配对/解除后更新） */
    uint16_t mtu;                              /* 当前连接的 ATT MTU；未连接为 0 */
    char device_name[MUSE_PAIR_NAME_MAX + 1];  /* 实际广播名 */
    char node_id[MUSE_PAIR_NODE_ID_MAX + 1];   /* 新配对会用的设备 ID，如 "gadget-1a2b3c" */
} muse_pair_status_t;

muse_pair_state_t muse_pair_get_state(void);
void muse_pair_get_status(muse_pair_status_t *out);

/* ---- 台架构建（Kconfig MUSE_PAIR_BENCH，默认关） ------------------------------ */

/* 模拟一次确认（等同屏幕上点确认），供串口调试通道做无人值守测试。等待确认期间返回 true，
 * 下一次 poll 生效。只有打开 CONFIG_MUSE_PAIR_BENCH 才有定义（否则链接失败）；
 * 发布固件必须保持关闭。 */
bool muse_pair_simulated_press(void);

#ifdef __cplusplus
}
#endif
