/*
 * muse_pair 的平台无关部分：宿主回调 <-> mg_link_setup 核心钩子、状态、事件队列、广播数据。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 行为依据：
 *   - 调用契约与钩子：components/mg_link_setup 上游的 INTEGRATION.md 第 2、3、5、10 节；
 *   - 「设备已联网」时的 Wi-Fi 步骤：muse-gadget-sdk linux/src/musegadget/ble_setup.py
 *     （wifi_scan 只回一个代表当前连接的条目；provision_v2 里的网络不去加入，只看是否在线）。
 */
#include "muse_pair_core.h"

#include <stdio.h>
#include <string.h>

/* ---- 事件与日志 ------------------------------------------------------------ */

static void push_event(mpc_t *c, muse_pair_event_t event, muse_pair_fail_t reason)
{
    if (event == MUSE_PAIR_EV_FAILED) {
        c->last_fail = (uint8_t)reason;
    }
    if (c->q_len == MPC_EVENT_QUEUE) { /* 宿主长时间没有 poll：丢最旧的一个 */
        c->q_head = (uint8_t)((c->q_head + 1u) % MPC_EVENT_QUEUE);
        c->q_len--;
    }
    mpc_event_t *slot = &c->queue[(c->q_head + c->q_len) % MPC_EVENT_QUEUE];
    slot->event = (uint8_t)event;
    slot->reason = (uint8_t)reason;
    c->q_len++;
}

bool mpc_next_event(mpc_t *c, mpc_event_t *out)
{
    if (c->q_len == 0) {
        return false;
    }
    *out = c->queue[c->q_head];
    c->q_head = (uint8_t)((c->q_head + 1u) % MPC_EVENT_QUEUE);
    c->q_len--;
    return true;
}

static void log_line(mpc_t *c, const char *line)
{
    if (c->port.log) {
        c->port.log(c->port.ctx, line);
    }
}

/* 会话结束后回到的状态。 */
static uint8_t rest_state(const mpc_t *c)
{
    return (uint8_t)(c->connected ? MUSE_PAIR_STATE_CONNECTED : MUSE_PAIR_STATE_ADVERTISING);
}

/* ---- mg_link_setup 的钩子 ---------------------------------------------------- */

static void *hook_borrow(void *ctx, size_t need)
{
    mpc_t *c = ctx;

    return need <= c->ws_size ? c->ws : NULL;
}

static void hook_release(void *ctx, void *ws)
{
    (void)ctx;
    (void)ws; /* 核心归还前已清零；工作区由平台在 stop 时释放 */
}

static int hook_notify(void *ctx, const uint8_t *data, size_t len)
{
    mpc_t *c = ctx;

    return c->port.notify(c->port.ctx, data, len);
}

static void hook_disconnect(void *ctx)
{
    mpc_t *c = ctx;

    c->port.disconnect(c->port.ctx);
}

static int hook_random(void *ctx, uint8_t *out, size_t len)
{
    mpc_t *c = ctx;

    return c->port.random(c->port.ctx, out, len);
}

static int hook_commit(void *ctx, const mgls_credentials_t *cred)
{
    mpc_t *c = ctx;
    muse_pair_creds_t out;
    char node[MGLS_ID_MAX + 1];
    char line[96];
    int rc;

    if (cred->access_len == 0 || cred->access_len > MUSE_PAIR_TOKEN_MAX || cred->refresh_len == 0 ||
        cred->refresh_len > MUSE_PAIR_TOKEN_MAX) {
        log_line(c, "commit refused: token length out of range");
        return -1;
    }
    /* token 是为这个 id 签发的：必须和凭据一起交给宿主（INTEGRATION.md 第 3 节 bd_addr）。 */
    if (mgls_stored_node_id(&c->mcfg, cred->flags, node) < 0) {
        log_line(c, "commit refused: no node id");
        return -1;
    }
    memset(&out, 0, sizeof(out));
    out.access_token = cred->access_token;
    out.access_len = cred->access_len;
    out.refresh_token = cred->refresh_token;
    out.refresh_len = cred->refresh_len;
    out.node_id = node;
    out.preferred_vm_id = cred->preferred_vm_id;
    out.api_url_v2 = cred->api_url_v2;
    out.api_url = cred->api_url;
    out.noise_host = cred->noise_host;
    out.username = cred->username;
    out.token_proof_key = cred->k;
    out.wifi_skipped = (cred->flags & MGLS_CRED_WIFI_SKIPPED) != 0;
    /* cred->ssid / cred->password 故意不传：手机发来的网络一律丢弃，不落盘。 */
    rc = c->host.commit(&out, c->host.ctx);
    /* 只打长度，永远不打 token 内容。 */
    snprintf(line, sizeof(line), "commit: access %u B, refresh %u B, vm %s, rc %d", (unsigned)cred->access_len,
             (unsigned)cred->refresh_len, cred->preferred_vm_id ? "given" : "none", rc);
    log_line(c, line);
    return rc;
}

static int hook_erase(void *ctx)
{
    mpc_t *c = ctx;

    return c->host.erase(c->host.ctx);
}

static const char *hook_sdk_token(void *ctx, size_t *len)
{
    mpc_t *c = ctx;

    return c->host.sdk_token(len, c->host.ctx);
}

static void hook_event(void *ctx, enum mgls_event ev)
{
    mpc_t *c = ctx;

    switch (ev) {
    case MGLS_EV_SESSION_STARTED:
        c->state = MUSE_PAIR_STATE_PAIRING;
        c->last_fail = MUSE_PAIR_FAIL_NONE;
        c->dismissing = false;
        break;
    case MGLS_EV_CONFIRM_ARMED:
        c->state = MUSE_PAIR_STATE_AWAIT_CONFIRM;
        push_event(c, MUSE_PAIR_EV_CONFIRM_REQUEST, MUSE_PAIR_FAIL_NONE);
        break;
    case MGLS_EV_CONFIRMED:
        c->state = MUSE_PAIR_STATE_CONFIRMED;
        push_event(c, MUSE_PAIR_EV_CONFIRMED, MUSE_PAIR_FAIL_NONE);
        break;
    case MGLS_EV_NO_SDK_TOKEN:
        push_event(c, MUSE_PAIR_EV_NO_SDK_TOKEN, MUSE_PAIR_FAIL_NONE);
        break;
    case MGLS_EV_CONFIRM_TIMEOUT:
        /* 取消确认与各种超时共用这个事件；核心随后结束会话并断开。 */
        push_event(c, MUSE_PAIR_EV_FAILED, c->dismissing ? MUSE_PAIR_FAIL_DISMISSED : MUSE_PAIR_FAIL_TIMEOUT);
        c->dismissing = false;
        c->state = rest_state(c);
        break;
    case MGLS_EV_PROVISIONED:
        c->state = MUSE_PAIR_STATE_PROVISIONED;
        c->set_up = true;
        c->complete_pending = true;
        push_event(c, MUSE_PAIR_EV_PROVISIONED, MUSE_PAIR_FAIL_NONE);
        break;
    case MGLS_EV_STORAGE_FAILED:
        push_event(c, MUSE_PAIR_EV_FAILED, MUSE_PAIR_FAIL_STORAGE);
        break;
    case MGLS_EV_UNPAIRED:
        c->set_up = false;
        push_event(c, MUSE_PAIR_EV_UNPAIRED, MUSE_PAIR_FAIL_NONE);
        break;
    case MGLS_EV_SESSION_ENDED:
        c->dismissing = false;
        c->state = rest_state(c);
        push_event(c, MUSE_PAIR_EV_SESSION_ENDED, MUSE_PAIR_FAIL_NONE);
        break;
    default:
        break;
    }
}

#if MGLS_ENABLE_LOG
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#endif
static void hook_log(void *ctx, const char *fmt, long a, long b)
{
    mpc_t *c = ctx;
    char line[160];

    /* fmt 是核心里的常量格式串，固定带两个 long（mgls_config_t.log）。 */
    snprintf(line, sizeof(line), fmt, a, b);
    log_line(c, line);
}
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#endif

/* 设备当前是否持有凭据：决定这次配对是不是「重新配对」。 */
static bool hook_set_up(void *ctx)
{
    mpc_t *c = ctx;

    return c->host.is_set_up(c->host.ctx);
}

/* 重新配对的确认界面被取消后，同一连接 10 秒内不再弹（INTEGRATION.md 第 5 节）。 */
static bool hook_may_prompt(void *ctx, uint32_t since_ms)
{
    (void)ctx;
    return since_ms >= MGLS_RESETUP_PROMPT_MS;
}

/* 两个发布构建必需的钩子：签名不对在编译期就报错。 */
MGLS_STATIC_HOOKS(hook_set_up, hook_may_prompt);

/* 回答一次 wifi_scan：只有「当前连接」一项，标成开放网络，App 就不会要密码。 */
static int answer_scan(mpc_t *c, uint32_t token)
{
    char name[32];
    size_t n = 0;
    mgls_wifi_ap_t ap;

    if (c->host.current_network_name) {
        n = c->host.current_network_name(name, sizeof(name), c->host.ctx);
    }
    if (n == 0 || n > sizeof(name)) {
        n = sizeof(MPC_DEFAULT_NETWORK_NAME) - 1;
        memcpy(name, MPC_DEFAULT_NETWORK_NAME, n);
    }
    ap.ssid = name;
    ap.ssid_len = (uint8_t)n;
    ap.rssi = -40;
    ap.secure = false;
    return mgls_wifi_scan_result(&c->setup, token, &ap, 1);
}

static int hook_wifi_scan(void *ctx, uint32_t token)
{
    mpc_t *c = ctx;

    c->scan_pending = false;
    if (!c->host.is_online(c->host.ctx)) {
        return -1; /* 不在线：核心回一个空列表 */
    }
    if (answer_scan(c, token) == MGLS_AGAIN) {
        c->scan_pending = true; /* 上一条通知还没发完：下一次 poll 再答 */
        c->scan_token = token;
    }
    return 0;
}

/* 手机在 provision_v2 里带了网络。本设备的 Wi-Fi 由系统自己的配网负责，这里不切换网络：
 * req 里的 ssid / password 直接丢弃，只看设备当前是否在线。 */
static int hook_wifi_join(void *ctx, uint32_t token, const mgls_credentials_t *req)
{
    mpc_t *c = ctx;

    (void)req;
    if (c->host.is_online(c->host.ctx)) {
        mgls_wifi_progress(&c->setup, token, MGLS_WIFI_CONNECTED);
        mgls_wifi_progress(&c->setup, token, MGLS_WIFI_READY); /* 核心随后 commit，再发 auth_ok */
    } else {
        log_line(c, "provision with a network, but the device is offline: wifi_failed (timeout)");
        push_event(c, MUSE_PAIR_EV_FAILED, MUSE_PAIR_FAIL_OFFLINE);
        mgls_wifi_failed(&c->setup, token, MGLS_WIFI_TIMEOUT); /* 会话保留，手机可以重试 */
    }
    return 0;
}

/* ---- 初始化 ---------------------------------------------------------------- */

static void format_name(mpc_t *c, muse_pair_name_style_t style)
{
    snprintf(c->name, sizeof(c->name), style == MUSE_PAIR_NAME_PLAIN ? "MuseGadget%02X%02X%02X" : "MuseGadget-%02X%02X%02X",
             c->addr[3], c->addr[4], c->addr[5]);
}

muse_pair_err_t mpc_init(mpc_t *c, const muse_pair_config_t *config, const uint8_t addr[6], const mpc_port_t *port,
                         void *ws, size_t ws_size)
{
    memset(c, 0, sizeof(*c));
    if (config == NULL || addr == NULL || port == NULL || port->notify == NULL || port->disconnect == NULL ||
        port->random == NULL || ws == NULL || ws_size < MGLS_WORKSPACE_SIZE) {
        return MUSE_PAIR_ERR_INVALID_CONFIG;
    }
    c->port = *port;
    if (config->host.is_online == NULL || config->host.commit == NULL || config->host.is_set_up == NULL) {
        log_line(c, "config: is_online, commit and is_set_up are required");
        return MUSE_PAIR_ERR_INVALID_CONFIG;
    }
    if (config->firmware_version == NULL || config->firmware_version[0] == '\0' ||
        strlen(config->firmware_version) > MGLS_ID_MAX) {
        log_line(c, "config: firmware_version missing or longer than 32 bytes");
        return MUSE_PAIR_ERR_INVALID_CONFIG;
    }
    if (config->device_name != NULL &&
        (config->device_name[0] == '\0' || strlen(config->device_name) > MUSE_PAIR_NAME_MAX)) {
        log_line(c, "config: device_name empty or longer than 29 bytes");
        return MUSE_PAIR_ERR_INVALID_CONFIG;
    }
    if (config->adv_mode != MUSE_PAIR_ADV_WIFI_DEVICE && config->adv_mode != MUSE_PAIR_ADV_BLE_GADGET) {
        log_line(c, "config: unknown adv_mode");
        return MUSE_PAIR_ERR_INVALID_CONFIG;
    }
    c->host = config->host;
    c->ws = ws;
    c->ws_size = ws_size;
    memcpy(c->addr, addr, sizeof(c->addr));
    strcpy(c->firmware_version, config->firmware_version);
    if (config->device_name != NULL) {
        strcpy(c->name, config->device_name);
    } else {
        format_name(c, config->name_style);
    }
    c->adv_mode = (uint8_t)config->adv_mode;
    c->state = MUSE_PAIR_STATE_STARTING;

    mgls_config_t *m = &c->mcfg;
    m->ctx = c;
    m->bd_addr = c->addr; /* node_id（gadget-xxxxxx）、mac、device_id 由核心从它派生 */
    m->firmware_version = c->firmware_version;
    m->mgcommands = 0; /* 不提供 musegadgets 服务：device_info 里不带 mgcommands 字段 */
    m->borrow = hook_borrow;
    m->release = hook_release;
    m->notify = hook_notify;
    m->disconnect = hook_disconnect;
    m->random = hook_random;
    m->commit = hook_commit;
    m->erase = c->host.erase ? hook_erase : NULL;
    m->sdk_token = c->host.sdk_token ? hook_sdk_token : NULL;
    m->event = hook_event;
#if MGLS_ENABLE_LOG
    m->log = hook_log;
#endif
    m->set_up = hook_set_up;
    m->may_prompt = hook_may_prompt;
    m->setup_mode = NULL; /* 有触摸屏确认，不是「只有一个对话键」的设备 */
    m->wifi = MGLS_WIFI_OPTIONAL;
    /* 不真去加入网络，所以手机说它是哪一种都接受；与 ESP32 Wi-Fi 板列出的种类一致。 */
    m->wifi_auth = (uint8_t)(MGLS_WIFI_AUTH_BIT(MGLS_WIFI_AUTH_OPEN) | MGLS_WIFI_AUTH_BIT(MGLS_WIFI_AUTH_OWE) |
                             MGLS_WIFI_AUTH_BIT(MGLS_WIFI_AUTH_PSK) | MGLS_WIFI_AUTH_BIT(MGLS_WIFI_AUTH_SAE));
    m->wifi_ota = 0; /* 配对不带固件升级 */
    m->wifi_join = hook_wifi_join;
    m->wifi_scan = hook_wifi_scan;

    if (mgls_stored_node_id(m, MGLS_CRED_GADGET_NODE, c->node_id) < 0) {
        return MUSE_PAIR_ERR_INVALID_CONFIG;
    }
    if (mgls_init(&c->setup, m) != MGLS_OK) {
        log_line(c, "mgls_init refused the config");
        return MUSE_PAIR_ERR_INVALID_CONFIG;
    }
    c->set_up = c->host.is_set_up(c->host.ctx);
    return MUSE_PAIR_OK;
}

/* ---- 连接与数据 -------------------------------------------------------------- */

void mpc_connected(mpc_t *c, uint32_t now_ms)
{
    c->connected = true;
    c->mtu = 23;
    c->state = MUSE_PAIR_STATE_CONNECTED;
    mgls_connected(&c->setup, now_ms);
    push_event(c, MUSE_PAIR_EV_CONNECTED, MUSE_PAIR_FAIL_NONE);
}

void mpc_disconnected(mpc_t *c)
{
    if (!c->connected) {
        return;
    }
    c->connected = false;
    c->mtu = 0;
    c->scan_pending = false;
    c->complete_pending = false;
    mgls_disconnected(&c->setup); /* 会话未完成时这里会报 SESSION_ENDED */
    c->state = MUSE_PAIR_STATE_ADVERTISING;
    push_event(c, MUSE_PAIR_EV_DISCONNECTED, MUSE_PAIR_FAIL_NONE);
}

void mpc_mtu_changed(mpc_t *c, uint16_t att_mtu)
{
    c->mtu = att_mtu;
    mgls_mtu_changed(&c->setup, att_mtu);
}

void mpc_rx(mpc_t *c, const uint8_t *data, size_t len)
{
    mgls_rx(&c->setup, data, len);
}

size_t mpc_read_status(const mpc_t *c, char *out, size_t cap)
{
    return mgls_read_status(&c->setup, out, cap);
}

bool mpc_poll(mpc_t *c, uint32_t now_ms, uint32_t requests)
{
    if (requests & MPC_REQ_CONFIRM) {
        (void)mgls_confirm_gesture(&c->setup);
    }
#if defined(MGLS_ENABLE_SIMULATED_PRESS)
    if (requests & MPC_REQ_SIM_PRESS) {
        (void)mgls_simulated_press(&c->setup);
    }
#endif
    if ((requests & MPC_REQ_DISMISS) && mgls_dismiss(&c->setup)) {
        c->dismissing = true;
    }
    mgls_poll(&c->setup, now_ms);
    if (c->scan_pending) {
        if (answer_scan(c, c->scan_token) != MGLS_AGAIN) {
            c->scan_pending = false;
        }
    }
    bool idle = mgls_idle(&c->setup);
    if (c->complete_pending && idle) {
        /* 落盘后核心空闲：auth_ok 已交给协议栈（或 120 秒发不出去被放弃、连接已断）。 */
        c->complete_pending = false;
        push_event(c, MUSE_PAIR_EV_COMPLETE, MUSE_PAIR_FAIL_NONE);
    }
    return idle && !c->scan_pending;
}

void mpc_abort(mpc_t *c)
{
    c->scan_pending = false;
    c->complete_pending = false;
    mgls_abort(&c->setup);
}

void mpc_set_advertising(mpc_t *c)
{
    if (!c->connected) {
        c->state = MUSE_PAIR_STATE_ADVERTISING;
    }
}

void mpc_get_status(const mpc_t *c, muse_pair_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->state = (muse_pair_state_t)c->state;
    out->last_fail = (muse_pair_fail_t)c->last_fail;
    out->set_up = c->set_up;
    out->mtu = c->mtu;
    memcpy(out->device_name, c->name, sizeof(c->name));
    memcpy(out->node_id, c->node_id, sizeof(c->node_id));
}

/* ---- 广播 ------------------------------------------------------------------ */

size_t mpc_adv_data(const mpc_t *c, uint8_t *out)
{
    static const uint8_t head[] = {
        0x02, 0x01, 0x06,                   /* Flags：LE General Discoverable，不支持 BR/EDR */
        0x11, 0x07, MGLS_SERVICE_UUID_LE,   /* 完整 128 位服务 UUID 列表：配对服务 */
        0x04, 0xFF, 0xFF, 0xFF,             /* 厂商数据：公司 0xFFFF，后跟一个标志字节 */
    };
    uint8_t flags = (uint8_t)((c->set_up ? MGLS_ADV_FLAG_SET_UP : 0u) |
                              (c->adv_mode == MUSE_PAIR_ADV_BLE_GADGET ? MGLS_ADV_FLAG_GADGET : 0u));

    memcpy(out, head, sizeof(head));
    out[sizeof(head)] = flags;
    return sizeof(head) + 1;
}

size_t mpc_scan_rsp_data(const mpc_t *c, uint8_t *out)
{
    size_t n = strlen(c->name);

    out[0] = (uint8_t)(n + 1);
    out[1] = 0x09; /* Complete Local Name */
    memcpy(&out[2], c->name, n);
    return n + 2;
}
