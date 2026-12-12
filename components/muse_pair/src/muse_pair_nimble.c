/*
 * muse_pair 的 ESP-IDF / NimBLE 部分：协议栈的启停、配对服务的 GATT 表、广播，以及对外接口。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 线程模型（mg_link_setup INTEGRATION.md 第 2 节的「一把互斥锁」方案）：
 *   - NimBLE 主机任务：GAP 事件与 GATT 读写回调。只做很短的事——拿锁，把连接/断开/MTU/
 *     写入交给核心（mpc_rx 只拷贝数据），放锁。不调用任何宿主代码。
 *   - 宿主的轮询任务（muse_pair_poll）：拿锁跑 mpc_poll（解密、P-256、落盘、发通知都在这里），
 *     放锁后派发事件。
 *   - 其他任务（UI）：confirm / dismiss 只置原子请求位，状态查询读快照，都不碰这把锁。
 * 本文件不创建任务：NimBLE 主机任务由 IDF 的 nimble_port_freertos_init() 创建（翻页器也是
 * 这样），轮询任务由宿主自己用 FirmwareCreateTask 创建。
 */
#include "muse_pair.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "sdkconfig.h"
#include "secure_random.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "muse_pair_core.h"

static const char *TAG = "muse_pair";

#define RX_WRITE_MAX 512 /* 一个 ATT 属性值的上限 */

/* 一次配对期间的全部内存：停止时整体清零并释放。 */
typedef struct {
    mpc_t core;
    uint8_t rx[RX_WRITE_MAX]; /* 只在 NimBLE 主机任务里用 */
    uint32_t workspace[(MGLS_WORKSPACE_SIZE + 3) / 4]; /* 借给核心：会话密钥与收发缓冲 */
} pair_ctx_t;

static const ble_uuid128_t kServiceUuid = BLE_UUID128_INIT(MGLS_SERVICE_UUID_LE);
static const ble_uuid128_t kRxUuid = BLE_UUID128_INIT(MGLS_RX_UUID_LE);
static const ble_uuid128_t kTxUuid = BLE_UUID128_INIT(MGLS_TX_UUID_LE);

static SemaphoreHandle_t s_lock; /* 串行化所有 mpc_* 调用；首次 start 时创建，之后不销毁 */
static portMUX_TYPE s_status_mux = portMUX_INITIALIZER_UNLOCKED;
static muse_pair_status_t s_status; /* 给任意任务读的快照，由 s_status_mux 保护 */
static pair_ctx_t *s_ctx;
static muse_pair_event_cb_t s_on_event;
static void *s_event_ctx;
static atomic_bool s_running;  /* start 成功到 stop 完成之间为 true */
static atomic_bool s_stopping; /* stop 进行中：不再重新广播 */
static atomic_bool s_armed;    /* 正在等待确认（confirm / dismiss 有效） */
static atomic_uint s_requests; /* MPC_REQ_*，下一次 poll 执行 */
static atomic_uint_fast16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static atomic_bool s_subscribed; /* 手机已订阅 TX 通知 */
static uint16_t s_tx_handle;
static uint8_t s_own_addr_type;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

/* 持锁调用：把核心状态拷进快照。 */
static void snapshot_locked(void)
{
    muse_pair_status_t st;

    mpc_get_status(&s_ctx->core, &st);
    atomic_store(&s_armed, st.state == MUSE_PAIR_STATE_AWAIT_CONFIRM);
    portENTER_CRITICAL(&s_status_mux);
    s_status = st;
    portEXIT_CRITICAL(&s_status_mux);
}

static void set_stopped_status(void)
{
    atomic_store(&s_armed, false);
    portENTER_CRITICAL(&s_status_mux);
    s_status.state = MUSE_PAIR_STATE_STOPPED;
    s_status.mtu = 0;
    portEXIT_CRITICAL(&s_status_mux);
}

/* 锁外派发事件：回调里可以调用 confirm / dismiss / get_status。 */
static void dispatch_events(void)
{
    for (;;) {
        mpc_event_t ev;

        lock();
        bool got = mpc_next_event(&s_ctx->core, &ev);
        unlock();
        if (!got) {
            return;
        }
        ESP_LOGI(TAG, "event %u reason %u", (unsigned)ev.event, (unsigned)ev.reason);
        if (s_on_event) {
            s_on_event((muse_pair_event_t)ev.event, (muse_pair_fail_t)ev.reason, s_event_ctx);
        }
    }
}

/* ---- 核心需要的平台函数（在轮询任务里、持锁调用） -------------------------------- */

static int port_notify(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    uint16_t conn = (uint16_t)atomic_load(&s_conn);

    if (conn == BLE_HS_CONN_HANDLE_NONE || !atomic_load(&s_subscribed)) {
        return -1;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, (uint16_t)len);
    if (om == NULL) {
        return MGLS_AGAIN; /* 缓冲暂时用完：核心在下一次 poll 重发同一块 */
    }
    int rc = ble_gatts_notify_custom(conn, s_tx_handle, om); /* 无论成败都会释放 om */
    if (rc == 0) {
        return MGLS_OK;
    }
    if (rc == BLE_HS_ENOMEM || rc == BLE_HS_EBUSY) {
        return MGLS_AGAIN;
    }
    ESP_LOGW(TAG, "notify rc=%d", rc);
    return -1;
}

static void port_disconnect(void *ctx)
{
    (void)ctx;
    uint16_t conn = (uint16_t)atomic_load(&s_conn);

    if (conn != BLE_HS_CONN_HANDLE_NONE) {
        int rc = ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            ESP_LOGW(TAG, "terminate rc=%d", rc);
        }
    }
}

static int port_random(void *ctx, uint8_t *out, size_t len)
{
    (void)ctx;
    /* 硬件随机数，只在射频开着时可信；配对期间蓝牙必然开着。 */
    return secure_random(out, len) ? 0 : -1;
}

static void port_log(void *ctx, const char *line)
{
    (void)ctx;
    ESP_LOGI(TAG, "%s", line);
}

/* ---- 广播 ------------------------------------------------------------------ */

static int gap_event(struct ble_gap_event *event, void *arg);

static void start_advertising(void)
{
    uint8_t adv[MPC_ADV_MAX], rsp[MPC_ADV_MAX];
    struct ble_gap_adv_params params;

    if (atomic_load(&s_stopping) || ble_gap_adv_active()) {
        return;
    }
    lock();
    size_t adv_len = mpc_adv_data(&s_ctx->core, adv);
    size_t rsp_len = mpc_scan_rsp_data(&s_ctx->core, rsp);
    unlock();

    int rc = ble_gap_adv_set_data(adv, (int)adv_len);
    if (rc == 0) {
        rc = ble_gap_adv_rsp_set_data(rsp, (int)rsp_len);
    }
    if (rc == 0) {
        memset(&params, 0, sizeof(params));
        params.conn_mode = BLE_GAP_CONN_MODE_UND;
        params.disc_mode = BLE_GAP_DISC_MODE_GEN;
        /* 间隔用 NimBLE 的默认值（30~60 ms）：配对是短时前台操作，要让手机尽快扫到。 */
        rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "advertising start failed rc=%d", rc);
        return;
    }
    lock();
    mpc_set_advertising(&s_ctx->core);
    snapshot_locked();
    unlock();
    ESP_LOGI(TAG, "advertising, flags 0x%02x", adv[adv_len - 1]);
}

/* ---- GAP / GATT 回调（NimBLE 主机任务） ---------------------------------------- */

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status != 0) {
            ESP_LOGI(TAG, "connect failed status=%d", event->connect.status);
            start_advertising();
            break;
        }
        atomic_store(&s_subscribed, false);
        atomic_store(&s_conn, event->connect.conn_handle);
        lock();
        mpc_connected(&s_ctx->core, now_ms());
        snapshot_locked();
        unlock();
        ESP_LOGI(TAG, "connected");
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected reason=%d", event->disconnect.reason);
        atomic_store(&s_conn, BLE_HS_CONN_HANDLE_NONE);
        atomic_store(&s_subscribed, false);
        lock();
        mpc_disconnected(&s_ctx->core);
        snapshot_locked();
        unlock();
        start_advertising();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        start_advertising();
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_tx_handle) {
            atomic_store(&s_subscribed, event->subscribe.cur_notify != 0);
        }
        break;
    case BLE_GAP_EVENT_MTU:
        lock();
        mpc_mtu_changed(&s_ctx->core, event->mtu.value);
        snapshot_locked();
        unlock();
        ESP_LOGI(TAG, "mtu=%d", event->mtu.value);
        break;
    default:
        break;
    }
    return 0;
}

/* RX：手机写入（带或不带应答）。整包交给核心，处理在轮询任务里。 */
static int rx_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    uint16_t len = 0;

    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    }
    if (OS_MBUF_PKTLEN(ctxt->om) > RX_WRITE_MAX ||
        ble_hs_mbuf_to_flat(ctxt->om, s_ctx->rx, RX_WRITE_MAX, &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    lock();
    mpc_rx(&s_ctx->core, s_ctx->rx, len);
    unlock();
    return 0;
}

/* TX：读出最近的明文状态（通知丢了的手机可以读它）。 */
static int tx_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    char status[40];

    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_READ_NOT_PERMITTED;
    }
    lock();
    size_t n = mpc_read_status(&s_ctx->core, status, sizeof(status));
    unlock();
    return os_mbuf_append(ctxt->om, status, (uint16_t)n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

/* 配对服务（INTEGRATION.md 第 4 节）：RX 可写（带/不带应答），TX 可读可通知；都不要求链路加密，
 * 记录本身是端到端加密的。NimBLE 只保存指针，所以必须是静态的。 */
static const struct ble_gatt_chr_def kCharacteristics[] = {
    {
        .uuid = &kRxUuid.u,
        .access_cb = rx_access,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
    },
    {
        .uuid = &kTxUuid.u,
        .access_cb = tx_access,
        .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
        .val_handle = &s_tx_handle,
    },
    {0},
};

static const struct ble_gatt_svc_def kServices[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &kServiceUuid.u,
        .characteristics = kCharacteristics,
    },
    {0},
};

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);

    if (rc == 0) {
        rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "no usable Bluetooth address rc=%d", rc);
        return;
    }
    start_advertising();
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "BLE host reset: %d", reason);
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run(); /* 直到 nimble_port_stop() */
    nimble_port_freertos_deinit();
}

/* ---- 对外接口 ---------------------------------------------------------------- */

static void free_ctx(void)
{
    pair_ctx_t *ctx = s_ctx;

    s_ctx = NULL;
    if (ctx) {
        /* 工作区里可能还有会话密钥与 token：清零后再还给堆。 */
        volatile uint8_t *p = (volatile uint8_t *)ctx;
        for (size_t i = 0; i < sizeof(*ctx); i++) {
            p[i] = 0;
        }
        free(ctx);
    }
}

muse_pair_err_t muse_pair_start(const muse_pair_config_t *config)
{
    static const mpc_port_t port = {
        .notify = port_notify,
        .disconnect = port_disconnect,
        .random = port_random,
        .log = port_log,
    };
    uint8_t addr[6];

    if (config == NULL) {
        return MUSE_PAIR_ERR_INVALID_CONFIG;
    }
    if (atomic_load(&s_running)) {
        return MUSE_PAIR_ERR_BUSY;
    }
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return MUSE_PAIR_ERR_NO_MEM;
        }
    }
    switch (config->addr_source) {
    case MUSE_PAIR_ADDR_WIFI_STA:
        if (esp_read_mac(addr, ESP_MAC_WIFI_STA) != ESP_OK) {
            return MUSE_PAIR_ERR_INVALID_CONFIG;
        }
        break;
    case MUSE_PAIR_ADDR_BT:
        if (esp_read_mac(addr, ESP_MAC_BT) != ESP_OK) {
            return MUSE_PAIR_ERR_INVALID_CONFIG;
        }
        break;
    case MUSE_PAIR_ADDR_CUSTOM:
        memcpy(addr, config->custom_addr, sizeof(addr));
        break;
    default:
        return MUSE_PAIR_ERR_INVALID_CONFIG;
    }

    /* 默认堆：打开 PSRAM 时大块分配落在外部 RAM，不占内部 RAM。 */
    s_ctx = calloc(1, sizeof(*s_ctx));
    if (s_ctx == NULL) {
        return MUSE_PAIR_ERR_NO_MEM;
    }
    muse_pair_err_t err =
        mpc_init(&s_ctx->core, config, addr, &port, s_ctx->workspace, sizeof(s_ctx->workspace));
    if (err != MUSE_PAIR_OK) {
        free_ctx();
        return err;
    }
    s_on_event = config->on_event;
    s_event_ctx = config->event_ctx;
    atomic_store(&s_requests, 0);
    atomic_store(&s_stopping, false);
    atomic_store(&s_subscribed, false);
    atomic_store(&s_conn, BLE_HS_CONN_HANDLE_NONE);
    s_tx_handle = 0;

    esp_err_t rc = nimble_port_init();
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(rc));
        free_ctx();
        return MUSE_PAIR_ERR_BLE;
    }
    /* ble_hs_cfg 是全局的，翻页器每次启动也会整套重设它自己要的值；这里设配对要的：
     * 不绑定、不分发密钥（配对服务不要求链路加密）。 */
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.gatts_register_cb = NULL;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 0;
    ble_hs_cfg.sm_our_key_dist = 0;
    ble_hs_cfg.sm_their_key_dist = 0;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    int grc = ble_gatts_count_cfg(kServices);
    if (grc == 0) {
        grc = ble_gatts_add_svcs(kServices);
    }
    if (grc == 0) {
        grc = ble_svc_gap_device_name_set(s_ctx->core.name);
    }
    if (grc != 0) {
        ESP_LOGE(TAG, "GATT registration failed rc=%d", grc);
        nimble_port_deinit();
        free_ctx();
        return MUSE_PAIR_ERR_BLE;
    }

    lock();
    snapshot_locked();
    unlock();
    atomic_store(&s_running, true);
    nimble_port_freertos_init(host_task); /* 主机任务由 IDF 创建；同步完成后在 on_sync 里开始广播 */
    ESP_LOGI(TAG, "started: name %s, node %s, set up %d", s_ctx->core.name, s_ctx->core.node_id,
             (int)s_ctx->core.set_up);
    return MUSE_PAIR_OK;
}

uint32_t muse_pair_poll(void)
{
    if (!atomic_load(&s_running)) {
        return 100;
    }
    uint32_t requests = atomic_exchange(&s_requests, 0);

    lock();
    bool idle = mpc_poll(&s_ctx->core, now_ms(), requests);
    bool connected = s_ctx->core.connected;
    snapshot_locked();
    unlock();
    dispatch_events();
    return !connected ? 100 : idle ? 50 : 20;
}

muse_pair_err_t muse_pair_stop(void)
{
    if (!atomic_load(&s_running)) {
        return MUSE_PAIR_OK;
    }
    atomic_store(&s_stopping, true);
    if (atomic_load(&s_conn) != BLE_HS_CONN_HANDLE_NONE) {
        port_disconnect(NULL);
        vTaskDelay(pdMS_TO_TICKS(200)); /* 让断开先发出去 */
    }
    int rc = -1;
    for (int attempt = 0; attempt < 3 && rc != 0; attempt++) {
        rc = nimble_port_stop(); /* 主机还没启动完时会失败一次：稍等再试 */
        if (rc != 0) {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
    if (rc != 0) {
        /* 协议栈没停下来：保持运行状态，宿主稍后可以再调 stop；此时不要恢复翻页器。 */
        ESP_LOGE(TAG, "nimble_port_stop failed rc=%d", rc);
        return MUSE_PAIR_ERR_BLE;
    }
    /* 主机任务已退出：之后不会再有 GAP / GATT 回调。 */
    esp_err_t err = nimble_port_deinit();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nimble_port_deinit: %s", esp_err_to_name(err));
    }
    atomic_store(&s_conn, BLE_HS_CONN_HANDLE_NONE);
    atomic_store(&s_subscribed, false);
    lock();
    mpc_disconnected(&s_ctx->core); /* 协议栈停止时不一定送达断开事件 */
    mpc_abort(&s_ctx->core);
    unlock();
    dispatch_events();
    atomic_store(&s_running, false);
    atomic_store(&s_requests, 0);
    set_stopped_status();
    free_ctx();
    ESP_LOGI(TAG, "stopped");
    return err == ESP_OK ? MUSE_PAIR_OK : MUSE_PAIR_ERR_BLE;
}

bool muse_pair_confirm(void)
{
    if (!atomic_load(&s_running) || !atomic_load(&s_armed)) {
        return false;
    }
    atomic_fetch_or(&s_requests, MPC_REQ_CONFIRM);
    return true;
}

bool muse_pair_dismiss(void)
{
    if (!atomic_load(&s_running) || !atomic_load(&s_armed)) {
        return false;
    }
    atomic_fetch_or(&s_requests, MPC_REQ_DISMISS);
    return true;
}

#if CONFIG_MUSE_PAIR_BENCH
bool muse_pair_simulated_press(void)
{
    if (!atomic_load(&s_running) || !atomic_load(&s_armed)) {
        return false;
    }
    atomic_fetch_or(&s_requests, MPC_REQ_SIM_PRESS);
    return true;
}
#endif

muse_pair_state_t muse_pair_get_state(void)
{
    portENTER_CRITICAL(&s_status_mux);
    muse_pair_state_t state = s_status.state;
    portEXIT_CRITICAL(&s_status_mux);
    return state;
}

void muse_pair_get_status(muse_pair_status_t *out)
{
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_status_mux);
    *out = s_status;
    portEXIT_CRITICAL(&s_status_mux);
}
