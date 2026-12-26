#include "drivers/psu_ble.h"
#include "drivers/netlog.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_bt.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include <string.h>

// 任務分工：NimBLE 的回呼（host 任務）只把事情丟進 s_q；s_ccb 只有 ble_task 碰，不用鎖。
// 其他任務（狀態機、網頁）只寫 s_req，讀 s_info，兩個都在 s_mux 下、只有複製，不會卡住。
#define SVC_UUID        0xFFF0
#define CHR_NOTIFY      0xFFF1
#define CHR_WRITE       0xFFF2
#define DSC_CCCD        0x2902
#define RX_MAX          264
#define TASK_MS         20
#define SCAN_MS         6000
#define CONNECT_MS      8000
#define SETUP_MS        8000u    // 連上後這麼久還沒訂閱完成 → 斷線重來
#define RETRY_MS        2000u

static const char *TAG = "psu_ble";

typedef enum { EV_UP, EV_RX } ev_type_t;
typedef struct { uint8_t type; uint32_t gen; uint16_t len; uint8_t data[RX_MAX]; } ev_t;

static QueueHandle_t   s_q;
static portMUX_TYPE    s_mux = portMUX_INITIALIZER_UNLOCKED;
static bool            s_running;

// 連線狀態（host 任務寫、ble_task 讀；都是單一變數）
static volatile bool     s_synced, s_connecting, s_scanning;
static volatile uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static volatile uint32_t s_gen;              // 每次連上 +1：上一次連線遲到的資料不會算進這一次
static uint16_t          s_svc_start, s_svc_end, s_h_notify, s_h_write, s_h_cccd;
static bool              s_write_rsp;        // FFF2 只支援要回應的寫入
static uint8_t           s_own_addr;

// 其他任務的要求
static struct {
    int8_t  power;                          // 0 無、1 開、-1 關
    bool    select, scan, set, end, drop;
    bool    has_addr, control, testing;
    bool    have;                            // v／a 已經交給 ble_task（值沒變就不用再交一次）
    uint8_t addr[7];
    char    pass[CCB_PASS_MAX + 1];
    float   v, a;
} s_req;

static psu_ble_info_t  s_info;
static psu_ble_found_t s_found[PSU_BLE_FOUND_MAX];
static int             s_n_found;
static ccb_t           s_ccb;                // 只有 ble_task

// 連線走到哪一步、錯誤碼：進 /hw.json 的 netlog（機器裝在外殼裡，沒有 USB log 可看）
enum { STEP_CONNECT = 1, STEP_CONNECTED, STEP_MTU, STEP_SERVICE, STEP_CHAR, STEP_DESC, STEP_SUBSCRIBE, STEP_UP,
       STEP_DISCONNECT, STEP_SETUP_TIMEOUT, STEP_DROPPED,
       STEP_SAW_SERVICE, STEP_SAW_CHAR,
       STEP_LOGIN_RX };     // 登入完成前收到的封包：b = 指令碼×1000000＋長度×1000＋狀態 byte（只有 FF 有），不記內容
//     // 這兩個的 b = 列到的 UUID（128 位元的自訂 UUID 是 0）
static void step(int n, int rc)
{
    static int last_fail;                    // 裝置沒開時每 10 秒失敗一次，一樣的只記一筆，不擠掉 WiFi 事件
    if (n == STEP_CONNECTED) {
        if (rc && rc == last_fail) return;
        last_fail = rc;
    }
    netlog_add(NETLOG_BLE, n, rc);
}

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

// ── NimBLE 回呼（host 任務）─────────────────────────────────────────────────────

static int gap_cb(struct ble_gap_event *e, void *arg);

// 16 位元 UUID；也認得用 128 位元寫出來的標準 UUID（0000xxxx-0000-1000-8000-00805F9B34FB）
static uint16_t uuid16(const ble_uuid_t *u)
{
    static const uint8_t base[12] = { 0xFB,0x34,0x9B,0x5F,0x80,0x00,0x00,0x80,0x00,0x10,0x00,0x00 };
    if (u->type == BLE_UUID_TYPE_16) return BLE_UUID16(u)->value;
    if (u->type != BLE_UUID_TYPE_128) return 0;
    const uint8_t *v = BLE_UUID128(u)->value;
    if (memcmp(v, base, sizeof base) != 0 || v[14] || v[15]) return 0;
    return (uint16_t)(v[12] | v[13] << 8);
}

static void setup_failed(uint16_t conn, const char *what, int st, int rc)
{
    step(st, rc ? rc : -1);
    ESP_LOGW(TAG, "%s failed (%d)", what, rc);
    ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
}

static int cccd_cb(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    if (err->status != 0) { setup_failed(conn, "subscribe", STEP_SUBSCRIBE, err->status); return 0; }
    static ev_t ev;                          // 只有 host 任務用
    ev.type = EV_UP; ev.gen = s_gen; ev.len = 0;
    if (xQueueSend(s_q, &ev, 0) != pdTRUE) setup_failed(conn, "queue", STEP_UP, 0);
    return 0;
}

static int dsc_cb(uint16_t conn, const struct ble_gatt_error *err, uint16_t chr, const struct ble_gatt_dsc *d, void *arg)
{
    if (err->status == 0) {
        if (!s_h_cccd && uuid16(&d->uuid.u) == DSC_CCCD) s_h_cccd = d->handle;   // FFF1 之後的第一個
        return 0;
    }
    if (err->status != BLE_HS_EDONE || !s_h_cccd) { setup_failed(conn, "descriptor", STEP_DESC, err->status); return 0; }
    static const uint8_t on[2] = { 1, 0 };
    int rc = ble_gattc_write_flat(conn, s_h_cccd, on, sizeof on, cccd_cb, NULL);
    if (rc) setup_failed(conn, "subscribe", STEP_SUBSCRIBE, rc);
    return 0;
}

static int chr_cb(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *c, void *arg)
{
    if (err->status == 0) {
        uint16_t u = uuid16(&c->uuid.u);
        step(STEP_SAW_CHAR, u);
        if (u == CHR_NOTIFY) s_h_notify = c->val_handle;
        if (u == CHR_WRITE) {
            s_h_write   = c->val_handle;
            s_write_rsp = !(c->properties & BLE_GATT_CHR_PROP_WRITE_NO_RSP);
        }
        return 0;
    }
    if (err->status != BLE_HS_EDONE || !s_h_notify || !s_h_write) { setup_failed(conn, "characteristic", STEP_CHAR, err->status); return 0; }
    int rc = ble_gattc_disc_all_dscs(conn, s_h_notify, s_svc_end, dsc_cb, NULL);
    if (rc) setup_failed(conn, "descriptor", STEP_DESC, rc);
    return 0;
}

static int svc_cb(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_svc *s, void *arg)
{
    if (err->status == 0) {
        uint16_t u = uuid16(&s->uuid.u);
        step(STEP_SAW_SERVICE, u);
        if (u == SVC_UUID) {
            s_svc_start = s->start_handle;
            s_svc_end   = s->end_handle;
        }
        return 0;
    }
    if (err->status != BLE_HS_EDONE || !s_svc_start) { setup_failed(conn, "service", STEP_SERVICE, err->status); return 0; }
    int rc = ble_gattc_disc_all_chrs(conn, s_svc_start, s_svc_end, chr_cb, NULL);
    if (rc) setup_failed(conn, "characteristic", STEP_CHAR, rc);
    return 0;
}

static int mtu_cb(uint16_t conn, const struct ble_gatt_error *err, uint16_t mtu, void *arg)
{
    // 設定頁一則 207 bytes，MTU 太小會被截短（ccb_link 會因為長度不足而不採用）
    if (err->status != 0 || mtu < 210) ESP_LOGW(TAG, "MTU %u (status %d)", mtu, err->status);
    step(STEP_MTU, err->status ? err->status : mtu);
    // 不用「依 UUID 查服務」：控制板對那種查詢回答找不到（2026-12-26 實機）。列出全部再挑
    int rc = ble_gattc_disc_all_svcs(conn, svc_cb, NULL);
    if (rc) setup_failed(conn, "service", STEP_SERVICE, rc);
    return 0;
}

static void on_adv(const struct ble_gap_disc_desc *d)
{
    struct ble_hs_adv_fields f;
    if (ble_hs_adv_parse_fields(&f, d->data, d->length_data) != 0 || !f.name || !f.name_len) return;
    char name[PSU_BLE_NAME_MAX] = {0};
    memcpy(name, f.name, f.name_len < sizeof name - 1 ? f.name_len : sizeof name - 1);
    if (!ccb_name_supported(name)) return;
    for (char *p = name; *p; p++) if ((uint8_t)*p < 0x20 || (uint8_t)*p > 0x7E) *p = '?';   // 會進 JSON
    uint8_t addr[7] = { d->addr.type };
    memcpy(addr + 1, d->addr.val, 6);
    taskENTER_CRITICAL(&s_mux);
    int i = 0;
    while (i < s_n_found && memcmp(s_found[i].addr, addr, 7) != 0) i++;
    if (i < PSU_BLE_FOUND_MAX) {
        memcpy(s_found[i].addr, addr, 7);
        memcpy(s_found[i].name, name, sizeof name);
        s_found[i].rssi = d->rssi;
        if (i == s_n_found) s_n_found++;
    }
    taskEXIT_CRITICAL(&s_mux);
}

static int gap_cb(struct ble_gap_event *e, void *arg)
{
    switch (e->type) {
    case BLE_GAP_EVENT_DISC:          on_adv(&e->disc); return 0;
    case BLE_GAP_EVENT_DISC_COMPLETE: s_scanning = false; return 0;
    case BLE_GAP_EVENT_CONNECT:
        step(STEP_CONNECTED, e->connect.status);
        if (e->connect.status == 0) {
            s_svc_start = s_svc_end = s_h_notify = s_h_write = s_h_cccd = 0;
            s_gen++;
            s_conn = e->connect.conn_handle;
            int rc = ble_gattc_exchange_mtu(e->connect.conn_handle, mtu_cb, NULL);
            if (rc) setup_failed(e->connect.conn_handle, "MTU", STEP_MTU, rc);
        }
        s_connecting = false;
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        step(STEP_DISCONNECT, e->disconnect.reason);
        ESP_LOGI(TAG, "disconnected (0x%x)", e->disconnect.reason);
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        return 0;
    case BLE_GAP_EVENT_NOTIFY_RX: {
        if (e->notify_rx.attr_handle != s_h_notify) return 0;
        static ev_t ev;                      // 只有 host 任務用；放堆疊上太大
        uint16_t n = OS_MBUF_PKTLEN(e->notify_rx.om);
        if (n > RX_MAX) return 0;
        ev.type = EV_RX; ev.gen = s_gen; ev.len = n;
        if (os_mbuf_copydata(e->notify_rx.om, 0, n, ev.data) == 0) xQueueSend(s_q, &ev, 0);   // 滿了就丟：1 秒後還有下一筆
        return 0;
    }
    default: return 0;
    }
}

static void on_sync(void)
{
    if (ble_hs_util_ensure_addr(0) == 0 && ble_hs_id_infer_auto(0, &s_own_addr) == 0) s_synced = true;
    else ESP_LOGE(TAG, "no usable address");
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "host reset (%d)", reason);
    s_synced = s_connecting = s_scanning = false;
    s_conn = BLE_HS_CONN_HANDLE_NONE;
}

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

// ── 主任務 ─────────────────────────────────────────────────────────────────────

static void start_connect(const uint8_t *addr)
{
    ble_addr_t a = { .type = addr[0] };
    memcpy(a.val, addr + 1, 6);
    const struct ble_gap_conn_params p = {
        .scan_itvl = 0x60, .scan_window = 0x30,          // 60／30 ms：留一半時間給 WiFi
        .itvl_min = 24, .itvl_max = 40,                  // 30–50 ms
        .latency = 0, .supervision_timeout = 300,        // 3 s 沒聲音 = 斷線
    };
    s_connecting = true;
    int rc = ble_gap_connect(s_own_addr, &a, CONNECT_MS, &p, gap_cb, NULL);
    if (rc) { s_connecting = false; step(STEP_CONNECT, rc); ESP_LOGW(TAG, "connect: %d", rc); }
}

static void start_scan(void)
{
    const struct ble_gap_disc_params p = { .itvl = 0x60, .window = 0x30, .filter_duplicates = 0, .passive = 0 };   // 名稱多半在掃描回應裡
    taskENTER_CRITICAL(&s_mux);
    s_n_found = 0;
    taskEXIT_CRITICAL(&s_mux);
    s_scanning = true;
    int rc = ble_gap_disc(s_own_addr, SCAN_MS, &p, gap_cb, NULL);
    if (rc) { s_scanning = false; ESP_LOGW(TAG, "scan: %d", rc); }
}

static void publish(bool has_addr, bool control, bool testing, int8_t rssi, uint32_t n_conn)
{
    psu_ble_info_t i = {
        .running = true, .scanning = s_scanning, .err = s_ccb.err,
        .ready = s_ccb.state == CCB_READY && s_ccb.d.live_ok, .target_ok = ccb_target_ok(&s_ccb),
        .control = control, .testing = testing, .rssi = rssi, .n_conn = n_conn, .n_writes = s_ccb.n_writes, .d = s_ccb.d,
    };
    if (!has_addr)                             i.state = PSU_BLE_IDLE;
    else if (s_ccb.state == CCB_AUTH_FAILED)   i.state = PSU_BLE_AUTH_FAILED;
    else if (s_ccb.state == CCB_READY)         i.state = PSU_BLE_READY;
    else if (s_ccb.state != CCB_OFF)           i.state = PSU_BLE_LOGIN;
    else                                       i.state = PSU_BLE_CONNECTING;
    taskENTER_CRITICAL(&s_mux);
    // 任務處理到一半時別人又設了新目標：這一輪的「已確認」不算數
    if (s_req.set || s_req.end || s_req.select) i.target_ok = false;
    s_info = i;
    taskEXIT_CRITICAL(&s_mux);
}

static uint16_t centi(float x) { return !(x > 0.0f) ? 0 : x >= 655.0f ? 65500 : (uint16_t)(x * 100.0f + 0.5f); }

static void ble_task(void *arg)
{
    static ev_t ev;
    static uint8_t addr[7];
    bool     has_addr = false, up = false, scan_req = false;
    uint32_t retry_ms = now_ms(), conn_ms = 0, rssi_ms = 0, n_conn = 0;
    uint16_t seen_conn = BLE_HS_CONN_HANDLE_NONE;
    int8_t   rssi = 0;

    while (1) {
        bool got = xQueueReceive(s_q, &ev, pdMS_TO_TICKS(TASK_MS)) == pdTRUE;
        uint32_t t = now_ms();

        // ── 其他任務的要求 ──
        taskENTER_CRITICAL(&s_mux);
        typeof(s_req) r = s_req;
        s_req.select = s_req.scan = s_req.set = s_req.end = s_req.drop = false;
        s_req.power = 0;
        taskEXIT_CRITICAL(&s_mux);
        if (r.drop && s_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
        if (r.select) {
            has_addr = r.has_addr;
            memcpy(addr, r.addr, 7);
            if (s_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
            if (s_connecting) ble_gap_conn_cancel();
            ccb_init(&s_ccb, r.pass);          // 換裝置：舊的目標不能帶到另一台
            up = false;
            retry_ms = t;
        }
        if (r.end) ccb_clear_target(&s_ccb);
        if (r.set) ccb_set_target(&s_ccb, centi(r.v), centi(r.a));
        if (r.power) ccb_request_power(&s_ccb, r.power > 0);
        memset(r.pass, 0, sizeof r.pass);
        scan_req |= r.scan;

        // ── 連線 ──
        uint16_t conn = s_conn;
        if (conn != seen_conn) {
            seen_conn = conn;
            conn_ms   = t;
            if (up || s_ccb.state != CCB_OFF) ccb_on_disconnect(&s_ccb, CCB_ERR_NONE);
            up       = false;
            rssi     = 0;
            retry_ms = t;
        }
        if (got && conn != BLE_HS_CONN_HANDLE_NONE && ev.gen == s_gen) {
            if (ev.type == EV_UP) { step(STEP_UP, 0); up = true; n_conn++; ccb_on_connect(&s_ccb, t); }
            else if (up) {
                if (s_ccb.state != CCB_READY && !s_ccb.drop && ev.len >= 2)
                    step(STEP_LOGIN_RX, ev.data[0] * 1000000 + ev.len * 1000 + (ev.data[0] == 0xFF ? ev.data[1] : 0));
                ccb_on_notify(&s_ccb, ev.data, ev.len, t);
            }
        }
        if (conn != BLE_HS_CONN_HANDLE_NONE) {
            if (up) {
                uint8_t tx[CCB_TX_MAX];
                size_t n = ccb_tick(&s_ccb, t, tx);
                if (n) {
                    int rc = s_write_rsp ? ble_gattc_write_flat(conn, s_h_write, tx, n, NULL, NULL)
                                         : ble_gattc_write_no_rsp_flat(conn, s_h_write, tx, n);
                    if (rc) ESP_LOGW(TAG, "write: %d", rc);     // 沒送到的由登入逾時／讀回檢查抓
                    memset(tx, 0, sizeof tx);                   // 可能是密碼
                }
                if (t - rssi_ms >= 2000u) { rssi_ms = t; ble_gap_conn_rssi(conn, &rssi); }
            }
            if ((up && s_ccb.drop) || (!up && t - conn_ms >= SETUP_MS)) {
                step(s_ccb.drop ? STEP_DROPPED : STEP_SETUP_TIMEOUT, s_ccb.err);
                if (s_ccb.drop) ESP_LOGW(TAG, "link dropped, error %d", s_ccb.err);
                ccb_on_disconnect(&s_ccb, CCB_ERR_NONE);
                up = false;
                conn_ms = t;                                    // 斷線事件還沒到就再等一輪，不連發
                ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
            }
        } else if (s_synced && !s_scanning) {
            if (!s_connecting && (int32_t)(retry_ms - t) > 0) retry_ms = t;   // 連線嘗試沒成功：從現在算 2 秒
            if (scan_req) {
                if (s_connecting) ble_gap_conn_cancel();
                else { scan_req = false; start_scan(); }
            } else if (has_addr && !s_connecting && s_ccb.state != CCB_AUTH_FAILED && t - retry_ms >= RETRY_MS) {
                retry_ms = t + CONNECT_MS;
                start_connect(addr);
            }
        }
        if (conn != BLE_HS_CONN_HANDLE_NONE && scan_req && !s_scanning) { scan_req = false; start_scan(); }

        publish(has_addr, r.control, r.testing, rssi, n_conn);
    }
}

// ── 對外 ───────────────────────────────────────────────────────────────────────

esp_err_t psu_ble_start(const uint8_t *addr_7, const char *password, bool control)
{
    if (s_running) return ESP_ERR_INVALID_STATE;
    size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    s_q = xQueueCreateWithCaps(8, sizeof(ev_t), MALLOC_CAP_SPIRAM);
    if (!s_q) return ESP_ERR_NO_MEM;
    ccb_init(&s_ccb, "");
    s_req.control = control;
    psu_ble_select(addr_7, password);
    esp_err_t r = nimble_port_init();
    if (r != ESP_OK) { ESP_LOGE(TAG, "nimble_port_init: %s", esp_err_to_name(r)); return r; }
    ble_hs_cfg.sync_cb  = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    // 低優先權：不能擠到急停與狀態機的任務
    if (xTaskCreatePinnedToCore(ble_task, "psu_ble", 4096, NULL, 3, NULL, tskNO_AFFINITY) != pdPASS) return ESP_ERR_NO_MEM;
    nimble_port_freertos_init(host_task);
    s_running = true;
    ESP_LOGI(TAG, "started, internal RAM %u -> %u", (unsigned)before, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}

void psu_ble_release(void)
{
    if (!s_running) esp_bt_mem_release(ESP_BT_MODE_BLE);
}

void psu_ble_reconnect(void)
{
    taskENTER_CRITICAL(&s_mux);
    s_req.drop = true;
    taskEXIT_CRITICAL(&s_mux);
}

void psu_ble_select(const uint8_t *addr_7, const char *password)
{
    taskENTER_CRITICAL(&s_mux);
    s_req.select   = true;
    s_req.set      = false;
    s_req.testing  = s_req.have = false;
    s_req.has_addr = addr_7 != NULL;
    if (addr_7) memcpy(s_req.addr, addr_7, 7);
    memset(s_req.pass, 0, sizeof s_req.pass);
    if (password) strncpy(s_req.pass, password, CCB_PASS_MAX);
    s_req.v = s_req.a = 0;
    taskEXIT_CRITICAL(&s_mux);
}

void psu_ble_set_control(bool on)
{
    taskENTER_CRITICAL(&s_mux);
    s_req.control = on;
    s_req.testing = s_req.set = s_req.have = false;
    s_req.end     = true;                    // 開或關都從「沒有目標」開始：打開的當下不寫，按 START 才寫
    s_req.v = s_req.a = 0;
    taskEXIT_CRITICAL(&s_mux);
}

static void set_target(bool is_v, float x)
{
    taskENTER_CRITICAL(&s_mux);
    if (s_req.testing) {                     // 開始充電了：測試值作廢
        s_req.testing = s_req.have = false;
        s_req.end     = true;
        s_req.v = s_req.a = 0;
    }
    float *p = is_v ? &s_req.v : &s_req.a;
    if (s_req.control && (*p != x || !s_req.have)) {    // 每 10 ms 呼叫一次，值沒變就不動
        *p         = x;
        s_req.set  = s_req.have = true;
        s_info.target_ok = false;            // 狀態機下一拍就不能再看到「已確認」
    }
    taskEXIT_CRITICAL(&s_mux);
}

void psu_ble_set_voltage(float v) { set_target(true, v); }
void psu_ble_set_current(float a) { set_target(false, a); }

void psu_ble_test(float v, float a)
{
    taskENTER_CRITICAL(&s_mux);
    s_req.testing = s_req.set = true;
    s_req.have = false;
    s_req.v = v;
    s_req.a = a;
    taskEXIT_CRITICAL(&s_mux);
}

void psu_ble_power(bool on)
{
    taskENTER_CRITICAL(&s_mux);
    s_req.power = on ? 1 : -1;
    taskEXIT_CRITICAL(&s_mux);
}

void psu_ble_test_end(void)
{
    taskENTER_CRITICAL(&s_mux);
    if (s_req.testing) {
        s_req.testing = s_req.set = s_req.have = false;
        s_req.end = true;
        s_req.v = s_req.a = 0;
    }
    taskEXIT_CRITICAL(&s_mux);
}

void psu_ble_scan(void)
{
    taskENTER_CRITICAL(&s_mux);
    s_req.scan = true;
    s_info.scanning = true;
    taskEXIT_CRITICAL(&s_mux);
}

int psu_ble_found(psu_ble_found_t *out, int max)
{
    taskENTER_CRITICAL(&s_mux);
    int n = s_n_found < max ? s_n_found : max;
    memcpy(out, s_found, (size_t)n * sizeof *out);
    taskEXIT_CRITICAL(&s_mux);
    return n;
}

psu_ble_info_t psu_ble_get(void)
{
    taskENTER_CRITICAL(&s_mux);
    psu_ble_info_t i = s_info;
    taskEXIT_CRITICAL(&s_mux);
    return i;
}
