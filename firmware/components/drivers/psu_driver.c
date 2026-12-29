#include "drivers/psu_driver.h"
#include "drivers/netlog.h"
#include "drivers/psu_ble.h"
#include "hal/hal_uart.h"
#include "platform/platform.h"
#include "psu_link/psu_pair.h"
#include "psu_link/psu_sess.h"
#include "psu_link/psu_crypto_mbedtls.h"
#include "esp_log.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include <string.h>

#define PSU_UART_TIMEOUT_TICKS    300   // 300 × 10ms = 3s   (UART，有線可寬鬆)
#define PSU_ESPNOW_TIMEOUT_TICKS  200   // 200 × 10ms = 2s  (ESP-NOW；MAC-ACK 連敗仍 30ms 快斷)
#define PSU_ESPNOW_FAIL_LIMIT       3   // 連續 MAC-ACK 失敗 N 次 → 立即標記斷線
#define PSU_SET_MIN_TICKS          50   //  50 × 10ms = 500ms：同值 SET 最短發送間隔（UART 與 ESP-NOW 共用）
#define PSU_HELLO_INTERVAL_TICKS  100   // 100 × 10ms = 1s：已連線但還不知道節點能力時，多久問一次
#define PSU_CHN_INTERVAL_TICKS    500   // 5 s：ESP-NOW 握手完成後多久告訴節點一次我們的頻道（$CHN）
#define PSU_NET_INTERVAL_TICKS   3000   // 30 s：多久告訴節點一次我們在哪個網路（$NET）
#define PSU_ESPNOW_RSSI_WARN      -80   // dBm，低於此值印 LOGW
#define PAIR_LINGER_TICKS         300   // 配對結束後再處理 3 s 的訊息：對方可能還在等最後一則確認

static const char *TAG = "psu_driver";

// ── Shared state ──────────────────────────────────────────────────────────────

static psu_status_t    s_status           = { .status_age_ms = UINT32_MAX };
static uint32_t        s_poll_ticks       = 0;
static uint32_t        s_last_valid_ticks = 0;   // 最後一個有效訊框（任何類型）
static uint32_t        s_last_st_ticks    = 0;   // 最後一筆 ST
static bool            s_have_st          = false;
static uint32_t        s_last_hello_ticks = 0;
static uint32_t        s_last_chn_ticks   = 0;
static uint8_t         s_last_chn         = 0;   // 上次送出的頻道；變了就馬上再送
static volatile bool   s_radio_busy       = false; // WiFi 掃描／連線中，頻道還沒定（psu_driver_set_radio_busy）
static psu_transport_t s_transport        = PSU_TRANSPORT_UART;

// s_status 由 task_hal_poll 寫入，由 task_tes_sm / HTTP / display 讀取。
// struct copy 不是原子操作，沒有保護時可能讀到「新電壓 + 舊電流」的組合。
static portMUX_TYPE s_status_mux = portMUX_INITIALIZER_UNLOCKED;

// ── UART state ────────────────────────────────────────────────────────────────

static char s_rx_buf[PSU_LINK_MAX_LINE];
static int  s_rx_len     = 0;
static bool s_rx_discard = false;   // 行太長：丟到下一個 '\n' 為止，不要把後半段當成新的一行

// ── ESP-NOW state ─────────────────────────────────────────────────────────────

typedef struct {
    char    data[PSU_LINK_MAX_AUTH_LINE];
    int     len;
    uint8_t src_mac[6];
} espnow_rx_item_t;

static QueueHandle_t      s_espnow_rx_q = NULL;
static bool               s_has_peer    = false;
static uint8_t            s_peer_mac[6] = {0};
static psu_pair_done_cb_t s_pair_cb     = NULL;

// ── ESP-NOW 配對與連線驗證 ──────────────────────────────────────────────────────
//
// 無線上任何人都能送封包，所以配對的節點送來的每一行都要驗證（psu_sess），
// 沒帶驗證碼的只接受配對與握手訊息。為什麼不用 ESP-NOW 自己的加密：它擋不住
// 偽造 —— 裝置照樣收未加密的單播，回呼也分不出來。見 psu_link/psu_sess.h。
//
// s_sess 會被兩個任務碰：task_hal_poll（收、握手）與 task_tes_sm（送 SET 時加尾碼）。
// 用 mutex 不用 portMUX：HMAC 要幾十 µs，不適合關中斷。送出也在鎖內，
// 否則計數器 5、6 可能以 6、5 的順序送出，5 就被當成重送丟掉。
static SemaphoreHandle_t s_link_lock;
static psu_sess_t        s_sess;
static bool              s_sess_on;        // 有配對金鑰，驗證生效中
static bool              s_needs_repair;   // NVS 裡只有舊版配對的 MAC

// 配對狀態機只在 task_hal_poll 裡跑；其他任務只送要求
static psu_pair_t        s_pair;
static bool              s_pair_on;        // 配對中，或剛結束、還在收尾
static uint32_t          s_pair_state_ticks;
static uint8_t           s_pair_last_state;
static bool              s_legacy_seen;
static volatile bool     s_pair_start_req;
static volatile uint8_t  s_pair_user_req;  // 0 = 無、1 = 確認、2 = 取消
static psu_pair_info_t   s_pair_info;      // 給 OLED／網頁，在 s_status_mux 下讀寫

static uint32_t now_ms(void) { return s_poll_ticks * 10u; }

// ESP-NOW 品質追蹤
static volatile uint8_t  s_send_fail_streak = 0;   // 連續 MAC-ACK 失敗次數（WiFi task 寫）
static volatile int8_t   s_last_rssi        = 0;   // 最後收到的 RSSI（WiFi task 寫）
static bool              s_rssi_warned      = false;

// SET 節流與序號（同 task_tes_sm 呼叫，不跨 task）
static float    s_cached_v       = -1.f;  // 最後實際發出的電壓 setpoint
static float    s_cached_a       = -1.f;  // 最後實際發出的電流 setpoint
static uint32_t s_last_v_tx_tick = 0;     // 發出時的 s_poll_ticks
static uint32_t s_last_a_tx_tick = 0;
static uint16_t s_set_seq        = 0;

static const uint8_t BCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// ── 節點韌體更新的送出端（psu_fw_tx）：只在 psu_driver_poll() 的任務裡動 ─────────────
static psu_fw_tx_t       s_fw;
static volatile bool     s_fw_req, s_fw_cancel;
static const uint8_t    *s_fw_img;
static uint32_t          s_fw_size;
static uint8_t           s_fw_sha[32];
static char              s_fw_name[PSU_VER_STR_MAX + 1], s_fw_ver[PSU_VER_STR_MAX + 1];
static volatile psu_fw_progress_t s_fw_prog;

// ── Link state ────────────────────────────────────────────────────────────────

// 斷線時連節點身分一起清掉：下一個連上的可能是另一個節點（或同一個重開機、換過韌體）
static void link_down(void)
{
    taskENTER_CRITICAL(&s_status_mux);
    s_status.connected  = false;
    s_status.voltage    = 0.f;
    s_status.current    = 0.f;
    s_status.caps_known = false;
    s_status.info_known = false;
    if (psu_fw_tx_running(&s_fw)) {              // 傳到一半斷線：失敗（節點 30 s 沒收到東西自己會放棄）
        psu_msg_t dummy;
        psu_fw_tx_abort(&s_fw, PSU_FW_ABORTED, &dummy);
        ESP_LOGW(TAG, "node update: link lost");
    }
    s_status.pwr_known  = false;
    s_status.approx     = false;
    s_status.pmax_w     = 0;
    s_status.mode       = PSU_MODE_UNKNOWN;
    s_status.flags      = 0;
    taskEXIT_CRITICAL(&s_status_mux);
    s_have_st = false;
}

static void link_alive(void)
{
    if (!s_status.connected) {
        ESP_LOGI(TAG, "PSU connected");
        if (s_transport == PSU_TRANSPORT_ESPNOW) netlog_add(NETLOG_PSU_UP, 0, 0);
    }
    taskENTER_CRITICAL(&s_status_mux);
    s_status.connected = true;
    taskEXIT_CRITICAL(&s_status_mux);
    s_last_valid_ticks = s_poll_ticks;
}

static void add_peer(const uint8_t *mac);

// 一般訊息（HELO、SET）。ESP-NOW 上一律加驗證尾碼；還沒握手完成就不送 ——
// 節點反正會丟掉沒驗證的訊息，送了只是佔頻寬。
static void send_msg(const psu_msg_t *m)
{
    char buf[PSU_LINK_MAX_LINE];
    size_t n = psu_link_encode(m, buf, sizeof buf);
    if (n == 0) return;
    if (s_transport != PSU_TRANSPORT_ESPNOW) {
        hal_uart_psu_write((const uint8_t *)buf, n);
        return;
    }
    if (!s_sess_on || !s_link_lock) return;
    if (xSemaphoreTake(s_link_lock, pdMS_TO_TICKS(5)) != pdTRUE) return;   // SET 會在 500 ms 內重送
    char out[PSU_LINK_MAX_AUTH_LINE];
    size_t w = psu_sess_wrap(&s_sess, buf, n, out, sizeof out);
    if (w > 0) esp_now_send(s_peer_mac, (const uint8_t *)out, w);
    xSemaphoreGive(s_link_lock);
}

// 配對與握手訊息：不帶驗證尾碼（它們本身就是建立驗證的過程）
static void send_plain(const uint8_t *dest, const psu_msg_t *m)
{
    char buf[PSU_LINK_MAX_LINE];
    size_t n = psu_link_encode(m, buf, sizeof buf);
    if (n == 0) return;
    add_peer(dest);
    esp_now_send(dest, (const uint8_t *)buf, n);
}

// ── Incoming messages ─────────────────────────────────────────────────────────

static void on_status(const psu_msg_status_t *st)
{
    // 電壓／電流無效時填 0：狀態機以「psu_voltage > 0」判斷 PSU 是否在回報，
    // 否則改用 ADC 量測。舊協定只在輸出中送 V=、待機送 HB，行為要跟它一致。
    bool v_ok = (st->flags & PSU_ST_V_VALID) != 0;
    bool i_ok = (st->flags & PSU_ST_I_VALID) != 0;
    taskENTER_CRITICAL(&s_status_mux);
    s_status.voltage    = v_ok ? (float)st->v_cv / 100.0f : 0.f;
    s_status.current    = i_ok ? (float)st->i_ca / 100.0f : 0.f;
    s_status.mode       = st->mode;
    s_status.flags      = st->flags;
    s_status.status_seq = st->seq;
    taskEXIT_CRITICAL(&s_status_mux);
    s_last_st_ticks = s_poll_ticks;
    s_have_st       = true;
}

static void on_info(const psu_msg_info_t *inf)
{
    bool first = !s_status.info_known;
    taskENTER_CRITICAL(&s_status_mux);
    s_status.info_known = true;
    s_status.hw_rev     = inf->hw_rev;
    memcpy(s_status.fw_str,   inf->fw,   sizeof s_status.fw_str);
    memcpy(s_status.boot_str, inf->boot, sizeof s_status.boot_str);
    s_status.uid_len    = inf->uid_len;
    memcpy(s_status.uid, inf->uid, sizeof s_status.uid);
    taskEXIT_CRITICAL(&s_status_mux);
    if (first) {
        ESP_LOGI(TAG, "PSU node info: hw=%u fw=%s boot=%s", inf->hw_rev, inf->fw,
                 inf->boot[0] ? inf->boot : "-");
    }
}

static void on_cap(const psu_msg_cap_t *cap)
{
    bool first = !s_status.caps_known;
    taskENTER_CRITICAL(&s_status_mux);
    s_status.caps_known = true;
    s_status.proto_ver  = cap->proto_ver;
    s_status.node_type  = cap->node_type;
    s_status.caps       = cap->caps;
    s_status.v_max_cv   = cap->v_max_cv;
    s_status.i_max_ca   = cap->i_max_ca;
    s_status.fw_ver     = cap->fw_ver;
    taskEXIT_CRITICAL(&s_status_mux);
    if (first) {
        ESP_LOGI(TAG, "PSU node: type=%u caps=0x%04X max=%u.%02uV/%u.%02uA fw=%u proto=%u",
                 cap->node_type, cap->caps,
                 cap->v_max_cv / 100u, cap->v_max_cv % 100u,
                 cap->i_max_ca / 100u, cap->i_max_ca % 100u,
                 cap->fw_ver, cap->proto_ver);
    }
    if (cap->proto_ver != PSU_LINK_PROTO_VER) {
        ESP_LOGW(TAG, "PSU node speaks protocol v%u, we speak v%u",
                 cap->proto_ver, PSU_LINK_PROTO_VER);
    }
}

static void on_power(const psu_msg_power_t *p)
{
    bool changed = !s_status.pwr_known || p->pmax_w != s_status.pmax_w;
    taskENTER_CRITICAL(&s_status_mux);
    s_status.pwr_known  = true;
    s_status.ac_vac_dv  = p->vac_dv;
    s_status.pmax_w     = p->pmax_w;
    s_status.ac_ilim_da = p->ilim_da;
    s_status.ac_src     = p->src;
    taskEXIT_CRITICAL(&s_status_mux);
    if (changed) {
        ESP_LOGI(TAG, "PSU power: AC %u.%uV, max %uW, AC limit %u.%uA (src %u)",
                 p->vac_dv / 10u, p->vac_dv % 10u, p->pmax_w, p->ilim_da / 10u, p->ilim_da % 10u, p->src);
    }
}

// 我們現在所在的網路：連著路由器就是那台基地台（BSSID＋SSID），只開熱點就是自己的熱點。
// 都沒有回 false。ESP-NOW 的頻道跟著它走，節點掃描時就找這個
static bool current_network(psu_msg_network_t *n)
{
    memset(n, 0, sizeof *n);
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        size_t l = strnlen((const char *)ap.ssid, sizeof ap.ssid);
        if (l < 1 || l > PSU_SSID_MAX) return false;
        memcpy(n->bssid, ap.bssid, 6);
        memcpy(n->ssid, ap.ssid, l);
        n->ssid_len = (uint8_t)l;
        return true;
    }
    wifi_mode_t mode;
    wifi_config_t c;
    if (esp_wifi_get_mode(&mode) != ESP_OK || (mode != WIFI_MODE_AP && mode != WIFI_MODE_APSTA) ||
        esp_wifi_get_config(WIFI_IF_AP, &c) != ESP_OK)
        return false;
    size_t l = c.ap.ssid_len ? c.ap.ssid_len : strnlen((const char *)c.ap.ssid, sizeof c.ap.ssid);
    if (l < 1 || l > PSU_SSID_MAX || esp_wifi_get_mac(WIFI_IF_AP, n->bssid) != ESP_OK) return false;
    memcpy(n->ssid, c.ap.ssid, l);
    n->ssid_len = (uint8_t)l;
    return true;
}

void psu_driver_set_radio_busy(bool busy)
{
    if (s_radio_busy && !busy) s_last_chn = 0;   // 頻道定下來了：下一圈馬上送 $CHN
    if (s_radio_busy != busy) netlog_add(NETLOG_RADIO_BUSY, busy, 0);
    s_radio_busy = busy;
}

uint16_t psu_driver_rated_current_01a(void)
{
    taskENTER_CRITICAL(&s_status_mux);
    uint16_t ca = (s_status.connected && s_status.caps_known) ? s_status.i_max_ca : 0;
    taskEXIT_CRITICAL(&s_status_mux);
    return ca / 10u;
}

uint16_t psu_driver_current_cap_01a(const psu_status_t *s, uint16_t fallback_v_01v)
{
    if (!s->connected) return 0;
    uint32_t cap = UINT32_MAX;
    if (s->caps_known && s->i_max_ca) cap = s->i_max_ca / 10u;
    if (s->pwr_known && s->pmax_w) {
        uint32_t v01 = s->voltage >= 10.0f ? (uint32_t)(s->voltage * 10.0f + 0.5f) : fallback_v_01v;
        if (v01 >= 100) {
            uint32_t p = (uint32_t)s->pmax_w * 100u / v01;   // W ÷ V → 0.1 A
            if (p < cap) cap = p;
        }
    }
    if (cap == UINT32_MAX) return 0;
    if (cap < 10) cap = 10;          // 至少 1 A：0 在這裡代表「不限」
    return cap > 65535u ? 65535u : (uint16_t)cap;
}

static void on_ack(const psu_msg_ack_t *ack)
{
    taskENTER_CRITICAL(&s_status_mux);
    s_status.last_ack_seq    = ack->seq;
    s_status.last_ack_result = ack->result;
    taskEXIT_CRITICAL(&s_status_mux);
    if (ack->result != PSU_ACK_OK) {
        ESP_LOGW(TAG, "PSU rejected SET #%u (result %u)", ack->seq, ack->result);
    }
}

static void handle_line(const char *line, size_t len)
{
    psu_msg_t m;
    psu_link_result_t r = psu_link_decode(line, len, &m);

    switch (r) {
    case PSU_LINK_OK:
        break;
    case PSU_LINK_NOT_FRAME:
        return;   // 節點的開機訊息、文字指令回應…不屬於本協定
    case PSU_LINK_BAD_CRC:
        taskENTER_CRITICAL(&s_status_mux);
        s_status.rx_crc_errors++;
        taskEXIT_CRITICAL(&s_status_mux);
        return;
    default:
        taskENTER_CRITICAL(&s_status_mux);
        s_status.rx_bad_frames++;
        taskEXIT_CRITICAL(&s_status_mux);
        ESP_LOGD(TAG, "unusable frame (%d): %.*s", (int)r, (int)len, line);
        return;
    }

    taskENTER_CRITICAL(&s_status_mux);
    s_status.rx_frames++;
    taskEXIT_CRITICAL(&s_status_mux);

    switch (m.type) {
    case PSU_MSG_STATUS: link_alive(); on_status(&m.u.status); break;
    case PSU_MSG_CAP:    link_alive(); on_cap(&m.u.cap);       break;
    case PSU_MSG_ACK:    link_alive(); on_ack(&m.u.ack);       break;
    case PSU_MSG_POWER:  link_alive(); on_power(&m.u.power);   break;
    case PSU_MSG_INFO:   link_alive(); on_info(&m.u.info);     break;
    case PSU_MSG_FW_ACK:
    case PSU_MSG_FW_ABORT: {
        link_alive();
        psu_msg_t out;
        if (psu_fw_tx_on_msg(&s_fw, &m, now_ms(), &out)) send_msg(&out);
        break;
    }
    default:             break;   // HELO / SET 是控制板送出的方向，收到就忽略
    }
}

static void count_reject(void)
{
    taskENTER_CRITICAL(&s_status_mux);
    s_status.auth_rejects++;
    taskEXIT_CRITICAL(&s_status_mux);
}

// ESP-NOW 收到的一行。配對的節點送來、驗證通過的才交給 handle_line()；
// 沒帶驗證碼的只接受配對與握手訊息 —— 其餘的正是冒用 MAC 的偽造。
static void handle_espnow_line(const char *line, size_t len, const uint8_t src[6])
{
    bool from_peer = s_has_peer && memcmp(src, s_peer_mac, 6) == 0;
    size_t inner = 0;
    psu_sess_result_t r = PSU_SESS_PLAIN;

    xSemaphoreTake(s_link_lock, portMAX_DELAY);
    if (s_sess_on && from_peer) r = psu_sess_unwrap(&s_sess, line, len, &inner, now_ms());
    xSemaphoreGive(s_link_lock);

    if (r == PSU_SESS_OK) { handle_line(line, inner); return; }
    if (r != PSU_SESS_PLAIN) { count_reject(); return; }   // 驗不過、重送、還沒握手

    psu_msg_t m;
    if (psu_link_decode(line, len, &m) != PSU_LINK_OK) {
        // 舊版 LianMing 韌體的純文字配對廣播：提示使用者更新 PSU
        if (s_pair_on && len >= 9 && memcmp(line, "PSU_HELLO", 9) == 0) s_legacy_seen = true;
        return;
    }
    switch (m.type) {
    case PSU_MSG_SESS_INIT: case PSU_MSG_SESS_REPLY:
    case PSU_MSG_SESS_FINISH: case PSU_MSG_SESS_REQUEST:
        if (s_sess_on && from_peer) {
            xSemaphoreTake(s_link_lock, portMAX_DELAY);
            psu_sess_rx(&s_sess, &m, now_ms());
            xSemaphoreGive(s_link_lock);
        }
        return;
    case PSU_MSG_PAIR_KEY: case PSU_MSG_PAIR_COMMIT: case PSU_MSG_PAIR_NONCE:
    case PSU_MSG_PAIR_CONFIRM: case PSU_MSG_PAIR_REJECT:
        if (s_pair_on) psu_pair_rx(&s_pair, &m, src, now_ms());
        return;
    default:
        if (from_peer) count_reject();   // 沒有驗證碼的 ST／ACK／CAP：不收
        return;
    }
}

// 一個 ESP-NOW 封包可能帶不只一行
static void handle_datagram(const char *data, int len, const uint8_t src[6])
{
    int start = 0;
    for (int i = 0; i <= len; i++) {
        if (i == len || data[i] == '\n') {
            if (i > start) handle_espnow_line(data + start, (size_t)(i - start), src);
            start = i + 1;
        }
    }
}

// ── ESP-NOW helpers & callbacks ───────────────────────────────────────────────

static void add_peer(const uint8_t *mac)
{
    if (esp_now_is_peer_exist(mac)) return;
    esp_now_peer_info_t peer = {
        .channel = 0,
        .encrypt = false,
        .ifidx   = WIFI_IF_STA,
    };
    memcpy(peer.peer_addr, mac, 6);
    esp_now_add_peer(&peer);
}

// (run in WiFi task context)
static void espnow_send_cb(const esp_now_send_info_t *tx_info, esp_now_send_status_t status)
{
    // 只追蹤送往已配對 PSU 的封包
    if (!s_has_peer || memcmp(tx_info->des_addr, s_peer_mac, 6) != 0) return;
    if (status == ESP_NOW_SEND_SUCCESS) {
        s_send_fail_streak = 0;
    } else {
        if (s_send_fail_streak < 255) s_send_fail_streak++;
    }
}

// (run in WiFi task context)
static void espnow_recv_cb(const esp_now_recv_info_t *recv_info,
                           const uint8_t *data, int data_len)
{
    if (data_len <= 0 || data_len > (int)PSU_LINK_MAX_AUTH_LINE - 1 || !s_espnow_rx_q) return;
    // 記錄 RSSI
    if (recv_info->rx_ctrl) s_last_rssi = (int8_t)recv_info->rx_ctrl->rssi;
    espnow_rx_item_t item;
    memcpy(item.data, data, data_len);
    item.data[data_len] = '\0';
    item.len = data_len;
    memcpy(item.src_mac, recv_info->src_addr, 6);
    xQueueSend(s_espnow_rx_q, &item, 0);
}

// ── 藍牙控制板 ────────────────────────────────────────────────────────────────
//
// 不走 PSU-Link：psu_ble.c 自己管連線與讀值新鮮度，這裡只把結果翻成 psu_status_t。
// control 關著（預設）時只報讀值：狀態機看到的是「沒有可依賴的電源」，跟旋鈕電源一樣，
// 只是電流變成實測。打開後才宣告可以設定，而且一定要連著、設定值確認過才准閉合主繼電器。

static volatile bool s_ble_control;
static volatile uint16_t s_ble_outlet_da = 150, s_ble_outlet110_da;

static void poll_ble(void)
{
    psu_ble_info_t i = psu_ble_get();
    if (i.ready != s_status.connected) {
        ESP_LOGI(TAG, "BLE supply %s", i.ready ? "ready" : "lost");
        netlog_add(i.ready ? NETLOG_PSU_UP : NETLOG_PSU_DOWN, 3, i.err);
    }
    bool ctl = s_ble_control;
    if (!i.ready) {
        if (s_status.connected) link_down();
    }
    taskENTER_CRITICAL(&s_status_mux);
    s_status.connected    = i.ready;
    s_status.monitor_only = !ctl;
    s_status.slow_link    = ctl;
    s_status.approx       = i.ready;
    s_status.not_ready    = ctl && !(i.ready && i.target_ok && !ccb_output_off(i.d.board_state));   // 輸出關著也不能閉合
    s_status.rssi         = i.rssi;
    // 測試中或還沒確認的設定值不算；輸出關著也不算
    s_status.set_v_01v    = ctl && i.ready && i.target_ok && !i.testing && i.d.settings_known && !ccb_output_off(i.d.board_state)
                            ? (uint16_t)((i.d.set_v_cv + 5u) / 10u) : 0;
    if (i.ready) {
        s_status.voltage    = i.d.v > 0.0f ? i.d.v : 0.0f;
        s_status.current    = i.d.a;
        s_status.flags      = PSU_ST_V_VALID | PSU_ST_I_VALID;
        s_status.caps_known = true;
        s_status.node_type  = ctl ? PSU_NODE_RECTIFIER : PSU_NODE_METER;
        s_status.caps       = PSU_CAP_REPORT_V | PSU_CAP_REPORT_I | (ctl ? PSU_CAP_SET_V | PSU_CAP_SET_I : 0);
        s_status.fw_ver     = i.d.fw_x100;
        s_status.v_max_cv   = i.d.v_max_cv;
        // 控制時 = 控制板自己回報的最大電流（0 = 沒說，只看下面的功率）；只看時不知道旋鈕開多少，不限
        s_status.i_max_ca   = ctl ? i.d.i_max_ca : 0;
        // 控制板只回報 AC 電壓，可用功率由我們算；只看時電流是使用者在控制板上設的，不收
        static ccb_ac_t ac;
        bool ac_high = ccb_ac_high(&ac, i.d.in_v, i.d.a, platform_tick_ms());
        uint16_t outlet = ccb_outlet_da(ac_high, s_ble_outlet_da, s_ble_outlet110_da);
        s_status.pwr_known  = ctl;
        s_status.ac_vac_dv  = (uint16_t)(i.d.in_v > 0.0f ? i.d.in_v * 10.0f + 0.5f : 0.0f);
        s_status.ac_ilim_da = outlet;
        s_status.pmax_w     = ccb_power_w(ac_high, outlet, i.d.p_limit_w);
        s_status.ac_src     = PSU_AC_SRC_OUTLET;
    }
    taskEXIT_CRITICAL(&s_status_mux);
    if (i.ready) {
        s_last_st_ticks = s_poll_ticks;
        s_have_st = true;
    }
}

esp_err_t psu_driver_start_ble(const uint8_t *addr_7, const char *password, bool control)
{
    s_ble_control = control;
    s_transport   = PSU_TRANSPORT_BLE;     // 啟動失敗也停在藍牙：control 開著時 not_ready 會擋住充電
    return psu_ble_start(addr_7, password, control);
}

void psu_driver_set_ble_outlet(uint16_t da) { s_ble_outlet_da = da; }
uint16_t psu_ac_odd_dv(const psu_status_t *s)
{
    return s->connected && s->ac_vac_dv && !ccb_ac_normal(s->ac_vac_dv / 10.0f) ? s->ac_vac_dv : 0;
}

void psu_driver_set_ble_outlet110(uint16_t da) { s_ble_outlet110_da = da; }

void psu_driver_set_ble_control(bool on)
{
    s_ble_control = on;
    psu_ble_set_control(on);
}

// ── Transport-specific poll ───────────────────────────────────────────────────

static void poll_uart(void)
{
    uint8_t byte;
    while (hal_uart_psu_read(&byte, 1, 0) == 1) {
        if (byte == '\n') {
            if (!s_rx_discard && s_rx_len > 0) handle_line(s_rx_buf, (size_t)s_rx_len);
            s_rx_len     = 0;
            s_rx_discard = false;
        } else if (s_rx_discard) {
            // 丟棄中
        } else if (s_rx_len < (int)(sizeof(s_rx_buf) - 1)) {
            s_rx_buf[s_rx_len++] = (char)byte;
        } else {
            s_rx_len     = 0;
            s_rx_discard = true;
            taskENTER_CRITICAL(&s_status_mux);
            s_status.rx_bad_frames++;
            taskEXIT_CRITICAL(&s_status_mux);
        }
    }
}

static void pair_start(void)
{
    // PSU 廣播固定在 channel 1。只有在未連上 AP 時才切換 channel ——
    // STA 已連線時 esp_wifi_set_channel() 會被 AP 的 channel 覆寫，
    // 而且強行切換會打斷現有連線（Web UI / MQTT 全斷）。
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        ESP_LOGW(TAG, "pairing while STA connected on ch%u — "
                      "PSU must broadcast on the same channel", (unsigned)ap.primary);
    } else {
        esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE);
        ESP_LOGI(TAG, "switched to ch1 for pairing");
    }

    // ESP-NOW 從 STA 介面送出，節點看到的來源位址就是這個 MAC；
    // 兩邊推導金鑰時都要用對方「看到的」MAC，對不上金鑰確認就會失敗。
    uint8_t mac[6];
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    psu_pair_start(&s_pair, PSU_ROLE_CONTROLLER, mac, psu_crypto_mbedtls(), now_ms());
    s_pair_on     = true;
    s_legacy_seen = false;
    ESP_LOGI(TAG, "ESP-NOW pairing started — waiting for a PSU in pairing mode");
}

static void pair_apply(void)
{
    if (s_has_peer && memcmp(s_peer_mac, s_pair.peer_mac, 6) != 0) esp_now_del_peer(s_peer_mac);
    memcpy(s_peer_mac, s_pair.peer_mac, 6);
    s_has_peer     = true;
    s_needs_repair = false;
    add_peer(s_peer_mac);

    xSemaphoreTake(s_link_lock, portMAX_DELAY);
    psu_sess_init(&s_sess, PSU_ROLE_CONTROLLER, s_pair.ltk, psu_crypto_mbedtls(), now_ms());
    s_sess_on = true;
    xSemaphoreGive(s_link_lock);
    link_down();   // 新的節點從頭來：先握手，再等它的 CAP / ST

    ESP_LOGI(TAG, "PSU paired (code %06lu): %02X:%02X:%02X:%02X:%02X:%02X",
             (unsigned long)s_pair.code, s_peer_mac[0], s_peer_mac[1], s_peer_mac[2],
             s_peer_mac[3], s_peer_mac[4], s_peer_mac[5]);
    if (s_pair_cb) s_pair_cb(s_peer_mac, s_pair.ltk);
}

static const char *pair_fail_name(uint8_t f)
{
    switch (f) {
    case PSU_PAIR_FAIL_TIMEOUT:     return "timeout";
    case PSU_PAIR_FAIL_USER_REJECT: return "cancelled here";
    case PSU_PAIR_FAIL_PEER_REJECT: return "cancelled on the PSU";
    case PSU_PAIR_FAIL_COMMIT:      return "commitment mismatch (possible man-in-the-middle)";
    case PSU_PAIR_FAIL_CONFIRM:     return "key confirmation mismatch (possible man-in-the-middle)";
    case PSU_PAIR_FAIL_CRYPTO:      return "crypto error";
    default:                        return "?";
    }
}

static void pair_step(void)
{
    if (s_pair_start_req) {
        s_pair_start_req = false;
        pair_start();
    }
    uint8_t u = s_pair_user_req;
    if (u) {
        s_pair_user_req = 0;
        if (s_pair_on) psu_pair_user(&s_pair, u == 1, now_ms());
    }
    if (!s_pair_on) return;

    psu_msg_t m;
    bool bcast;
    while (psu_pair_poll(&s_pair, now_ms(), &m, &bcast))
        send_plain(bcast ? BCAST_MAC : s_pair.peer_mac, &m);

    if (s_pair.state != s_pair_last_state) {
        s_pair_last_state  = s_pair.state;
        s_pair_state_ticks = s_poll_ticks;
        if (s_pair.state == PSU_PAIR_CONFIRM)
            ESP_LOGI(TAG, "pairing code %06lu — confirm on both devices", (unsigned long)s_pair.code);
        else if (s_pair.state == PSU_PAIR_DONE)
            pair_apply();
        else if (s_pair.state == PSU_PAIR_FAILED)
            ESP_LOGW(TAG, "pairing failed: %s", pair_fail_name(s_pair.fail));
    }
    if (!psu_pair_busy(&s_pair) && s_poll_ticks - s_pair_state_ticks >= PAIR_LINGER_TICKS) {
        s_pair_on = false;
        memset(s_pair.ltk, 0, sizeof s_pair.ltk);   // 已存進 s_sess 與 NVS
    }
}

static void pair_publish(void)
{
    psu_pair_info_t i = {
        .state       = s_pair.state,
        .fail        = s_pair.fail,
        .code        = s_pair.code,
        .local_ok    = s_pair.local_ok,
        .peer_ok     = s_pair.peer_ok,
        .legacy_seen = s_legacy_seen,
        .age_ms      = (s_poll_ticks - s_pair_state_ticks) * 10u,
    };
    memcpy(i.peer_mac, s_pair.peer_mac, 6);
    taskENTER_CRITICAL(&s_status_mux);
    s_pair_info = i;
    taskEXIT_CRITICAL(&s_status_mux);
}

static void poll_espnow(void)
{
    if (!s_espnow_rx_q) return;

    espnow_rx_item_t item;
    while (xQueueReceive(s_espnow_rx_q, &item, 0) == pdTRUE)
        handle_datagram(item.data, item.len, item.src_mac);

    pair_step();
    pair_publish();

    // 握手訊息（SH1 重送、SH3）。在鎖內送：跟 send_msg() 的計數器順序一致。
    // WiFi 還在掃描／連線時不送：見 psu_driver_set_radio_busy()
    if (s_sess_on && !s_radio_busy) {
        psu_msg_t m;
        xSemaphoreTake(s_link_lock, portMAX_DELAY);
        while (psu_sess_poll(&s_sess, now_ms(), &m)) send_plain(s_peer_mac, &m);
        uint32_t hs = s_sess.n_handshakes;
        xSemaphoreGive(s_link_lock);
        static uint32_t s_hs_logged;
        if (hs != s_hs_logged) { s_hs_logged = hs; netlog_add(NETLOG_SESS_READY, (int32_t)hs, 0); }
    }

    // 連續 MAC-ACK 失敗 → 立即斷線（不等 timeout）
    if (s_has_peer && s_send_fail_streak >= PSU_ESPNOW_FAIL_LIMIT && s_status.connected) {
        link_down();
        netlog_add(NETLOG_PSU_DOWN, 2, s_send_fail_streak);
        ESP_LOGE(TAG, "ESP-NOW: %u consecutive MAC-ACK failures — PSU disconnected",
                 (unsigned)s_send_fail_streak);
    }

    // RSSI 臨界警告（跨越邊界才印，避免 log 洪泛）
    if (s_status.connected && s_last_rssi != 0) {
        if (s_last_rssi < PSU_ESPNOW_RSSI_WARN && !s_rssi_warned) {
            ESP_LOGW(TAG, "ESP-NOW RSSI low: %d dBm", (int)s_last_rssi);
            s_rssi_warned = true;
        } else if (s_last_rssi >= PSU_ESPNOW_RSSI_WARN && s_rssi_warned) {
            ESP_LOGI(TAG, "ESP-NOW RSSI recovered: %d dBm", (int)s_last_rssi);
            s_rssi_warned = false;
        }
    }
}

// ── Public API ────────────────────────────────────────────────────────────────

esp_err_t psu_driver_init(void)
{
    return ESP_OK;   // UART already initialised by hal_uart_psu_init()
}

esp_err_t psu_driver_set_transport(psu_transport_t t, const uint8_t *peer_mac_6,
                                   const uint8_t *ltk_32)
{
    psu_ble_release();                     // 不用藍牙：把它保留的內部記憶體還給系統
    if (t != PSU_TRANSPORT_ESPNOW) {
        s_transport = PSU_TRANSPORT_UART;
        return ESP_OK;
    }
    // pair_cb 若已由外部設定則保留，否則等 start_pairing() 時再設定

    s_link_lock = xSemaphoreCreateMutex();
    s_espnow_rx_q = xQueueCreate(8, sizeof(espnow_rx_item_t));
    if (!s_espnow_rx_q || !s_link_lock) return ESP_ERR_NO_MEM;

    esp_err_t r = esp_now_init();
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "esp_now_init: %s", esp_err_to_name(r));
        vQueueDelete(s_espnow_rx_q);      // 舊版在此洩漏 queue
        s_espnow_rx_q = NULL;
        s_transport   = PSU_TRANSPORT_UART;
        return r;
    }
    esp_now_register_recv_cb(espnow_recv_cb);
    esp_now_register_send_cb(espnow_send_cb);

    // 廣播 peer — 配對時接收 PSU_HELLO 廣播封包
    add_peer(BCAST_MAC);

    if (peer_mac_6 && ltk_32) {
        memcpy(s_peer_mac, peer_mac_6, 6);
        s_has_peer = true;
        add_peer(s_peer_mac);
        psu_sess_init(&s_sess, PSU_ROLE_CONTROLLER, ltk_32, psu_crypto_mbedtls(), now_ms());
        s_sess_on = true;
        ESP_LOGI(TAG, "ESP-NOW transport ready, peer: %02X:%02X:%02X:%02X:%02X:%02X",
                 s_peer_mac[0], s_peer_mac[1], s_peer_mac[2],
                 s_peer_mac[3], s_peer_mac[4], s_peer_mac[5]);
    } else if (peer_mac_6) {
        // 舊版配對只存了 MAC：沒有金鑰就無法驗證任何一則訊息，只能當成沒配對
        s_needs_repair = true;
        ESP_LOGW(TAG, "ESP-NOW: stored pairing predates link authentication — pair the PSU again");
    } else {
        ESP_LOGI(TAG, "ESP-NOW transport ready, no peer yet — awaiting pairing");
    }

    // 最後才切換 transport：task_hal_poll 優先權高於 app_main，先切換的話
    // 它可能在 s_espnow_rx_q 建立完成前就跑進 poll_espnow()。
    s_transport = PSU_TRANSPORT_ESPNOW;
    return ESP_OK;
}

void psu_driver_set_pair_callback(psu_pair_done_cb_t cb)
{
    s_pair_cb = cb;
}

void psu_driver_start_pairing(psu_pair_done_cb_t cb)
{
    if (s_transport != PSU_TRANSPORT_ESPNOW) {
        ESP_LOGW(TAG, "start_pairing: transport is not ESP-NOW");
        return;
    }
    if (cb) s_pair_cb = cb;   // 覆蓋；NULL 表示沿用已設定的持久回呼
    s_pair_start_req = true;  // task_hal_poll 的 psu_driver_poll() 裡才真正開始
}

psu_pair_info_t psu_driver_pair_info(void)
{
    psu_pair_info_t i;
    taskENTER_CRITICAL(&s_status_mux);
    i = s_pair_info;
    taskEXIT_CRITICAL(&s_status_mux);
    return i;
}

static bool pair_busy_state(uint8_t st)
{
    return st == PSU_PAIR_SEARCHING || st == PSU_PAIR_EXCHANGING || st == PSU_PAIR_CONFIRM;
}

bool psu_driver_is_pairing(void)
{
    return s_pair_start_req || pair_busy_state(psu_driver_pair_info().state);
}

bool psu_driver_pair_wants_buttons(void)
{
    return psu_driver_is_pairing();
}

void psu_driver_pair_user(bool accept)
{
    s_pair_user_req = accept ? 1 : 2;
}

bool psu_driver_has_peer(void)
{
    if (s_transport == PSU_TRANSPORT_BLE) return psu_ble_get().state != PSU_BLE_IDLE;   // 執行中可以換裝置
    return s_transport == PSU_TRANSPORT_ESPNOW && s_has_peer;
}

// 節點更新：開始、取消、逾時重送，並更新給其他任務讀的進度
static void fw_poll(void)
{
    psu_msg_t out;
    if (s_fw_cancel) {
        s_fw_cancel = false;
        s_fw_req    = false;
        if (psu_fw_tx_running(&s_fw)) { psu_fw_tx_abort(&s_fw, PSU_FW_ABORTED, &out); send_msg(&out); }
    }
    if (s_fw_req) {
        s_fw_req = false;
        if (!s_status.connected || !s_status.caps_known || !(s_status.caps & PSU_CAP_FW_UPDATE)) {
            memset(&s_fw, 0, sizeof s_fw);
            s_fw.state  = PSU_FW_TX_FAILED;
            s_fw.result = PSU_FW_REFUSED;
        } else {
            psu_fw_tx_start(&s_fw, s_fw_img, s_fw_size, s_fw_sha, s_fw_name, s_fw_ver, now_ms(), &out);
            send_msg(&out);
            ESP_LOGI(TAG, "node update: %s %s, %lu bytes", s_fw_name, s_fw_ver, (unsigned long)s_fw_size);
        }
    }
    if (psu_fw_tx_tick(&s_fw, now_ms(), &out)) send_msg(&out);
    s_fw_prog.state   = s_fw.state;
    s_fw_prog.result  = s_fw.result;
    s_fw_prog.pct     = psu_fw_tx_percent(&s_fw);
    s_fw_prog.pending = s_fw_req;
}

esp_err_t psu_driver_fw_start(const uint8_t *img, uint32_t size, const uint8_t sha256[32],
                              const char *name, const char *ver)
{
    if (s_fw_req || psu_fw_tx_running(&s_fw)) return ESP_ERR_INVALID_STATE;
    s_fw_img  = img;
    s_fw_size = size;
    memcpy(s_fw_sha, sha256, 32);
    strlcpy(s_fw_name, name, sizeof s_fw_name);
    strlcpy(s_fw_ver, ver, sizeof s_fw_ver);
    s_fw_prog.pending = true;
    s_fw_prog.state   = PSU_FW_TX_IDLE;
    s_fw_req = true;
    return ESP_OK;
}

void psu_driver_fw_cancel(void) { s_fw_cancel = true; }

psu_fw_progress_t psu_driver_fw_get(void)
{
    psu_fw_progress_t p;
    p.state = s_fw_prog.state; p.result = s_fw_prog.result; p.pct = s_fw_prog.pct; p.pending = s_fw_prog.pending;
    return p;
}

void psu_driver_poll(void)
{
    s_poll_ticks++;

    if (s_transport == PSU_TRANSPORT_BLE) {
        poll_ble();                        // 逾時、能力、設定都由 psu_ble 管，下面是 PSU-Link 的
        return;
    }
    if (s_transport == PSU_TRANSPORT_ESPNOW) {
        poll_espnow();
    } else {
        poll_uart();
    }

    // 逾時：無有效訊框 → 標記斷線（ESP-NOW 2s，UART 3s）
    uint32_t timeout = (s_transport == PSU_TRANSPORT_ESPNOW)
                       ? PSU_ESPNOW_TIMEOUT_TICKS : PSU_UART_TIMEOUT_TICKS;
    if (s_status.connected &&
        (s_poll_ticks - s_last_valid_ticks) >= timeout) {
        link_down();
        if (s_transport == PSU_TRANSPORT_ESPNOW) netlog_add(NETLOG_PSU_DOWN, 1, s_send_fail_streak);
        ESP_LOGW(TAG, "PSU timeout — disconnected (%s, %lums)",
                 s_transport == PSU_TRANSPORT_ESPNOW ? "ESP-NOW" : "UART",
                 (unsigned long)(timeout * 10));
    }

    fw_poll();

    // ESP-NOW：告訴節點我們在哪個頻道（$CHN，2026-10-18）。節點停在隔壁頻道時，漏過來的封包讓握手
    // 照樣成功、之後時通時斷，它自己的「連續送不出去才重找」又被偶爾的成功歸零 —— 實機卡過。
    // 握手完成後每 5 s 送一次，頻道變了（路由器換頻道）就馬上送；它在隔壁頻道也收得到一部分，夠用了
    if (s_transport == PSU_TRANSPORT_ESPNOW && s_sess_on && !s_radio_busy && psu_sess_ready(&s_sess)) {
        uint8_t ch = 0;
        wifi_second_chan_t sc;
        if (esp_wifi_get_channel(&ch, &sc) == ESP_OK && ch >= 1 && ch <= 14 &&
            (ch != s_last_chn || (s_poll_ticks - s_last_chn_ticks) >= PSU_CHN_INTERVAL_TICKS)) {
            s_last_chn_ticks = s_poll_ticks;
            static uint8_t s_chn_logged;
            if (ch != s_chn_logged) { s_chn_logged = ch; netlog_add(NETLOG_CHN, ch, 0); }
            s_last_chn = ch;
            psu_msg_t m = { .type = PSU_MSG_CHANNEL };
            m.u.channel.channel = ch;
            send_msg(&m);
        }
    }

    // ESP-NOW：告訴節點我們在哪個網路（$NET，2026-10-26）。節點記下來，下次斷線或開機先掃描一次
    // WiFi 找那個基地台的頻道、直接切過去，不用一個頻道一個頻道試。變了（換網路、開熱點）或重新握手
    // 就馬上送，其餘每 30 s 一次
    if (s_transport == PSU_TRANSPORT_ESPNOW && s_sess_on && !s_radio_busy && psu_sess_ready(&s_sess)) {
        static psu_msg_network_t s_last_net;
        static uint32_t s_last_net_ticks, s_net_hs;
        psu_msg_t m = { .type = PSU_MSG_NETWORK };
        if (current_network(&m.u.network) &&
            (memcmp(&m.u.network, &s_last_net, sizeof s_last_net) != 0 ||
             s_net_hs != s_sess.n_handshakes ||
             (s_poll_ticks - s_last_net_ticks) >= PSU_NET_INTERVAL_TICKS)) {
            s_last_net       = m.u.network;
            s_last_net_ticks = s_poll_ticks;
            s_net_hs         = s_sess.n_handshakes;
            send_msg(&m);
        }
    }

    // 節點在說話但還不知道它是什麼 → 問。節點開機時會主動送 CAP，
    // 這是給「控制板比節點晚開機、錯過那一則」的情況用的。
    // 沒連線時不問：場上多數機器的 UART 什麼都沒接。
    if (s_status.connected && !s_status.caps_known &&
        (s_poll_ticks - s_last_hello_ticks) >= PSU_HELLO_INTERVAL_TICKS) {
        s_last_hello_ticks = s_poll_ticks;
        psu_msg_t m = { .type = PSU_MSG_HELLO };
        m.u.hello.proto_ver = PSU_LINK_PROTO_VER;
        send_msg(&m);
    }
}

bool psu_driver_can_set_voltage(void)
{
    return !s_status.caps_known || (s_status.caps & PSU_CAP_SET_V);
}

bool psu_driver_can_set_current(void)
{
    return !s_status.caps_known || (s_status.caps & PSU_CAP_SET_I);
}

// 節流：值沒變（誤差 < 0.05）且距上次發送未滿 500ms → 跳過。
// 兩種 transport 共用 —— task_tes_sm 在 CHARGING 中每 10ms 就會呼叫一次 setpoint，
// 沒有節流等於用 100Hz 灌 PSU。
static bool set_due(float value, float *cached, uint32_t *last_tick)
{
    bool changed = (value < *cached - 0.05f || value > *cached + 0.05f);
    bool due     = (s_poll_ticks - *last_tick) >= PSU_SET_MIN_TICKS;
    if (!changed && !due) return false;
    *cached    = value;
    *last_tick = s_poll_ticks;
    return true;
}

static uint16_t to_centi(float x)
{
    if (!(x > 0.0f)) return 0;               // 負值與 NaN 一律當 0
    if (x >= 655.35f) return 65535u;
    return (uint16_t)(x * 100.0f + 0.5f);
}

static void send_set(bool has_v, float v, bool has_i, float a)
{
    psu_msg_t m = { .type = PSU_MSG_SET };
    m.u.set.seq   = ++s_set_seq;
    m.u.set.has_v = has_v;
    m.u.set.v_cv  = has_v ? to_centi(v) : 0;
    m.u.set.has_i = has_i;
    m.u.set.i_ca  = has_i ? to_centi(a) : 0;
    send_msg(&m);
    taskENTER_CRITICAL(&s_status_mux);
    s_status.last_set_seq = s_set_seq;
    taskEXIT_CRITICAL(&s_status_mux);
}

void psu_driver_set_voltage(float v)
{
    if (s_transport == PSU_TRANSPORT_BLE) { psu_ble_set_voltage(v); return; }   // 斷線中也要收：重新連上後照最後的目標設定
    if (!psu_driver_can_set_voltage()) return;
    if (!set_due(v, &s_cached_v, &s_last_v_tx_tick)) return;
    send_set(true, v, false, 0.f);
}

void psu_driver_set_current(float a)
{
    if (s_transport == PSU_TRANSPORT_BLE) { psu_ble_set_current(a); return; }
    if (!psu_driver_can_set_current()) return;
    if (!set_due(a, &s_cached_a, &s_last_a_tx_tick)) return;
    send_set(false, 0.f, true, a);
}

psu_status_t psu_driver_get_status(void)
{
    psu_status_t st;
    taskENTER_CRITICAL(&s_status_mux);
    st = s_status;
    taskEXIT_CRITICAL(&s_status_mux);
    st.status_age_ms = s_have_st ? (s_poll_ticks - s_last_st_ticks) * 10u : UINT32_MAX;
    if (s_transport == PSU_TRANSPORT_ESPNOW) {
        st.rssi         = s_last_rssi;
        st.fail_streak  = s_send_fail_streak;
        st.link_auth    = s_sess_on && psu_sess_ready(&s_sess);
        st.needs_repair = s_needs_repair;
    }
    return st;
}
