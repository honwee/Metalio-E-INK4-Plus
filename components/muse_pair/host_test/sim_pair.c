/*
 * muse_pair 主机自测用的「假设备」：muse_pair_core.c + 原样的 mg_link_setup 核心，
 * BLE 栈换成标准输入输出。行协议与 muse-gadget-sdk xplat/mg_link_setup/tests/sim.c 的
 * 子集兼容，所以可以直接用 SDK 的 tests/phone.py（独立实现的手机端）来驱动。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 启动参数：--adv wifi|gadget  --name-style hyphen|plain  --name NAME  --addr 12 位十六进制
 * 命令（每行一条）：
 *   connect T | disconnect | mtu N | rx HEX | poll T
 *   confirm | dismiss | simpress        （置请求位，下一次 poll 执行，与固件一致）
 *   online 0|1 | setup 0|1 | netname HEX|- | commitfail N | erasefail 0|1 | sdk TOKEN | nosdk
 *   again N（接下来 N 次通知返回「暂无缓冲」） | adv | status | quit
 * 输出：N hex 通知；E 事件名 原因；D 核心要求断开（随后模拟器送达断开）；
 *   C|k=v|.. commit 收到的内容（值里的特殊字节写成 %XX；token 只在测试里出现，是合成的）；
 *   A/B/G hex 广播数据、扫描响应、上游 mgls_adv_build() 的结果；S 状态；L 日志；
 *   X 自检失败；每条命令以 OK 结束。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "muse_pair_core.h"

static struct {
    mpc_t core;
    uint32_t ws[(MGLS_WORKSPACE_SIZE + 3) / 4];
    uint32_t requests;
    bool online, set_up, erase_fail, disc_req;
    int commit_fail, again;
    char netname[64];
    size_t netname_len;
    char sdk[128];
    bool sdk_set;
} g;

static void put_escaped(const char *key, const char *val, size_t len)
{
    printf("|%s=", key);
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)val[i];
        if (ch == '%' || ch == '|' || ch < 0x20 || ch >= 0x7f) {
            printf("%%%02X", ch);
        } else {
            putchar(ch);
        }
    }
}

static void put_opt(const char *key, const char *val)
{
    if (val) {
        put_escaped(key, val, strlen(val));
    }
}

/* ---- 宿主回调 -------------------------------------------------------------- */

static bool host_online(void *ctx)
{
    (void)ctx;
    return g.online;
}

static size_t host_netname(char *out, size_t cap, void *ctx)
{
    (void)ctx;
    memcpy(out, g.netname, g.netname_len < cap ? g.netname_len : cap);
    return g.netname_len; /* 超过 cap 时返回真实长度：组件按「没有名字」处理 */
}

static int host_commit(const muse_pair_creds_t *c, void *ctx)
{
    (void)ctx;
    if (g.commit_fail > 0) {
        g.commit_fail--;
        printf("C fail\n");
        return -5;
    }
    printf("C");
    put_escaped("access", c->access_token, c->access_len);
    put_escaped("refresh", c->refresh_token, c->refresh_len);
    put_opt("node", c->node_id);
    put_opt("vm", c->preferred_vm_id);
    put_opt("api_url_v2", c->api_url_v2);
    put_opt("api_url", c->api_url);
    put_opt("noise_host", c->noise_host);
    put_opt("username", c->username);
    printf("|k=");
    for (int i = 0; i < MUSE_PAIR_KEY_LEN; i++) {
        printf("%02x", c->token_proof_key[i]);
    }
    printf("|wifi_skipped=%d\n", (int)c->wifi_skipped);
    g.set_up = true;
    return 0;
}

static int host_erase(void *ctx)
{
    (void)ctx;
    if (g.erase_fail) {
        return -1;
    }
    g.set_up = false;
    return 0;
}

static bool host_set_up(void *ctx)
{
    (void)ctx;
    return g.set_up;
}

static const char *host_sdk(size_t *len, void *ctx)
{
    (void)ctx;
    if (!g.sdk_set) {
        return NULL;
    }
    *len = strlen(g.sdk);
    return g.sdk;
}

/* ---- 平台（BLE 栈的替身） ----------------------------------------------------- */

static int port_notify(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    if (g.again > 0) {
        g.again--;
        return MGLS_AGAIN;
    }
    printf("N ");
    for (size_t i = 0; i < len; i++) {
        printf("%02x", data[i]);
    }
    printf("\n");
    return MGLS_OK;
}

static void port_disconnect(void *ctx)
{
    (void)ctx;
    g.disc_req = true;
}

static int port_random(void *ctx, uint8_t *out, size_t len)
{
    (void)ctx;
    arc4random_buf(out, len);
    return 0;
}

static void port_log(void *ctx, const char *line)
{
    (void)ctx;
    printf("L %s\n", line);
}

/* ---- 命令 ------------------------------------------------------------------ */

static const char *event_name(unsigned ev)
{
    static const char *const names[] = {"?",         "connected",    "disconnected", "confirm_request",
                                        "confirmed", "no_sdk_token", "provisioned",  "complete",
                                        "failed",    "session_ended", "unpaired"};
    return ev < sizeof(names) / sizeof(names[0]) ? names[ev] : "?";
}

static const char *fail_name(unsigned r)
{
    static const char *const names[] = {"none", "dismissed", "timeout", "storage", "offline"};
    return r < sizeof(names) / sizeof(names[0]) ? names[r] : "?";
}

static void drain(void)
{
    mpc_event_t ev;

    if (g.disc_req) { /* 核心要求断开：BLE 栈随后送达断开事件 */
        g.disc_req = false;
        printf("D\n");
        mpc_disconnected(&g.core);
    }
    while (mpc_next_event(&g.core, &ev)) {
        printf("E %s %s\n", event_name(ev.event), fail_name(ev.reason));
    }
}

static size_t unhex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = 0;
    unsigned v;

    while (s[0] && s[1] && n < cap && sscanf(s, "%2x", &v) == 1) {
        out[n++] = (uint8_t)v;
        s += 2;
    }
    return n;
}

static void put_hex(const char *tag, const uint8_t *data, size_t len)
{
    printf("%s ", tag);
    for (size_t i = 0; i < len; i++) {
        printf("%02x", data[i]);
    }
    printf("\n");
}

int main(int argc, char **argv)
{
    static const mpc_port_t port = {port_notify, port_disconnect, port_random, port_log, NULL};
    muse_pair_config_t cfg;
    uint8_t addr[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    char line[8192];
    static uint8_t buf[4096];

    memset(&cfg, 0, sizeof(cfg));
    cfg.firmware_version = "9.9.9-host";
    cfg.host.is_online = host_online;
    cfg.host.current_network_name = host_netname;
    cfg.host.commit = host_commit;
    cfg.host.erase = host_erase;
    cfg.host.is_set_up = host_set_up;
    cfg.host.sdk_token = host_sdk;
    g.online = true;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--adv")) {
            cfg.adv_mode = !strcmp(argv[i + 1], "gadget") ? MUSE_PAIR_ADV_BLE_GADGET : MUSE_PAIR_ADV_WIFI_DEVICE;
        } else if (!strcmp(argv[i], "--name-style")) {
            cfg.name_style = !strcmp(argv[i + 1], "plain") ? MUSE_PAIR_NAME_PLAIN : MUSE_PAIR_NAME_HYPHEN;
        } else if (!strcmp(argv[i], "--name")) {
            cfg.device_name = argv[i + 1];
        } else if (!strcmp(argv[i], "--addr")) {
            unhex(argv[i + 1], addr, sizeof(addr));
        } else if (!strcmp(argv[i], "--setup")) {
            g.set_up = atoi(argv[i + 1]) != 0;
        }
    }
    muse_pair_err_t err = mpc_init(&g.core, &cfg, addr, &port, g.ws, sizeof(g.ws));
    if (err != MUSE_PAIR_OK) {
        printf("X init %d\n", (int)err);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);

    while (fgets(line, sizeof(line), stdin)) {
        char *arg = strchr(line, ' ');
        line[strcspn(line, "\r\n")] = '\0';
        if (arg) {
            *arg++ = '\0';
        } else {
            arg = line + strlen(line);
        }
        if (!strcmp(line, "quit")) {
            break;
        } else if (!strcmp(line, "connect")) {
            mpc_connected(&g.core, (uint32_t)strtoul(arg, NULL, 10));
        } else if (!strcmp(line, "disconnect")) {
            mpc_disconnected(&g.core);
        } else if (!strcmp(line, "mtu")) {
            mpc_mtu_changed(&g.core, (uint16_t)atoi(arg));
        } else if (!strcmp(line, "rx")) {
            size_t n = unhex(arg, buf, sizeof(buf));
            mpc_rx(&g.core, buf, n);
        } else if (!strcmp(line, "poll")) {
            bool idle = mpc_poll(&g.core, (uint32_t)strtoul(arg, NULL, 10), g.requests);
            g.requests = 0;
            printf("I %d\n", (int)idle);
        } else if (!strcmp(line, "confirm")) {
            g.requests |= MPC_REQ_CONFIRM;
        } else if (!strcmp(line, "dismiss")) {
            g.requests |= MPC_REQ_DISMISS;
        } else if (!strcmp(line, "simpress")) {
            g.requests |= MPC_REQ_SIM_PRESS;
        } else if (!strcmp(line, "online")) {
            g.online = atoi(arg) != 0;
        } else if (!strcmp(line, "setup")) {
            g.set_up = atoi(arg) != 0;
        } else if (!strcmp(line, "netname")) {
            g.netname_len = !strcmp(arg, "-") ? 0 : unhex(arg, (uint8_t *)g.netname, sizeof(g.netname));
        } else if (!strcmp(line, "commitfail")) {
            g.commit_fail = atoi(arg);
        } else if (!strcmp(line, "erasefail")) {
            g.erase_fail = atoi(arg) != 0;
        } else if (!strcmp(line, "sdk")) {
            snprintf(g.sdk, sizeof(g.sdk), "%s", arg);
            g.sdk_set = true;
        } else if (!strcmp(line, "nosdk")) {
            g.sdk_set = false;
        } else if (!strcmp(line, "again")) {
            g.again = atoi(arg);
        } else if (!strcmp(line, "adv")) {
            uint8_t adv[MPC_ADV_MAX], ref[MPC_ADV_MAX];
            put_hex("A", adv, mpc_adv_data(&g.core, adv));
            put_hex("B", adv, mpc_scan_rsp_data(&g.core, adv));
            put_hex("G", ref, mgls_adv_build(ref, sizeof(ref), g.core.set_up));
        } else if (!strcmp(line, "status")) {
            muse_pair_status_t st;
            mpc_get_status(&g.core, &st);
            printf("S state=%d fail=%d set_up=%d mtu=%d name=%s node=%s\n", (int)st.state, (int)st.last_fail,
                   (int)st.set_up, (int)st.mtu, st.device_name, st.node_id);
        } else {
            printf("X unknown command %s\n", line);
        }
        drain();
        printf("OK\n");
    }
    return 0;
}
