/*
 * muse_pair 的平台无关部分（内部接口）：把宿主回调接到 mg_link_setup 核心的钩子上，
 * 维护状态与事件队列，生成广播数据。不依赖 ESP-IDF / NimBLE，主机自测直接编译它。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本层不加锁：调用方（src/muse_pair_nimble.c）用一把互斥锁串行化所有 mpc_* 调用，
 * 这就是 mg_link_setup INTEGRATION.md 第 2 节要求的「单上下文」。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mg_link_setup.h"
#include "muse_pair.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 平台（BLE 栈）提供给核心的四件事。返回值约定同 mgls_config_t 的同名钩子。 */
typedef struct {
    /* 在 TX 特征上发一条通知：MGLS_OK 已入队，MGLS_AGAIN 暂无缓冲，<0 失败。 */
    int (*notify)(void *ctx, const uint8_t *data, size_t len);
    /* 断开当前连接（之后平台要调用 mpc_disconnected()）。 */
    void (*disconnect)(void *ctx);
    /* 密码学安全随机数，成功返回 0。 */
    int (*random)(void *ctx, uint8_t *out, size_t len);
    /* 一行日志（不含换行）；可为 NULL。永远不带 token 或密钥。 */
    void (*log)(void *ctx, const char *line);
    void *ctx;
} mpc_port_t;

typedef struct {
    uint8_t event;  /* muse_pair_event_t */
    uint8_t reason; /* muse_pair_fail_t */
} mpc_event_t;

#define MPC_EVENT_QUEUE 16

/* mpc_poll() 的请求位（由任意任务置位，在 poll 的上下文里执行）。 */
#define MPC_REQ_CONFIRM   0x01u
#define MPC_REQ_DISMISS   0x02u
#define MPC_REQ_SIM_PRESS 0x04u

#define MPC_ADV_MAX 31
#define MPC_DEFAULT_NETWORK_NAME "Current connection"

typedef struct mpc {
    mgls_t setup;
    mgls_config_t mcfg; /* 核心一直持有它的指针，必须与本结构同寿命 */
    mpc_port_t port;
    muse_pair_host_t host;
    void *ws; /* 借给核心的工作区 */
    size_t ws_size;
    uint8_t addr[6];
    char firmware_version[MGLS_ID_MAX + 1];
    char name[MUSE_PAIR_NAME_MAX + 1];
    char node_id[MGLS_ID_MAX + 1];
    uint8_t adv_mode;
    uint8_t state;     /* muse_pair_state_t */
    uint8_t last_fail; /* muse_pair_fail_t */
    uint16_t mtu;
    bool connected;
    bool set_up;           /* 广播用的缓存：init 时问宿主，配对/解除配对后更新 */
    bool dismissing;       /* 已请求取消确认：区分「取消」与「超时」 */
    bool complete_pending; /* 已落盘，等 auth_ok 发完后报 COMPLETE */
    bool scan_pending;     /* 扫描结果暂时发不出去，下一次 poll 再试 */
    uint32_t scan_token;
    mpc_event_t queue[MPC_EVENT_QUEUE];
    uint8_t q_head, q_len;
} mpc_t;

/* 初始化。addr 是身份地址（高字节在前）；ws 是至少 MGLS_WORKSPACE_SIZE 字节、4 字节对齐的
 * 工作区，在 c 的整个使用期内有效。会调用一次 host.is_set_up()。 */
muse_pair_err_t mpc_init(mpc_t *c, const muse_pair_config_t *config, const uint8_t addr[6],
                         const mpc_port_t *port, void *ws, size_t ws_size);

void mpc_connected(mpc_t *c, uint32_t now_ms);
void mpc_disconnected(mpc_t *c);
void mpc_mtu_changed(mpc_t *c, uint16_t att_mtu);
/* RX 特征收到一次写入（只拷贝，处理在 mpc_poll()）。 */
void mpc_rx(mpc_t *c, const uint8_t *data, size_t len);
/* TX 特征被读：最近的明文状态。返回长度。 */
size_t mpc_read_status(const mpc_t *c, char *out, size_t cap);
/* 驱动核心。requests 是 MPC_REQ_* 的组合。返回 true 表示核心空闲（可以放慢轮询）。 */
bool mpc_poll(mpc_t *c, uint32_t now_ms, uint32_t requests);
/* 立即结束会话并收回工作区（stop 时用）。 */
void mpc_abort(mpc_t *c);

/* 平台在开始广播后调用：未连接时把状态置为 ADVERTISING。 */
void mpc_set_advertising(mpc_t *c);

/* 取出一个待派发的事件；没有则返回 false。 */
bool mpc_next_event(mpc_t *c, mpc_event_t *out);

void mpc_get_status(const mpc_t *c, muse_pair_status_t *out);

/* 广播数据（Flags、完整 128 位服务 UUID、厂商数据 FF FF <标志>）与扫描响应（完整名字）。
 * out 至少 MPC_ADV_MAX 字节，返回长度。 */
size_t mpc_adv_data(const mpc_t *c, uint8_t *out);
size_t mpc_scan_rsp_data(const mpc_t *c, uint8_t *out);

#ifdef __cplusplus
}
#endif
