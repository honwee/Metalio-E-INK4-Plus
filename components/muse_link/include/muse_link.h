/*
 * muse_link：Muse Gadget 的 Wi-Fi 会话层（对外 C 接口）。
 *
 * 协议参考 muse-gadget-sdk（Apache-2.0）：linux/src/musegadget/link_client.py、
 * service.py、muse_api.py 与 esp32/main/noise_control.cpp。本文件为独立实现。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 用法概要：
 *   1. 宿主实现凭据回调（NVS 读写），填好 muse_link_config_t；
 *   2. 宿主自己创建任务（栈见 MUSE_LINK_TASK_STACK_MIN），在任务里调用
 *      muse_link_run()，它会一直阻塞到 muse_link_stop()；
 *   3. 所有回调（凭据、状态、命令 handler）都在调用 muse_link_run() 的那个任务里执行。
 *
 * 调用 muse_link_run() 前 Wi-Fi 必须已启动（Noise 的临时密钥只在射频开启时才出随机数）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUSE_LINK_TOKEN_MAX 2047        /* 单个 token 的最大字节数（不含结尾 0） */
#define MUSE_LINK_VM_ID_MAX 64
#define MUSE_LINK_GUIDE_MAX 4096        /* device.guide 文本上限（UTF-8 字节） */
#define MUSE_LINK_REGISTER_MAX 8192     /* link.register 报文上限（含结尾 0） */
#define MUSE_LINK_TASK_STACK_MIN 8192   /* 运行 muse_link_run() 的任务栈下限（内部 RAM） */

#define MUSE_LINK_DEFAULT_API_URL "https://api.muse.ai"
#define MUSE_LINK_DEFAULT_NOISE_HOST "hatch.metaaivm.com"

typedef enum {
    MUSE_LINK_OK = 0,
    MUSE_LINK_ERR_INVALID_CONFIG,     /* 配置缺字段或不合规则（见日志） */
    MUSE_LINK_ERR_REGISTER_TOO_LARGE, /* link.register 超过 MUSE_LINK_REGISTER_MAX */
    MUSE_LINK_ERR_BUSY,               /* 已在运行，或已有一个请求在途 */
    MUSE_LINK_ERR_NO_MEM,
    MUSE_LINK_ERR_NOT_CONNECTED,      /* 当前没有已注册的会话 */
    MUSE_LINK_ERR_TIMEOUT,
    MUSE_LINK_ERR_TOO_LARGE,          /* 响应放不进调用方给的缓冲 */
    MUSE_LINK_ERR_FAILED,
    MUSE_LINK_ERR_CLOSED,             /* 流式请求被调用方关闭（muse_link_stream_close） */
} muse_link_err_t;

typedef enum {
    MUSE_LINK_STATE_STOPPED = 0,   /* 未运行 */
    MUSE_LINK_STATE_UNPAIRED,      /* 没有凭据，等待配对 */
    MUSE_LINK_STATE_CONNECTING,    /* 正在刷新 token / 查询 VM / 握手 / 注册 */
    MUSE_LINK_STATE_REGISTERED,    /* 已注册，Muse 可以调用命令 */
    MUSE_LINK_STATE_WAITING,       /* 连接失败或断开，退避等待重连 */
    MUSE_LINK_STATE_AUTH_FAILED,   /* 配对已失效（刷新 token 得到 401），凭据已清除 */
    MUSE_LINK_STATE_REMOVED,       /* 用户在 Muse 里移除了本设备，凭据已清除 */
} muse_link_state_t;

/* ---- 凭据 ---------------------------------------------------------------- */

typedef struct {
    char access_token[MUSE_LINK_TOKEN_MAX + 1];
    char refresh_token[MUSE_LINK_TOKEN_MAX + 1];
    char preferred_vm_id[MUSE_LINK_VM_ID_MAX + 1]; /* 配对时 App 所连的 VM；可为空 */
    int64_t access_token_saved_at;                 /* access token 落盘时的 Unix 秒；0 = 未知 */
} muse_link_tokens_t;

/* 三个回调都只在运行 muse_link_run() 的任务里被调用。 */
typedef struct {
    /* 读出凭据。未配对返回 false。 */
    bool (*load)(muse_link_tokens_t *out, void *ctx);
    /* token 轮换后落盘（refresh token 也会变，必须保存）。失败返回 false。 */
    bool (*save)(const muse_link_tokens_t *tokens, void *ctx);
    /* 配对失效或被移除：清除凭据。 */
    void (*clear)(void *ctx);
    void *ctx;
} muse_link_credential_store_t;

/* ---- 命令 ---------------------------------------------------------------- */

typedef struct muse_link_reply muse_link_reply_t;

/* handler 必须在返回前调用下面两者之一恰好一次；都没调用时 Muse 收到通用错误。
 * payload_json 是一个 JSON 值的文本（通常是对象），NULL 表示空对象。 */
void muse_link_reply_ok(muse_link_reply_t *reply, const char *payload_json);
void muse_link_reply_error(muse_link_reply_t *reply, const char *message);
/* Muse 为这次调用给的超时（毫秒）；没给时为 0。 */
uint32_t muse_link_reply_timeout_ms(const muse_link_reply_t *reply);

/* params_json 是参数对象的 JSON 文本（没有参数时为 "{}"），只在调用期间有效。
 * 组件不会按 required/optional 校验参数，handler 要自己检查。
 * handler 运行期间会话不收发数据，所以只能短暂阻塞（建议 < 1 秒，耗时的事交给别的任务）。 */
typedef void (*muse_link_handler_t)(const char *params_json, muse_link_reply_t *reply, void *ctx);

typedef struct {
    const char *name;          /* 如 "intel.show" */
    const char *description;   /* 给 Muse 读的说明：做什么、返回什么 */
    const char *required_json; /* JSON 对象文本：参数名 -> {"type":..,"description":..}；NULL = {} */
    const char *optional_json; /* 同上 */
    uint32_t timeout_ms;       /* 0 = 用 Muse 的默认值（30 秒） */
    muse_link_handler_t handler;
    void *ctx;
} muse_link_command_t;

/* ---- 配置 ---------------------------------------------------------------- */

typedef void (*muse_link_state_cb_t)(muse_link_state_t state, void *ctx);

typedef struct {
    const char *api_url;          /* NULL = MUSE_LINK_DEFAULT_API_URL */
    const char *noise_host;       /* NULL = MUSE_LINK_DEFAULT_NOISE_HOST；可写成 host 或 host:port */
    const char *node_id;          /* 配对时确定的设备 ID，如 "gadget-1a2b3c" */
    const char *display_name;
    const char *model_id;         /* [a-z0-9-]{1,64}，如 "metalio-ink4-plus" */
    const char *model_name;       /* 1~128 个可打印 ASCII，不含 " 和 \ */
    const char *firmware_version;
    const char *guide;            /* device.guide 的 Markdown，≤4096 字节；NULL = 不提供该命令 */
    const char *sdk_token;        /* 可为 NULL */
    muse_link_credential_store_t store;
    const muse_link_command_t *commands;
    size_t command_count;
    muse_link_state_cb_t on_state; /* 可为 NULL；状态变化时在组件任务里调用 */
    void *state_ctx;
} muse_link_config_t;

/* 配置及其指向的所有内存在 muse_link_run() 返回前必须保持有效。 */

/* ---- 运行 ---------------------------------------------------------------- */

/* 阻塞运行：连接、注册、应答调用、断线重连，直到 muse_link_stop()。
 * 配置有问题时立即返回错误；正常停止返回 MUSE_LINK_OK。同一时刻只能有一个在运行。 */
muse_link_err_t muse_link_run(const muse_link_config_t *config);

/* 让 muse_link_run() 尽快返回（最长约 1 秒，除非正卡在 TLS 连接/HTTP 请求里，那要等到其超时）。
 * 任意任务可调。 */
void muse_link_stop(void);

/* 凭据刚被改写（配对完成、换了账号）时调用：放弃当前会话和退避等待，立即重读凭据并重连。
 * 任意任务可调。 */
void muse_link_kick(void);

/* ---- 状态查询（任意任务可调） ---------------------------------------------- */

typedef struct {
    muse_link_state_t state;
    uint32_t registered_for_s; /* 本次会话已注册多久；未注册为 0 */
    uint32_t retry_in_s;       /* WAITING/UNPAIRED 时距下次尝试的秒数 */
    uint32_t sessions;         /* 累计注册成功的会话数 */
    uint32_t invokes;          /* 累计收到的命令调用数 */
    char vm_name[48];          /* 当前（或上次）所连 VM 的名字，可能为空 */
} muse_link_status_t;

muse_link_state_t muse_link_get_state(void);
void muse_link_get_status(muse_link_status_t *out);
/* 状态的英文短名（日志用），如 "registered"。 */
const char *muse_link_state_name(muse_link_state_t state);

/* ---- 断线记录（诊断用，任意任务可调） ---------------------------------------- */

typedef enum {
    MUSE_LINK_DISC_NONE = 0,
    MUSE_LINK_DISC_CONNECT_FAILED,    /* TCP/TLS 连不上 */
    MUSE_LINK_DISC_UPGRADE_REFUSED,   /* WebSocket 升级被拒（http_status） */
    MUSE_LINK_DISC_HANDSHAKE_FAILED,  /* Noise 握手失败或超时 */
    MUSE_LINK_DISC_PEER_EOF,          /* 对端关了 TCP/TLS，没有发关闭帧 */
    MUSE_LINK_DISC_READ_ERROR,        /* 读出错（io_error / sys_errno） */
    MUSE_LINK_DISC_WRITE_ERROR,       /* 写出错（io_error / sys_errno） */
    MUSE_LINK_DISC_CLOSE_FRAME,       /* 收到对端的 WebSocket 关闭帧（close_code / close_reason） */
    MUSE_LINK_DISC_WS_ERROR,          /* WebSocket 协议错误，或入站消息超过接收缓冲 */
    MUSE_LINK_DISC_NOISE_ERROR,       /* 入站帧解密/解析失败，或 Noise 会话失效 */
    MUSE_LINK_DISC_CONTROL_ENDED,     /* 控制流被 VM 拒绝、Reset 或结束 */
    MUSE_LINK_DISC_RX_IDLE,           /* 太久没收到任何数据 */
    MUSE_LINK_DISC_REGISTER_REJECTED, /* link.register 被拒 */
    MUSE_LINK_DISC_UNPAIRED,          /* Muse 移除了本设备 */
    MUSE_LINK_DISC_KICKED,            /* muse_link_kick() */
    MUSE_LINK_DISC_STOPPED,           /* muse_link_stop() */
    MUSE_LINK_DISC_LOCAL_ERROR,       /* 本地内存不足、加密失败等 */
} muse_link_disc_reason_t;

#define MUSE_LINK_DISCONNECT_LOG 8 /* 保留最近几次 */

typedef struct {
    uint32_t at_s;             /* 发生时刻：开机后的秒数（单调时钟） */
    int64_t unix_time;         /* 墙上时间（秒）；没对过时为 0 */
    uint8_t reason;            /* muse_link_disc_reason_t */
    uint16_t close_code;       /* CLOSE_FRAME：对端给的关闭码（没给为 1005）；其余为 0 */
    int16_t http_status;       /* UPGRADE_REFUSED：升级响应的 HTTP 状态 */
    int32_t io_error;          /* 读/写失败时底层的返回值（esp-tls/mbedTLS 错误码，如 -0x50）；0 = 无 */
    int32_t sys_errno;         /* 读/写失败时 socket 的 errno（如 104 = ECONNRESET）；0 = 无 */
    uint32_t registered_ms;    /* 注册成功后多久断开；没注册上为 0 */
    uint32_t sending_bytes;    /* 断开时正在发的消息大小（请求 body 或控制消息）；0 = 没在发 */
    uint32_t last_req_bytes;   /* 断开前最近一个已发出的设备请求的 body 字节数 */
    uint32_t last_req_ago_ms;  /* 那个请求发出后多久断开 */
    uint32_t max_tx_frame;     /* 本次连接发出的最大 WebSocket 帧负载（字节） */
    uint16_t repeats;          /* 连续以同一原因（同码）结束的次数，≥ 1 */
    char last_path[24];        /* 最近一个设备请求的路径（不含查询串，截断） */
    char close_reason[40];     /* 关闭帧里的原因文本（可打印 ASCII，截断）；没有为空 */
} muse_link_disconnect_t;

/* 取最近的断线记录（新 → 旧），返回条数。连续同原因的只占一条（repeats 计数）。 */
size_t muse_link_get_disconnects(muse_link_disconnect_t *out, size_t cap);
/* 断线原因的英文短名，如 "peer_eof"。 */
const char *muse_link_disc_reason_name(uint8_t reason);

/* ---- 设备主动请求 ---------------------------------------------------------- */

typedef struct {
    const char *method;       /* "GET" / "POST" … */
    const char *path;         /* 如 "/chat/stream" */
    const char *content_type; /* 有 body 且为 NULL 时用 application/json */
    const void *body;         /* 可为 NULL */
    size_t body_len;
    bool gadget_api;          /* true = 发往 VM 的 Gadget API（/api/gadget/…），false = daemon */
    uint32_t timeout_ms;      /* 0 = 60 秒；流式请求里只限「等响应头」这一段 */
    const char *accept;       /* 非空时带 Accept 头（如 "application/x-ndjson"）；可为 NULL */
} muse_link_request_t;

/* 在当前会话上发一个 HTTP 请求并等完整响应（同步）。只有 REGISTERED 状态可用，
 * 同一时刻只允许一个请求。响应体写入 resp（不补结尾 0），长度写入 *resp_len。
 * 不能在命令 handler 或其他组件回调里调用（会返回 MUSE_LINK_ERR_FAILED）。 */
muse_link_err_t muse_link_request(const muse_link_request_t *request, int *status_out,
                                  char *resp, size_t resp_cap, size_t *resp_len);

/* ---- 流式请求：响应体按块回调（/chat/subscribe 的 NDJSON、TTS 的 MP3 …） ------------------
 *
 * 与 muse_link_request() 互不占用：可以一边开着订阅一边发普通请求。最多同时
 * MUSE_LINK_MAX_STREAMS 条。三个回调都在会话任务里执行，必须很快返回（拷走数据再交给
 * 别的任务处理），不能在里面调用 muse_link_request()；可以调用 muse_link_stream_close()。
 * 每条打开成功的流，on_end 恰好调用一次，之后不再有任何回调；handlers.ctx 要保持有效到那时。 */

#define MUSE_LINK_MAX_STREAMS 2

typedef uint32_t muse_link_stream_t; /* 0 = 无效 */

typedef struct {
    /* 收到响应头。可为 NULL。 */
    void (*on_head)(muse_link_stream_t stream, int status, void *ctx);
    /* 一块响应体，只在调用期间有效。可为 NULL。 */
    void (*on_data)(muse_link_stream_t stream, const void *data, size_t len, void *ctx);
    /* 流结束：OK = 服务端正常结束了响应体；CLOSED = 调用方关闭；NOT_CONNECTED = 会话断了；
     * TIMEOUT = 超时没等到响应头；FAILED = 被服务端 Reset、请求发不出去或帧顺序不对。不能为 NULL。 */
    void (*on_end)(muse_link_stream_t stream, muse_link_err_t result, void *ctx);
    void *ctx;
} muse_link_stream_handlers_t;

/* 打开一个流式请求（不阻塞）：request 里的字符串与 body 会被拷走，返回后即可释放。
 * 成功时 *out 为流的编号；只有 REGISTERED 状态可用。没有空位返回 MUSE_LINK_ERR_BUSY。
 * 任意任务可调（包括流回调里）。 */
muse_link_err_t muse_link_stream_open(const muse_link_request_t *request,
                                      const muse_link_stream_handlers_t *handlers,
                                      muse_link_stream_t *out);

/* 关闭流（不阻塞）：会话随后给它发 Reset，再以 MUSE_LINK_ERR_CLOSED 调用 on_end。
 * 流已结束或编号无效时什么都不做。任意任务可调。 */
void muse_link_stream_close(muse_link_stream_t stream);

#ifdef __cplusplus
}
#endif
