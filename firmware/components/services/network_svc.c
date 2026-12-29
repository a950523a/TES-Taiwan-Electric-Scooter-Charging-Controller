// network_svc.c — WiFi + REST API
//
// No SSID configured → AP mode, broadcasts "TES-Charger-<id>" (open), IP 192.168.4.1
// SSID configured    → STA mode, auto-reconnect
// HTTP server runs in both modes on port 80.
//
// ── 同一個網段放兩台機器 ──────────────────────────────────────────────────────
// 舊版把 mDNS 主機名 "tes-charger" 和 AP SSID "TES-Charger" 都寫死，兩台機器
// 會同時搶同一個名字，誰也連不準。現在每台都用 MAC 後 3 bytes 當 device_id：
//
//   主機名   tes-<id>.local        永遠唯一，改名字也不會變（可以放書籤）
//   AP SSID  TES-Charger-<id>      設定模式下兩台才分得出來
//   服務名稱 使用者自訂的 device_name，給 Bonjour / 服務瀏覽器看的
//   TXT      id / name / ver，未來 App 掃描區網時可直接辨識
//
// 另外用 delegated hostname 額外掛一個 "tes-charger"，讓單機使用者原本的
// tes-charger.local 繼續能用；兩台都掛時會由其中一台回應，但兩台各自的
// tes-<id>.local 一定準確，所以不影響。

#include "services/restart_svc.h"
#include "services/network_svc.h"
#include "services/config_svc.h"
#include "drivers/psu_driver.h"
#include "drivers/psu_ble.h"
#include "services/crash_rec.h"
#include "hal/hal_i2c.h"
#include "drivers/netlog.h"
#include "drivers/adc_driver.h"
#include "services/event_bus.h"
#include "services/ota_svc.h"
#include "services/notify_svc.h"
#include "services/push_svc.h"
#include "services/log_svc.h"
#include "services/battery_log.h"
#include "services/trace_svc.h"
#include "services/vehicle_ext.h"
#include "services/scheduler_svc.h"
#include "services/hwtest_svc.h"
#include "services/factory_svc.h"
#include "services/wifi_list.h"
#include "services/wifi_plan.h"
#include "psu_link/psu_link.h"
#include "drivers/display_driver.h"
#include "hal/hal_gpio.h"
#include "tes_protocol/tes_types.h"
#include "driver/temperature_sensor.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include <time.h>
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "lwip/ip4_addr.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"
#include "lwip/priv/tcpip_priv.h"   // tcpip_api_call
#include "lwip/priv/tcp_priv.h"     // tcp_active_pcbs / tcp_tw_pcbs / tcp_ticks
#include "mdns.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "web_assets.h"
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>

static const char *TAG = "network_svc";

// IPC objects owned by main.c — extern, same pattern as display_svc.c
extern tes_snapshot_t    g_snapshot;
extern SemaphoreHandle_t g_snapshot_mutex;
extern QueueHandle_t     g_btn_event_queue;

static httpd_handle_t s_server    = NULL;
static int            s_httpd_max_sockets;   // /hw.json 回報用
static bool           s_connected = false;
static bool           s_ap_mode   = false;   // 熱點開著（首次設定、固定熱點，或連不上 WiFi 自動開的）
static bool           s_mdns_ok   = false;
static char           s_ip_str[20] = "";   // "" = not yet known
static char           s_hostname[24] = ""; // "tes-<id>"，唯一
static char           s_ap_ssid[32]  = ""; // "TES-Charger-<id>"

static bool           s_legacy_svc_ok = false;

// WiFi 管理的狀態（說明在 network_svc_wifi_tick() 那一節）
static wifi_plan_t       s_plan;
static SemaphoreHandle_t s_scan_lock;
static volatile bool     s_mgr_scanning;
static volatile bool     s_connecting;
static volatile bool     s_retry_req;
static volatile bool     s_scan_ready;       // 背景掃描做完了，等 task_network 讀結果
static volatile int      s_disc_reason = -1; // 上次斷線／連失敗的原因（log 在 tick 印，事件任務堆疊太小）
static volatile bool     s_disc_was_try;
static wifi_bad_t        s_bad_ap;           // 這一輪連失敗的 AP（BSSID）
static volatile bool     s_bad_pending;      // 事件任務交給 network_svc_wifi_tick 記進 s_bad_ap
static volatile bool     s_bad_clear;        // 連上了：下次斷線從頭挑
static uint8_t           s_bad_bssid[6];
static volatile uint8_t  s_tries;            // 上次連上之後試了幾次（決定用不用 11n）
static uint8_t           s_try_bssid[6];     // 正在連哪一台，全 0 = 驅動自己挑
static char              s_try_ssid[33];
static char              s_sta_ssid[33];     // 目前連上的
static bool              s_ap_secure;        // 目前這個熱點有沒有加密
static bool              s_sta_enabled_boot;
static volatile bool     s_sta_wanted;       // 有存 WiFi 且 STA 開著（network_svc_wifi_tick 每次更新）
static bool              s_wifi_started;
static uint32_t          s_wifi_gen_seen;
static uint32_t          s_connect_start_ms;
static bool              s_boot_try_done;    // 開機先直接連上次那組（不先掃描），只試一次
static uint32_t          s_wifi_attempts;    // 開機以來的連線嘗試次數（/status，診斷用）
static int               s_wifi_last_reason; // 最近一次斷線／連線失敗的原因碼（wifi_err_reason_t），0 = 沒有
static esp_err_t         s_wifi_last_err;    // 最近一次 esp_wifi_connect() 的回傳值
static int  ap_client_count(void);
static bool wifi_hold(void);

#define LEGACY_HOSTNAME "tes-charger"      // 相容用的別名，見檔頭說明
#define MDNS_DEV_MARKER "tes-charger"      // mDNS TXT "dev=" 的值，用來辨識本產品

// 沒取名字時顯示的名稱
static void friendly_name(const charger_config_t *cfg, char *out, size_t len)
{
    if (cfg->device_name[0]) snprintf(out, len, "%s", cfg->device_name);
    else                     snprintf(out, len, "TES Charger %s", cfg->device_id);
}

void network_svc_get_friendly_name(char *buf, size_t len) { friendly_name(config_svc_get(), buf, len); }
bool network_svc_mdns_ready(void) { return s_mdns_ok; }

void network_svc_get_hostname(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    snprintf(buf, len, "%s", s_hostname);
}

#define MAX_BODY 512

// ── Public state getters ──────────────────────────────────────────────────────

bool network_svc_is_ap_mode(void)
{
    return s_ap_mode;
}

void network_svc_get_ip_str(char *buf, size_t len)
{
    strncpy(buf, s_ip_str, len - 1);
    buf[len - 1] = '\0';
}

bool network_svc_is_connected(void)
{
    return s_connected;
}

bool network_svc_is_searching(void)
{
    return s_sta_wanted && !s_connected;
}

bool network_svc_get_rssi(int8_t *rssi)
{
    wifi_ap_record_t ap;
    if (!s_connected || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return false;
    *rssi = ap.rssi;
    return true;
}

// ── Helpers ───────────────────────────────────────────────────────────────────

static const char *state_name(tes_state_t s)
{
    switch (s) {
    case TES_STATE_IDLE:           return "idle";
    case TES_STATE_PARAM_EXCHANGE: return "connecting";
    case TES_STATE_PRE_CHARGE:     return "pre_charge";
    case TES_STATE_CHARGING:       return "charging";
    case TES_STATE_ENDING:         return "ending";
    case TES_STATE_FAULT:          return "fault";
    case TES_STATE_EMERGENCY:      return "emergency";
    case TES_STATE_FINALIZE:       return "finalizing";
    default:                       return "unknown";
    }
}

static void set_cors(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
}

// ── 跨站請求防護（CSRF）────────────────────────────────────────────────────────
//
// 這些端點沒有任何認證，而 /start、/stop 是不帶 body 的 POST —— 瀏覽器把這種
// 請求歸類為 simple request，不觸發 preflight。也就是說使用者只要開著某個惡意
// 網頁，那個網頁就能在背景對同網段的這台機器下指令，使用者完全不會察覺。
// /config 比「亂按開始充電」更嚴重：max_voltage 決定 0x508 的 VLIM2
// （車端的異常判定電壓上限），改壞它等於讓車輛的過壓保護失效。
//
// 解法：狀態變更端點一律要求一個自訂標頭。自訂標頭會強制瀏覽器先送 preflight
// (OPTIONS)，而本伺服器沒有註冊 OPTIONS handler，跨站請求就在那一步失敗。
// 同源請求（裝置自己供的那個網頁）根本不走 CORS，標頭直接送出，不受影響。
//
// ⚠️ 這不是認證。任何能直接發 HTTP 的東西（curl、腳本、同網段的程式）都能自己
// 加上這個標頭。它擋的是瀏覽器替使用者發起的跨站請求，不是有意的攻擊者。
// 真正的認證是另一件事，見 CLAUDE.md 的安全章節。
#define CSRF_HEADER "X-TES-Request"

static bool csrf_ok(httpd_req_t *req)
{
    if (httpd_req_get_hdr_value_len(req, CSRF_HEADER) > 0) return true;
    set_cors(req);
    httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                        "missing " CSRF_HEADER " header — cross-site request blocked");
    return false;
}

// 充電流程進行中（含 ENDING 收尾）→ true。
// OTA 會直接 esp_restart()，在這些狀態下重開機會讓繼電器/電磁鎖失去控制，
// 而且 PSU 仍保持最後的 setpoint 繼續輸出。
static void psu_pair_json(cJSON *root);

static bool charger_is_busy(void)
{
    tes_state_t st = TES_STATE_IDLE;
    if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        st = g_snapshot.state;
        xSemaphoreGive(g_snapshot_mutex);
    }
    return st == TES_STATE_PARAM_EXCHANGE || st == TES_STATE_PRE_CHARGE ||
           st == TES_STATE_CHARGING       || st == TES_STATE_ENDING;
}

// ── GET / (embedded web UI) ───────────────────────────────────────────────────


// "/"        → 裝置列表（先看到有哪幾台，再點進去）
// "/control" → 原本的控制介面
// 頁面內容綁在韌體裡，每次 OTA 都可能改變，所以頁面一律 no-cache：瀏覽器每次都問，
// ETag（內容雜湊）沒變就只回 304，不重傳。網址帶 ?v=雜湊 的檔案（i18n）內容變了網址就變，可以永久快取。
#define UI_CACHE_CONTROL "no-cache"
#define CACHE_FOREVER    "max-age=31536000, immutable"

// 送一個壓縮好的網頁檔案。所有瀏覽器都收 gzip；用 curl 看要加 --compressed
static esp_err_t send_asset(httpd_req_t *req, const web_asset_t *a, const char *cache)
{
    char inm[24];
    httpd_resp_set_hdr(req, "Cache-Control", cache);
    httpd_resp_set_hdr(req, "ETag", a->etag);
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", inm, sizeof inm) == ESP_OK && strcmp(inm, a->etag) == 0) {
        httpd_resp_set_status(req, "304 Not Modified");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_set_type(req, a->type);
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char *)a->data, a->len);
}

static esp_err_t handle_get_root(httpd_req_t *req)    { return send_asset(req, &web_devices, UI_CACHE_CONTROL); }
static esp_err_t handle_get_control(httpd_req_t *req) { return send_asset(req, &web_index, UI_CACHE_CONTROL); }

static const httpd_uri_t s_uri_get_root = {
    .uri = "/", .method = HTTP_GET, .handler = handle_get_root
};

static const httpd_uri_t s_uri_get_control = {
    .uri = "/control", .method = HTTP_GET, .handler = handle_get_control
};

// ── GET /status ───────────────────────────────────────────────────────────────

static void add_hex(cJSON *o, const char *key, const uint8_t *d, int n)
{
    char s[16 * 2 + 1] = "";
    for (int i = 0; i < n && i < 16; i++) snprintf(s + i * 2, 3, "%02X", d[i]);
    cJSON_AddStringToObject(o, key, s);
}

// can.ext：TES-0D-02-01 沒定義的內容，做車輛辨識用（見 vehicle_ext.h）。
// 留的是最近一次連線，拔槍後還在，下次開始充電才清掉
static void vehicle_ext_json(cJSON *can)
{
    vehicle_ext_t *t = malloc(sizeof *t);
    if (!t) return;
    vehicle_ext_get(t);
    vehicle_ext_decoded_t d;
    vehicle_ext_decode(t, &d);
    char sig[VEHICLE_EXT_SIG_LEN];
    vehicle_ext_signature(t, sig, sizeof sig);

    cJSON *o = cJSON_AddObjectToObject(can, "ext");
    cJSON_AddStringToObject(o, "sig", sig);
    if (d.has_vid) { add_hex(o, "vid", d.vid, 16); cJSON_AddStringToObject(o, "vid_text", d.vid_text); }
    if (d.has_pid) { add_hex(o, "pid", d.pid, 16); cJSON_AddStringToObject(o, "pid_text", d.pid_text); }
    cJSON_AddNumberToObject(o, "r500_fault",  d.r500_fault);
    cJSON_AddNumberToObject(o, "r500_status", d.r500_status);
    add_hex(o, "s501", d.s501, 2);
    cJSON_AddNumberToObject(o, "r5f0_flags",  d.r5f0_flags);
    cJSON_AddNumberToObject(o, "s5f0_1",      d.s5f0_1);
    add_hex(o, "s5f0_67", d.s5f0_67, 2);
    cJSON_AddNumberToObject(o, "dropped", t->dropped);
    // 原始訊框（含三個標準 ID）：chg 的 bit n = byte n 在這次連線中變過
    cJSON *a = cJSON_AddArrayToObject(o, "frames");
    for (int i = 0; i < t->n; i++) {
        if (!t->f[i].count) continue;
        cJSON *f = cJSON_CreateObject();
        char id[12];
        snprintf(id, sizeof id, "0x%03lX", (unsigned long)t->f[i].id);
        cJSON_AddStringToObject(f, "id", id);
        add_hex(f, "d", t->f[i].data, t->f[i].dlc);
        cJSON_AddNumberToObject(f, "chg", t->f[i].changed);
        cJSON_AddNumberToObject(f, "n", t->f[i].count);
        cJSON_AddItemToArray(a, f);
    }
    free(t);
}

static esp_err_t handle_get_status(httpd_req_t *req)
{
    tes_snapshot_t snap;
    if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        snap = g_snapshot;
        xSemaphoreGive(g_snapshot_mutex);
    } else {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "snapshot busy");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "state",             state_name(snap.state));
    cJSON_AddNumberToObject(root, "voltage",           snap.output_voltage);
    cJSON_AddNumberToObject(root, "current",           snap.output_current);
    cJSON_AddNumberToObject(root, "power_w",           snap.output_voltage * snap.output_current);
    cJSON_AddNumberToObject(root, "energy_wh",         snap.energy_wh);
    {
        extern volatile float g_session_ah;
        cJSON_AddNumberToObject(root, "ah",            g_session_ah);   // 本次充入 Ah（2026-10-22）
    }
    cJSON_AddBoolToObject  (root, "psu_connected",     snap.psu_connected);
    cJSON_AddNumberToObject(root, "soc",               snap.soc);
    cJSON_AddNumberToObject(root, "target_soc",        snap.target_soc);
    cJSON_AddBoolToObject  (root, "fault",             snap.fault_latched);
    cJSON_AddBoolToObject  (root, "charge_complete",   snap.charge_complete);
    cJSON_AddBoolToObject  (root, "timer_running",     snap.timer_running);
    cJSON_AddNumberToObject(root, "elapsed_seconds",   snap.elapsed_seconds);
    cJSON_AddNumberToObject(root, "remaining_seconds", snap.remaining_seconds);
    cJSON_AddNumberToObject(root, "fault_flags",       snap.last_fault_flags);
    cJSON_AddNumberToObject(root, "fault_source",      snap.fault_source);   // fault_source_t
    cJSON_AddNumberToObject(root, "fault_ctx_a",       snap.fault_ctx_a);    // 意義依 fault_source
    cJSON_AddNumberToObject(root, "fault_ctx_b",       snap.fault_ctx_b);
    {   // 故障碼與連續次數（fault_code.h）
        extern _Atomic uint32_t g_fault_code;
        uint32_t fc = atomic_load(&g_fault_code);
        if (fc) {
            cJSON_AddNumberToObject(root, "fault_code",   fc & 0xFFFFu);
            cJSON_AddNumberToObject(root, "fault_repeat", fc >> 16);
        }
    }
    cJSON_AddNumberToObject(root, "stop_reason",       snap.stop_reason);    // stop_reason_t
    {   // 電源降太慢被車子中止，自動用較低電流續充（slow_retry.h）
        extern _Atomic uint32_t g_slow_retry;
        uint32_t v = atomic_load(&g_slow_retry);
        if (v) {
            cJSON_AddNumberToObject(root, "resume_cap",    (v & 0xFFFFu) / 10.0);
            cJSON_AddNumberToObject(root, "resume_count",  (v >> 16) & 0xFFu);
            cJSON_AddNumberToObject(root, "resume_wait_s", v >> 24);
        }
    }
    cJSON_AddBoolToObject  (root, "wifi_connected",    s_connected);
    cJSON_AddStringToObject(root, "ip",                s_ip_str);
    cJSON_AddStringToObject(root, "sta_ssid",          s_connected ? s_sta_ssid : "");
    cJSON_AddBoolToObject  (root, "ap_on",             s_ap_mode);
    cJSON_AddNumberToObject(root, "ap_clients",        ap_client_count());
    cJSON_AddNumberToObject(root, "wifi_attempts",     s_wifi_attempts);
    cJSON_AddNumberToObject(root, "wifi_last_reason",  s_wifi_last_reason);
    cJSON_AddStringToObject(root, "wifi_last_err",     esp_err_to_name(s_wifi_last_err));

    // 裝置識別（多台同網段時用來分辨是哪一台）
    {
        const charger_config_t *dc = config_svc_get();
        char nice[40];
        friendly_name(dc, nice, sizeof(nice));
        cJSON_AddStringToObject(root, "device_id",    dc->device_id);
        cJSON_AddStringToObject(root, "device_name",  dc->device_name);
        cJSON_AddStringToObject(root, "display_name", nice);
        cJSON_AddStringToObject(root, "hostname",     s_hostname);
        cJSON_AddStringToObject(root, "ap_ssid",      s_ap_ssid);
    }

    // 充電停止條件（供 Web UI 顯示邏輯使用）
    const charger_config_t *cfg_snap = config_svc_get();
    cJSON_AddNumberToObject(root, "stop_mode",      (int)cfg_snap->stop_mode);
    cJSON_AddNumberToObject(root, "stop_voltage",   (double)cfg_snap->stop_voltage_01v / 10.0);
    cJSON_AddNumberToObject(root, "stop_energy",    cfg_snap->stop_energy_wh / 1000.0);   // kWh
    cJSON_AddNumberToObject(root, "charge_timer_min", cfg_snap->charge_timer_min);

    // PSU 連線資訊（transport/pairing 來自 config；rssi/fail_streak 來自 driver 即時狀態）
    cJSON_AddNumberToObject(root, "psu_transport",  (int)cfg_snap->psu_transport);
    cJSON_AddBoolToObject  (root, "psu_has_peer",   cfg_snap->psu_paired);
    {
        psu_status_t psu_st = psu_driver_get_status();
        cJSON_AddNumberToObject(root, "psu_rssi",        (int)psu_st.rssi);
        cJSON_AddNumberToObject(root, "psu_fail_streak",  (int)psu_st.fail_streak);
        // 周邊裝置（2026-10-28）：網頁「周邊裝置」卡片、App 系統頁用。陣列：之後的電流節點等其他節點也放這裡。
        // 版本只在節點送了 INF 時才有（info_known），舊節點只有 CAP 的數字版本 fw_code
        {
            cJSON *nodes = cJSON_AddArrayToObject(root, "nodes");
            if (psu_st.connected && psu_st.caps_known) {
                cJSON *n = cJSON_CreateObject();
                cJSON_AddStringToObject(n, "kind", "psu");
                cJSON_AddStringToObject(n, "link", cfg_snap->psu_transport == 2 ? "ble" : cfg_snap->psu_transport ? "espnow" : "uart");
                cJSON_AddNumberToObject(n, "type", psu_st.node_type);
                cJSON_AddNumberToObject(n, "fw_code", psu_st.fw_ver);
                cJSON_AddBoolToObject  (n, "info_known", psu_st.info_known);
                cJSON_AddBoolToObject  (n, "updatable", (psu_st.caps & PSU_CAP_FW_UPDATE) != 0);   // 收 /node/upload
                if (psu_st.info_known) {
                    cJSON_AddNumberToObject(n, "hw", psu_st.hw_rev);
                    cJSON_AddStringToObject(n, "fw", psu_st.fw_str);
                    cJSON_AddStringToObject(n, "boot", psu_st.boot_str);
                }
                cJSON_AddItemToArray(nodes, n);
            }
        }
        // 電流是不是實測的（節點宣告會報電流且有效）、實測讀值是否被判定不可信（2026-10-17；畫面還沒用）
        {
            extern volatile bool g_isense_suspect;
            bool i_reported = psu_st.connected && psu_st.caps_known && (psu_st.caps & PSU_CAP_REPORT_I);
            cJSON_AddBoolToObject(root, "current_measured", i_reported && !g_isense_suspect);
            cJSON_AddBoolToObject(root, "isense_suspect",   g_isense_suspect);
            // 電流、功率、電量來自讀值不準的電源（藍牙控制板）：畫面標「約略」（2026-12-27）
            cJSON_AddBoolToObject(root, "psu_approx",       psu_st.approx);
        }
        cJSON_AddNumberToObject(root, "psu_ac_odd", psu_ac_odd_dv(&psu_st) / 10.0);   // AC 電壓異常（V），0 = 正常
        // 電源節點回報的 AC 輸入與可用功率（PWR）。沒收到就不放，網頁與 App 看欄位在不在
        if (psu_st.connected && psu_st.pwr_known) {
            cJSON_AddNumberToObject(root, "psu_ac_v",       psu_st.ac_vac_dv / 10.0);
            cJSON_AddNumberToObject(root, "psu_pmax_w",     psu_st.pmax_w);
            cJSON_AddNumberToObject(root, "psu_ac_limit_a", psu_st.ac_ilim_da / 10.0);
            cJSON_AddNumberToObject(root, "psu_ac_src",     psu_st.ac_src);
            // 電源能給的電流上限（額定、功率 ÷ 輸出電壓；跟 task_tes_sm 同一個函式）
            uint16_t cap = psu_driver_current_cap_01a(&psu_st, cfg_snap->max_voltage_01v);
            if (cap) {
                cJSON_AddNumberToObject(root, "psu_power_current", cap / 10.0);
                cJSON_AddBoolToObject  (root, "psu_power_limited", cap < cfg_snap->max_current_01a);
            }
        }
    }
    psu_pair_json(root);   // 配對進度與配對碼：/control 的配對畫面靠它

    // OTA 狀態
    ota_state_t ota_st = ota_svc_get_state();
    cJSON_AddBoolToObject  (root, "ota_running",  ota_st == OTA_STATE_RUNNING);
    cJSON_AddNumberToObject(root, "ota_progress", ota_svc_progress_pct());
    // 2026-10-27：線上、上傳同一套狀態，網頁、App、OLED 看到的一樣。rebooting = 寫完了、正在重開
    cJSON_AddStringToObject(root, "ota_state",    ota_svc_state_name(ota_st));
    cJSON_AddStringToObject(root, "ota_source",   ota_svc_source_name(ota_svc_source()));
    {   // 節點更新剛結束（60 s 內）："ok" = 節點回報了新版本、"unconfirmed" = 傳完了但沒看到新版本
        const char *ver;
        const char *res = ota_svc_node_result(&ver);
        if (res[0]) {
            cJSON *o = cJSON_AddObjectToObject(root, "ota_node");
            cJSON_AddStringToObject(o, "result", res);
            cJSON_AddStringToObject(o, "ver", ver);
        }
    }
    if (ota_st == OTA_STATE_ERROR)
        cJSON_AddStringToObject(root, "ota_error", ota_svc_get_error());

    // CAN 診斷
    cJSON *can = cJSON_AddObjectToObject(root, "can");
    // 0x500 Vehicle → Charger
    cJSON_AddNumberToObject(can, "v500_fault",        snap.can.v500_fault);
    cJSON_AddNumberToObject(can, "v500_status",       snap.can.v500_status);
    cJSON_AddNumberToObject(can, "v500_req_current",  snap.can.v500_req_current);
    cJSON_AddNumberToObject(can, "v500_req_voltage",  snap.can.v500_req_voltage);
    cJSON_AddNumberToObject(can, "v500_max_voltage",  snap.can.v500_max_voltage);
    // 0x501 Vehicle → Charger
    cJSON_AddNumberToObject(can, "v501_seq",          snap.can.v501_seq);
    cJSON_AddNumberToObject(can, "v501_soc",          snap.can.v501_soc);
    cJSON_AddNumberToObject(can, "v501_max_time",     snap.can.v501_max_time);
    cJSON_AddNumberToObject(can, "v501_eta",          snap.can.v501_eta);
    // 0x5F0 Vehicle → Charger
    cJSON_AddNumberToObject(can, "v5f0_flags",        snap.can.v5f0_flags);
    cJSON_AddNumberToObject(can, "v5f0_max_current",  snap.can.v5f0_max_current);
    cJSON_AddNumberToObject(can, "v5f0_maker",        snap.can.v5f0_maker);
    // 0x508 Charger → Vehicle
    cJSON_AddNumberToObject(can, "c508_fault",        snap.can.c508_fault);
    cJSON_AddNumberToObject(can, "c508_status",       snap.can.c508_status);
    cJSON_AddNumberToObject(can, "c508_avail_voltage",snap.can.c508_avail_voltage);
    cJSON_AddNumberToObject(can, "c508_avail_current",snap.can.c508_avail_current);
    cJSON_AddNumberToObject(can, "c508_fault_voltage",snap.can.c508_fault_voltage);
    // 0x509 Charger → Vehicle
    cJSON_AddNumberToObject(can, "c509_seq",          snap.can.c509_seq);
    cJSON_AddNumberToObject(can, "c509_rated_kw",     snap.can.c509_rated_kw);
    cJSON_AddNumberToObject(can, "c509_voltage",      snap.can.c509_voltage);
    cJSON_AddNumberToObject(can, "c509_current",      snap.can.c509_current);
    cJSON_AddNumberToObject(can, "c509_remaining",    snap.can.c509_remaining);
    // 0x5F8 Charger → Vehicle
    cJSON_AddNumberToObject(can, "c5f8_flags",        snap.can.c5f8_flags);
    cJSON_AddNumberToObject(can, "c5f8_maker",        snap.can.c5f8_maker);
    // 收發活性（age = 距離最後一次收到的毫秒；4294967295 表示從未收到）
    cJSON_AddNumberToObject(can, "rx_500_count",  snap.can.rx_500_count);
    cJSON_AddNumberToObject(can, "rx_501_count",  snap.can.rx_501_count);
    cJSON_AddNumberToObject(can, "rx_5f0_count",  snap.can.rx_5f0_count);
    cJSON_AddNumberToObject(can, "rx_500_age_ms", snap.can.rx_500_age_ms);
    cJSON_AddNumberToObject(can, "rx_501_age_ms", snap.can.rx_501_age_ms);
    cJSON_AddNumberToObject(can, "rx_5f0_age_ms", snap.can.rx_5f0_age_ms);
    cJSON_AddNumberToObject(can, "tx_508_count",  snap.can.tx_508_count);
    cJSON_AddNumberToObject(can, "tx_509_count",  snap.can.tx_509_count);
    cJSON_AddNumberToObject(can, "tx_5f8_count",  snap.can.tx_5f8_count);
    cJSON_AddNumberToObject(can, "tx_fail_count", snap.can.tx_fail_count);
    // TWAI 控制器健康度
    cJSON_AddNumberToObject(can, "bus_state",     snap.can.bus_state);
    cJSON_AddNumberToObject(can, "bus_tx_err",    snap.can.bus_tx_err);
    cJSON_AddNumberToObject(can, "bus_rx_err",    snap.can.bus_rx_err);
    cJSON_AddNumberToObject(can, "bus_arb_lost",  snap.can.bus_arb_lost);
    cJSON_AddNumberToObject(can, "bus_err_count", snap.can.bus_err_count);
    cJSON_AddNumberToObject(can, "bus_rx_missed", snap.can.bus_rx_missed);

    vehicle_ext_json(can);

    // NTP / 定時充電時間
    bool ntp_synced;
    char local_time[20];
    scheduler_svc_get_time_info(&ntp_synced, local_time, sizeof(local_time));
    cJSON_AddBoolToObject  (root, "ntp_synced",  ntp_synced);
    cJSON_AddStringToObject(root, "local_time",  local_time);

    // 韌體版本
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON_AddStringToObject(root, "firmware_version", app->version);
    {   // 另一個分區裡還在的上一版（2026-10-28）：網頁、App 的「回到上一版」按鈕看這個；沒有就不放
        char prev[40];
        if (ota_svc_previous(prev, sizeof prev)) cJSON_AddStringToObject(root, "prev_firmware", prev);
    }

    // 硬體版本（開機時由 AIN3 的分壓 ID 辨識）。hw_known=false 表示這份韌體
    // 不認得這塊板、已退回舊板的分壓係數 —— 電壓讀值不可信，要更新韌體。
    {
        const adc_board_t *hw = adc_driver_board();
        cJSON_AddStringToObject(root, "hw_rev",      hw->name);
        cJSON_AddBoolToObject  (root, "hw_known",    hw->known);
        cJSON_AddNumberToObject(root, "hw_id_level", hw->level);
        cJSON_AddNumberToObject(root, "hw_id_v",     (double)((int)(hw->id_volts * 1000.0f + 0.5f)) / 1000.0);
        // 版本取自哪裡：factory = 已驗證的出廠紀錄（優先），ain3 = 分壓 ID。
        // hw_id_mismatch = 出廠紀錄和 AIN3 不同 —— 係數照出廠紀錄，但 R36／R37／AIN3 焊點該檢查
        cJSON_AddStringToObject(root, "hw_source",      hw->from_factory ? "factory" : "ain3");
        cJSON_AddNumberToObject(root, "hw_ain3_level",  hw->ain3_level);
        // Auto Volt 讀到電源比這塊板的上限高 2 V 以上：電源要調低（0 = 沒有）
        cJSON_AddNumberToObject(root, "voltage_limit",  (double)hw->max_volt_01v / 10.0);
        cJSON_AddNumberToObject(root, "psu_over_volt",  (double)config_svc_volt_over() / 10.0);
        cJSON_AddBoolToObject  (root, "hw_id_mismatch", hw->id_mismatch);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    if (json) {
        httpd_resp_sendstr(req, json);
        free(json);
    } else {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json alloc");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static const httpd_uri_t s_uri_get_status = {
    .uri = "/status", .method = HTTP_GET, .handler = handle_get_status
};

// ── GET /config ───────────────────────────────────────────────────────────────

static esp_err_t handle_get_config(httpd_req_t *req)
{
    const charger_config_t *cfg = config_svc_get();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device_id",      cfg->device_id);
    cJSON_AddStringToObject(root, "device_name",    cfg->device_name);
    cJSON_AddStringToObject(root, "hostname",       s_hostname);
    cJSON_AddStringToObject(root, "ap_ssid",        s_ap_ssid);
    cJSON_AddBoolToObject  (root, "auto_voltage",   cfg->auto_voltage);
    cJSON_AddNumberToObject(root, "max_voltage",    (double)cfg->max_voltage_01v / 10.0);
    // 最大電壓與停止電壓能設到多高（依板子：舊板 110、V1.3 120）。網頁、App 的輸入上限照這個
    cJSON_AddNumberToObject(root, "voltage_limit",  (double)adc_driver_board()->max_volt_01v / 10.0);
    cJSON_AddNumberToObject(root, "max_current",    (double)cfg->max_current_01a / 10.0);
    // 最大電流能設到多高：接上會回報額定電流的電源（LianMing 66 A）就是它，否則 100 A
    {
        uint16_t r = psu_driver_rated_current_01a();
        cJSON_AddNumberToObject(root, "current_limit", (r >= 10 && r <= 1000 ? r : 1000) / 10.0);
    }
    cJSON_AddNumberToObject(root, "target_soc",     cfg->target_soc);
    cJSON_AddNumberToObject(root, "stop_mode",        (int)cfg->stop_mode);
    cJSON_AddNumberToObject(root, "stop_voltage",     (double)cfg->stop_voltage_01v / 10.0);
    cJSON_AddNumberToObject(root, "stop_energy",      cfg->stop_energy_wh / 1000.0);   // kWh，0.1–20.0
    cJSON_AddNumberToObject(root, "charge_timer_min", cfg->charge_timer_min);
    cJSON_AddStringToObject(root, "wifi_ssid",      cfg->wifi_ssid);
    cJSON_AddBoolToObject  (root, "sta_enabled",    cfg->sta_enabled);
    // 記住的 WiFi（2026-10-17）：只給 SSID，密碼不出這台
    {
        static wifi_list_t wl;   // httpd 只有一個 worker，static 不會被同時用
        config_svc_wifi_get(&wl);
        cJSON *nets = cJSON_AddArrayToObject(root, "wifi_nets");
        for (int i = 0; i < wifi_list_count(&wl); i++)
            cJSON_AddItemToArray(nets, cJSON_CreateString(wl.e[i].ssid));
        cJSON_AddNumberToObject(root, "wifi_max", WIFI_LIST_MAX);
        // 自動熱點的密碼：OLED 也看得到；區網上的人本來就能控制這台，給 App 記下來用
        char ap_pass[WIFI_PASS_MAX_LEN + 1];
        config_svc_get_ap_pass(ap_pass);
        cJSON_AddStringToObject(root, "ap_pass", ap_pass);
    }
    cJSON_AddBoolToObject  (root, "beacon",         cfg->beacon_unlocked);
    cJSON_AddStringToObject(root, "notify_url",        cfg->notify_url);
    cJSON_AddNumberToObject(root, "push_tokens",       push_svc_count());   // 只給數量，不給 token
    cJSON_AddStringToObject(root, "mqtt_broker_url",   cfg->mqtt_broker_url);
    cJSON_AddStringToObject(root, "mqtt_topic_prefix", cfg->mqtt_topic_prefix);
    cJSON_AddBoolToObject  (root, "mqtt_cmd_enabled",  cfg->mqtt_cmd_enabled);
    cJSON_AddBoolToObject  (root, "esphome_enabled",   cfg->esphome_enabled);
    cJSON_AddBoolToObject  (root, "sched_enabled",   cfg->sched_enabled);
    cJSON_AddNumberToObject(root, "sched_start_min", cfg->sched_start_min);
    cJSON_AddBoolToObject  (root, "sched_stop_en",   cfg->sched_stop_en);
    cJSON_AddNumberToObject(root, "sched_stop_min",  cfg->sched_stop_min);
    cJSON_AddBoolToObject  (root, "auto_start",      cfg->auto_start);
    cJSON_AddNumberToObject(root, "psu_transport",   cfg->psu_transport);
    cJSON_AddBoolToObject  (root, "psu_paired",      cfg->psu_paired);
    char mac_str[18] = "";
    if (cfg->psu_paired) {
        snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                 cfg->psu_peer_mac[0], cfg->psu_peer_mac[1], cfg->psu_peer_mac[2],
                 cfg->psu_peer_mac[3], cfg->psu_peer_mac[4], cfg->psu_peer_mac[5]);
    }
    cJSON_AddStringToObject(root, "psu_peer_mac",    mac_str);
    cJSON_AddBoolToObject  (root, "psu_pairing",     psu_driver_is_pairing());
    // OLED：語言（0 中文、1 English）、充電動畫（0 全部、1 電池、2 箭頭、3 關）、
    // 螢幕保護分鐘（0 關／5／15／30）、樣式（0 烏龜、1 全黑）
    cJSON_AddNumberToObject(root, "oled_lang",       cfg->oled_lang);
    cJSON_AddNumberToObject(root, "oled_anim",       cfg->oled_anim);
    cJSON_AddNumberToObject(root, "ss_min",          cfg->ss_min);
    cJSON_AddNumberToObject(root, "ss_style",        cfg->ss_style);
    // 月充電量的電費換算（存在 log_svc，不在 charger_config_t）
    cJSON_AddNumberToObject(root, "psu_eff",         log_svc_psu_eff_pct());
    cJSON_AddNumberToObject(root, "kwh_price",       log_svc_kwh_price_c() / 100.0);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    if (json) {
        httpd_resp_sendstr(req, json);
        free(json);
    } else {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json alloc");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static const httpd_uri_t s_uri_get_config = {
    .uri = "/config", .method = HTTP_GET, .handler = handle_get_config
};

// ── POST /config ──────────────────────────────────────────────────────────────
// Partial update: only supplied fields are written to NVS.
// Accepted fields (all optional):
//   max_voltage  float V   (40.0–這塊板的上限：舊板 110、V1.3 120；超過上限的夾到上限)
//   max_current  float A   (1.0–100.0)
//   target_soc   int %     (20–100)
//   wifi_ssid    string
//   wifi_pass    string
//   psu_eff      int %   (50–100，月充電量的電費換算，存在 log_svc)
//   kwh_price    float 元 (0–20，0 = 不換算電費)
//   stop_mode    int     (0 SOC、1 電壓、2 時間、3 充入電量)
//   stop_energy  float kWh (0.1–20.0，stop_mode=3 時用)
//   oled_lang    int     (0 中文、1 English)
//   oled_anim    int     (充電動畫 0 全部、1 電池、2 箭頭、3 關、4 海龜進度條)
//   ss_min       int     (螢幕保護分鐘 0 關／5／15／30)
//   ss_style     int     (0 烏龜、1 全黑)
//   beacon       bool

static esp_err_t handle_post_config(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    if (req->content_len == 0 || req->content_len > MAX_BODY) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body size invalid");
        return ESP_FAIL;
    }

    char body[MAX_BODY + 1];
    int len = httpd_req_recv(req, body, req->content_len);
    if (len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv failed");
        return ESP_FAIL;
    }
    body[len] = '\0';

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid json");
        return ESP_FAIL;
    }

    const charger_config_t *cur = config_svc_get();
    const int vmax = adc_driver_board()->max_volt_01v;
    uint16_t new_voltage = cur->max_voltage_01v;
    uint16_t new_current = cur->max_current_01a;
    int8_t   new_soc     = cur->target_soc;
    char     new_ssid[33];
    char     new_pass[64];
    strncpy(new_ssid, cur->wifi_ssid, sizeof(new_ssid) - 1);
    new_ssid[sizeof(new_ssid) - 1] = '\0';
    strncpy(new_pass, cur->wifi_pass, sizeof(new_pass) - 1);
    new_pass[sizeof(new_pass) - 1] = '\0';
    bool new_beacon         = cur->beacon_unlocked;
    bool new_auto_voltage   = cur->auto_voltage;
    uint8_t  new_stop_mode     = (uint8_t)cur->stop_mode;
    uint16_t new_stop_voltage  = cur->stop_voltage_01v;
    uint16_t new_charge_timer  = cur->charge_timer_min;

    bool charging_changed     = false;
    bool wifi_changed         = false;
    bool beacon_changed       = false;
    bool auto_voltage_changed = false;
    bool stop_changed         = false;

    cJSON *item;

    item = cJSON_GetObjectItem(root, "max_voltage");
    if (cJSON_IsNumber(item)) {
        int v = (int)(item->valuedouble * 10.0 + 0.5);
        // 舊 App／舊網頁可能還送 120 V 到舊板：夾到上限，不要整筆丟掉
        if (v >= 400 && v <= 1200) {
            new_voltage = (uint16_t)(v > vmax ? vmax : v); charging_changed = true;
        }
    }
    item = cJSON_GetObjectItem(root, "max_current");
    if (cJSON_IsNumber(item)) {
        int a = (int)(item->valuedouble * 10.0 + 0.5);
        // 超過電源的額定電流：夾到額定（跟電壓超過板子上限一樣，不整筆丟掉）
        int amax = psu_driver_rated_current_01a();
        if (amax < 10 || amax > 1000) amax = 1000;
        if (a >= 10 && a <= 1000) { new_current = (uint16_t)(a > amax ? amax : a); charging_changed = true; }
    }
    item = cJSON_GetObjectItem(root, "target_soc");
    if (cJSON_IsNumber(item)) {
        int s = item->valueint;
        if (s >= 20 && s <= 100) { new_soc = (int8_t)s; charging_changed = true; }
    }
    char new_device_name[25] = {0};
    bool device_name_changed = false;
    item = cJSON_GetObjectItem(root, "device_name");
    if (cJSON_IsString(item) && item->valuestring) {
        strncpy(new_device_name, item->valuestring, sizeof(new_device_name) - 1);
        device_name_changed = true;
    }

    // 舊網頁／舊 App 只有一組 SSID＋密碼：當成「加入（或更新）這一組」。沒帶密碼 = 保留原本的。
    // 加進清單馬上就會去試，不用重開機
    bool legacy_pass = false;
    item = cJSON_GetObjectItem(root, "wifi_ssid");
    if (cJSON_IsString(item) && item->valuestring) {
        strncpy(new_ssid, item->valuestring, sizeof(new_ssid) - 1);
        new_ssid[sizeof(new_ssid) - 1] = '\0';
        wifi_changed = true;
    }
    item = cJSON_GetObjectItem(root, "wifi_pass");
    if (cJSON_IsString(item) && item->valuestring) {
        strncpy(new_pass, item->valuestring, sizeof(new_pass) - 1);
        new_pass[sizeof(new_pass) - 1] = '\0';
        wifi_changed = true;
        legacy_pass = true;
    }
    // {"wifi_add":{"ssid":"...","pass":"..."}}：pass 省略 = 已有的保留密碼、新的當開放網路
    const char *wifi_err = NULL;
    item = cJSON_GetObjectItem(root, "wifi_add");
    if (cJSON_IsObject(item)) {
        const cJSON *ws = cJSON_GetObjectItem(item, "ssid");
        const cJSON *wp = cJSON_GetObjectItem(item, "pass");
        esp_err_t we = cJSON_IsString(ws)
            ? config_svc_wifi_add(ws->valuestring, cJSON_IsString(wp) ? wp->valuestring : NULL)
            : ESP_ERR_INVALID_ARG;
        if (we == ESP_ERR_NO_MEM)    wifi_err = "wifi list full";
        else if (we != ESP_OK)       wifi_err = "invalid wifi ssid or password (8-63 chars, or empty for open)";
    }
    item = cJSON_GetObjectItem(root, "wifi_remove");
    if (cJSON_IsString(item)) config_svc_wifi_remove(item->valuestring);
    item = cJSON_GetObjectItem(root, "ap_pass");
    if (cJSON_IsString(item) && config_svc_set_ap_pass(item->valuestring) != ESP_OK)
        wifi_err = "invalid hotspot password (8-63 visible ASCII characters)";
    // STA 開關：只在開機時讀（關掉 = 固定熱點），要重開機
    bool sta_changed = false;
    item = cJSON_GetObjectItem(root, "sta_enabled");
    if (cJSON_IsBool(item)) {
        bool en = cJSON_IsTrue(item);
        if (en != cur->sta_enabled) {
            config_svc_set_sta_enabled(en);
            sta_changed = true;
        }
    }
    item = cJSON_GetObjectItem(root, "beacon");
    if (cJSON_IsBool(item)) {
        new_beacon = cJSON_IsTrue(item);
        beacon_changed = true;
    }
    item = cJSON_GetObjectItem(root, "auto_voltage");
    if (cJSON_IsBool(item)) {
        new_auto_voltage = cJSON_IsTrue(item);
        auto_voltage_changed = true;
    }
    item = cJSON_GetObjectItem(root, "stop_mode");
    if (cJSON_IsNumber(item)) {
        int m = item->valueint;
        if (m >= 0 && m <= 3) { new_stop_mode = (uint8_t)m; stop_changed = true; }
    }
    item = cJSON_GetObjectItem(root, "stop_voltage");
    if (cJSON_IsNumber(item)) {
        int v = (int)(item->valuedouble * 10.0 + 0.5);
        if (v >= 400 && v <= 1200) {
            new_stop_voltage = (uint16_t)(v > vmax ? vmax : v); stop_changed = true;
        }
    }
    item = cJSON_GetObjectItem(root, "charge_timer_min");
    if (cJSON_IsNumber(item)) {
        int t = item->valueint;
        if (t >= 1 && t <= 600) { new_charge_timer = (uint16_t)t; stop_changed = true; }
    }
    // 充入電量目標：kWh，0.1–20.0（一位小數）
    int  new_stop_energy_wh = -1;
    item = cJSON_GetObjectItem(root, "stop_energy");
    if (cJSON_IsNumber(item)) {
        int wh = (int)(item->valuedouble * 10.0 + 0.5) * 100;
        if (wh >= STOP_ENERGY_MIN_WH && wh <= STOP_ENERGY_MAX_WH) new_stop_energy_wh = wh;
    }

    char new_notify_url[128] = {0};
    bool notify_url_changed = false;
    item = cJSON_GetObjectItem(root, "notify_url");
    if (cJSON_IsString(item) && item->valuestring) {
        strncpy(new_notify_url, item->valuestring, sizeof(new_notify_url) - 1);
        notify_url_changed = true;
    }

    bool     new_sched_enabled   = cur->sched_enabled;
    uint16_t new_sched_start_min = cur->sched_start_min;
    bool     new_sched_stop_en   = cur->sched_stop_en;
    uint16_t new_sched_stop_min  = cur->sched_stop_min;
    bool     sched_changed       = false;

    item = cJSON_GetObjectItem(root, "sched_enabled");
    if (cJSON_IsBool(item)) { new_sched_enabled = cJSON_IsTrue(item); sched_changed = true; }
    item = cJSON_GetObjectItem(root, "sched_start_min");
    if (cJSON_IsNumber(item)) {
        int v = item->valueint;
        if (v >= 0 && v < 1440) { new_sched_start_min = (uint16_t)v; sched_changed = true; }
    }
    item = cJSON_GetObjectItem(root, "sched_stop_en");
    if (cJSON_IsBool(item)) { new_sched_stop_en = cJSON_IsTrue(item); sched_changed = true; }
    item = cJSON_GetObjectItem(root, "sched_stop_min");
    if (cJSON_IsNumber(item)) {
        int v = item->valueint;
        if (v >= 0 && v < 1440) { new_sched_stop_min = (uint16_t)v; sched_changed = true; }
    }

    char new_mqtt_broker_url[128]   = {0};
    char new_mqtt_topic_prefix[64]  = {0};
    bool mqtt_changed = false;
    // 遠端指令開關。獨立於 broker/topic 之外立即寫入 —— 這是安全設定，
    // 不該跟其他 MQTT 欄位綁在同一次「有沒有改動」的判斷裡。
    item = cJSON_GetObjectItem(root, "mqtt_cmd_enabled");
    if (cJSON_IsBool(item)) {
        bool en = cJSON_IsTrue(item);
        if (en != cur->mqtt_cmd_enabled) {
            config_svc_set_mqtt_cmd(en);
            mqtt_changed = true;   // 需要重連 broker 才會生效（重新訂閱／取消訂閱）
        }
    }
    item = cJSON_GetObjectItem(root, "esphome_enabled");   // 立即生效（esphome_svc 自己看設定）
    if (cJSON_IsBool(item) && cJSON_IsTrue(item) != cur->esphome_enabled)
        config_svc_set_esphome(cJSON_IsTrue(item));
    item = cJSON_GetObjectItem(root, "mqtt_broker_url");
    if (cJSON_IsString(item) && item->valuestring) {
        strncpy(new_mqtt_broker_url, item->valuestring, sizeof(new_mqtt_broker_url) - 1);
        mqtt_changed = true;
    }
    item = cJSON_GetObjectItem(root, "mqtt_topic_prefix");
    if (cJSON_IsString(item) && item->valuestring) {
        strncpy(new_mqtt_topic_prefix, item->valuestring, sizeof(new_mqtt_topic_prefix) - 1);
        mqtt_changed = true;
    }
    // Fill in current values if only one field was supplied
    if (mqtt_changed) {
        if (new_mqtt_broker_url[0] == '\0')
            strncpy(new_mqtt_broker_url, config_svc_get()->mqtt_broker_url, sizeof(new_mqtt_broker_url) - 1);
        if (new_mqtt_topic_prefix[0] == '\0')
            strncpy(new_mqtt_topic_prefix, config_svc_get()->mqtt_topic_prefix, sizeof(new_mqtt_topic_prefix) - 1);
    }

    bool new_auto_start    = cur->auto_start;
    bool auto_start_changed = false;
    item = cJSON_GetObjectItem(root, "auto_start");
    if (cJSON_IsBool(item)) { new_auto_start = cJSON_IsTrue(item); auto_start_changed = true; }

    uint8_t new_psu_transport = cur->psu_transport;
    bool    psu_transport_changed = false;
    item = cJSON_GetObjectItem(root, "psu_transport");
    if (cJSON_IsNumber(item)) {
        int t = item->valueint;
        if (t >= 0 && t <= 2) { new_psu_transport = (uint8_t)t; psu_transport_changed = true; }
    }

    // OLED 顯示設定：四個值一起存，沒送的沿用目前值；範圍外的不採用
    uint8_t oled_lang = cur->oled_lang, oled_anim = cur->oled_anim;
    uint8_t ss_min = cur->ss_min, ss_style = cur->ss_style;
    bool    oled_changed = false;
    item = cJSON_GetObjectItem(root, "oled_lang");
    if (cJSON_IsNumber(item) && item->valueint >= 0 && item->valueint <= OLED_LANG_EN) {
        oled_lang = (uint8_t)item->valueint; oled_changed = true;
    }
    item = cJSON_GetObjectItem(root, "oled_anim");
    if (cJSON_IsNumber(item) && item->valueint >= 0 && item->valueint <= OLED_ANIM_MAX) {
        oled_anim = (uint8_t)item->valueint; oled_changed = true;
    }
    item = cJSON_GetObjectItem(root, "ss_min");
    if (cJSON_IsNumber(item) && item->valueint >= 0 && OLED_SS_MIN_VALID(item->valueint)) {
        ss_min = (uint8_t)item->valueint; oled_changed = true;
    }
    item = cJSON_GetObjectItem(root, "ss_style");
    if (cJSON_IsNumber(item) && item->valueint >= 0 && item->valueint <= OLED_SS_DARK) {
        ss_style = (uint8_t)item->valueint; oled_changed = true;
    }

    // 電費換算：psu_eff 50–100 %、kwh_price 0–20 元（0 = 不換算）。範圍外的值不採用
    uint8_t  new_eff   = log_svc_psu_eff_pct();
    uint16_t new_price = log_svc_kwh_price_c();
    bool     cost_changed = false;
    item = cJSON_GetObjectItem(root, "psu_eff");
    if (cJSON_IsNumber(item) && item->valuedouble >= 50 && item->valuedouble <= 100) {
        new_eff = (uint8_t)(item->valuedouble + 0.5); cost_changed = true;
    }
    item = cJSON_GetObjectItem(root, "kwh_price");
    if (cJSON_IsNumber(item) && item->valuedouble >= 0 && item->valuedouble <= 20) {
        new_price = (uint16_t)(item->valuedouble * 100.0 + 0.5); cost_changed = true;
    }

    cJSON_Delete(root);

    if (cost_changed)         log_svc_set_cost(new_eff, new_price);
    if (oled_changed)         config_svc_set_oled(oled_lang, oled_anim, ss_min, ss_style);
    if (device_name_changed) {
        config_svc_set_device_name(new_device_name);
        // mDNS 的 instance name 與 TXT 是廣告出去的內容，改名要立刻反映，
        // 否則服務瀏覽器上還是舊名字。主機名 tes-<id> 不受影響（刻意保持穩定）。
        if (s_mdns_ok) {
            char nice[40];
            friendly_name(config_svc_get(), nice, sizeof(nice));
            mdns_instance_name_set(nice);
            mdns_service_txt_item_set("_http", "_tcp", "name", nice);
            ESP_LOGI(TAG, "device renamed to \"%s\"", nice);
        }
    }
    if (charging_changed)     config_svc_set_charging(new_voltage, new_current, new_soc);
    // 空 SSID（以前的「清掉 WiFi」）不做事：要刪用 wifi_remove
    if (wifi_changed && new_ssid[0] && config_svc_wifi_add(new_ssid, legacy_pass ? new_pass : NULL) != ESP_OK && !wifi_err)
        wifi_err = "invalid wifi ssid or password, or wifi list full";
    if (beacon_changed)       config_svc_set_beacon(new_beacon);
    if (auto_voltage_changed) config_svc_set_auto_voltage(new_auto_voltage);
    if (notify_url_changed)   config_svc_set_notify_url(new_notify_url);
    // 目標先存：同一個請求切到電量模式時，狀態機不會先看到舊的目標
    if (new_stop_energy_wh > 0) config_svc_set_stop_energy((uint16_t)new_stop_energy_wh);
    if (stop_changed)         config_svc_set_stop((stop_mode_t)new_stop_mode, new_stop_voltage, new_charge_timer);
    if (mqtt_changed)         config_svc_set_mqtt(new_mqtt_broker_url, new_mqtt_topic_prefix);
    if (sched_changed)        config_svc_set_scheduler(new_sched_enabled, new_sched_start_min, new_sched_stop_en, new_sched_stop_min);
    if (auto_start_changed)   config_svc_set_auto_start(new_auto_start);
    if (psu_transport_changed)
        config_svc_set_psu(new_psu_transport, cur->psu_peer_mac, cur->psu_paired);

    // 這三項都只在開機時被讀取一次（STA 開關在 network_svc_init、MQTT 在 task_mqtt
    // 啟動時、PSU transport 在 app_main 末端），改完必須重開機才會生效。
    // WiFi 清單不用：network_svc_wifi_tick() 看到變更就重新掃描。
    bool reboot_required = sta_changed || mqtt_changed || psu_transport_changed;
    if (reboot_required)
        ESP_LOGI(TAG, "STA/MQTT/PSU-transport config updated — reboot to apply");

    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    if (wifi_err) {
        // 其他欄位照樣存了；只有 WiFi 那一項沒成功
        char out[160];
        snprintf(out, sizeof out, "{\"ok\":false,\"error\":\"%s\",\"reboot_required\":%s}",
                 wifi_err, reboot_required ? "true" : "false");
        httpd_resp_sendstr(req, out);
        return ESP_OK;
    }
    httpd_resp_sendstr(req, reboot_required
        ? "{\"ok\":true,\"reboot_required\":true,"
          "\"note\":\"reboot to apply sta_enabled / mqtt / psu_transport changes\"}"
        : "{\"ok\":true,\"reboot_required\":false}");
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_config = {
    .uri = "/config", .method = HTTP_POST, .handler = handle_post_config
};

// ── POST /start ───────────────────────────────────────────────────────────────

static esp_err_t handle_post_start(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    if (ota_svc_busy()) {   // 狀態機本來就會忽略（task_tes_sm），這裡讓網頁、App 知道為什麼
        set_cors(req);
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"firmware update in progress\"}");
        return ESP_OK;
    }
    uint8_t evt = EVT_BUTTON_START;
    xQueueSendToBack(g_btn_event_queue, &evt, 0);
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_start = {
    .uri = "/start", .method = HTTP_POST, .handler = handle_post_start
};

// ── POST /stop ────────────────────────────────────────────────────────────────

static esp_err_t handle_post_stop(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    uint8_t evt = EVT_BUTTON_STOP;
    xQueueSendToBack(g_btn_event_queue, &evt, 0);
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_stop = {
    .uri = "/stop", .method = HTTP_POST, .handler = handle_post_stop
};

// ── POST /ota ─────────────────────────────────────────────────────────────────
// Body (optional): {"url": "https://..."}  — 省略則使用預設 GitHub Releases URL

static esp_err_t handle_post_ota(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    char url[256] = "";

    if (charger_is_busy()) {
        set_cors(req);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "charging in progress — stop the session before updating");
        return ESP_FAIL;
    }

    if (req->content_len > 0 && req->content_len <= MAX_BODY) {
        char body[MAX_BODY + 1];
        int len = httpd_req_recv(req, body, req->content_len);
        if (len > 0) {
            body[len] = '\0';
            cJSON *root = cJSON_Parse(body);
            if (root) {
                cJSON *item = cJSON_GetObjectItem(root, "url");
                if (cJSON_IsString(item) && item->valuestring)
                    strncpy(url, item->valuestring, sizeof(url) - 1);
                cJSON_Delete(root);
            }
        }
    }

    esp_err_t err = ota_svc_start(url);
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    if (err == ESP_OK) {
        httpd_resp_sendstr(req, "{\"ok\":true}");
    } else if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "OTA already running");
        return ESP_FAIL;
    } else {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, ota_svc_get_error());
        return ESP_FAIL;
    }
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_ota = {
    .uri = "/ota", .method = HTTP_POST, .handler = handle_post_ota
};

// ── POST /ota/upload ──────────────────────────────────────────────────────────
// Body: raw firmware binary (application/octet-stream), Content-Length required

#define OTA_UPLOAD_BUF 4096
#define OTA_RECV_TIMEOUTS 3   // 連續幾次 30 s 收不到資料才放棄

// 把上傳的內容一塊一塊交給 write()（控制器自己的韌體、節點的韌體共用）。失敗時呼叫 abort()、
// 已經回了錯誤給上傳的人，回傳 false
static bool recv_upload(httpd_req_t *req, esp_err_t (*write)(const void *, size_t), void (*abort)(const char *))
{
    static char buf[OTA_UPLOAD_BUF];
    int remaining = (int)req->content_len;
    int timeouts = 0;
    int last_tenth = -1;
    while (remaining > 0) {
        int to_recv = remaining < OTA_UPLOAD_BUF ? remaining : OTA_UPLOAD_BUF;
        int64_t t0 = esp_timer_get_time();
        int received = httpd_req_recv(req, buf, (size_t)to_recv);
        int32_t waited_ms = (int32_t)((esp_timer_get_time() - t0) / 1000);
        int32_t done_kb = (int32_t)((req->content_len - remaining) / 1024);
        if (waited_ms > 2000) netlog_add(NETLOG_OTA_STALL, waited_ms, done_kb);
        // 逾時（recv_wait_timeout 30 s 沒資料）不代表連線斷了：再等，最多 OTA_RECV_TIMEOUTS 次。
        // 以前一次逾時就放棄，到了 9x % 卡一下就前功盡棄（2026-10-20）
        if (received == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= OTA_RECV_TIMEOUTS) continue;
        if (received <= 0) {
            abort(received == HTTPD_SOCK_ERR_TIMEOUT ? "no data for 90 s" : "connection lost");
            netlog_add(NETLOG_OTA_END, 1, done_kb);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "receive failed");
            return false;
        }
        if (write(buf, (size_t)received) != ESP_OK) {
            netlog_add(NETLOG_OTA_END, 2, done_kb);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, ota_svc_get_error());
            return false;
        }
        remaining -= received;
        int tenth = (int)((int64_t)(req->content_len - remaining) * 10 / req->content_len);
        if (tenth != last_tenth) {
            last_tenth = tenth;
            netlog_add(NETLOG_OTA, tenth * 10, (int32_t)((req->content_len - remaining) / 1024));
        }
    }
    netlog_add(NETLOG_OTA_END, 0, (int32_t)(req->content_len / 1024));
    return true;
}

static esp_err_t handle_post_ota_upload(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    if (charger_is_busy()) {
        set_cors(req);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "charging in progress — stop the session before updating");
        return ESP_FAIL;
    }
    if (ota_svc_busy()) {
        set_cors(req);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "OTA already running");
        return ESP_FAIL;
    }
    if (req->content_len == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }

    esp_err_t err = ota_svc_upload_begin((size_t)req->content_len);
    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "OTA already running");
        return ESP_FAIL;
    } else if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, ota_svc_get_error());
        return ESP_FAIL;
    }

    if (!recv_upload(req, ota_svc_upload_write, ota_svc_upload_abort)) return ESP_FAIL;

    // 先驗證、設好開機分區，再回應：以前先回 ok 才驗證，驗證失敗時上傳的人以為成功了
    set_cors(req);
    if (ota_svc_upload_end() != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, ota_svc_get_error());
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    ota_svc_reboot();
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_ota_upload = {
    .uri = "/ota/upload", .method = HTTP_POST, .handler = handle_post_ota_upload
};

// ── POST /node/upload ─────────────────────────────────────────────────────────
// 上傳節點（目前是 LianMing 電源）的 .bin，控制器收進 PSRAM、檢查後轉傳（2026-10-28，見 ota_svc.h）。
// 回 ok 時只代表「收下了、開始轉傳」；進度與結果看 /status 的 ota_*（ota_source = node）與 ota_node

static esp_err_t send_json(httpd_req_t *req, cJSON *root, const char *status);

static esp_err_t node_upload_err(httpd_req_t *req, const char *status, const char *why)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", false);
    cJSON_AddStringToObject(o, "error", why);
    return send_json(req, o, status);
}

static esp_err_t handle_post_node_upload(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    char why[112] = "";
    if (ota_svc_node_begin((size_t)req->content_len, why, sizeof why) != ESP_OK)
        return node_upload_err(req, "409 Conflict", why);
    if (!recv_upload(req, ota_svc_node_write, ota_svc_node_abort)) return ESP_FAIL;
    if (ota_svc_node_end(why, sizeof why) != ESP_OK) return node_upload_err(req, "400 Bad Request", why);
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_node_upload = {
    .uri = "/node/upload", .method = HTTP_POST, .handler = handle_post_node_upload
};

// ── GET /manifest.json ────────────────────────────────────────────────────────

static esp_err_t handle_get_manifest(httpd_req_t *req) { return send_asset(req, &web_manifest, "max-age=3600"); }

static const httpd_uri_t s_uri_get_manifest = {
    .uri = "/manifest.json", .method = HTTP_GET, .handler = handle_get_manifest
};

// ── GET /sw.js ────────────────────────────────────────────────────────────────

static esp_err_t handle_get_sw(httpd_req_t *req) { return send_asset(req, &web_sw, "no-cache"); }   // SW must always be fresh

static const httpd_uri_t s_uri_get_sw = {
    .uri = "/sw.js", .method = HTTP_GET, .handler = handle_get_sw
};

// ── GET /i18n.js ──────────────────────────────────────────────────────────────
// 網頁的中／英切換（2026-10-17），/control、/、/hw 都載入。對照表在 /i18n-en.js，英文模式才抓（pack.py 拆的）

static esp_err_t handle_get_i18n(httpd_req_t *req)
{
    char q[4];   // 有帶 ?v= 才是頁面自己抓的那種網址
    bool versioned = httpd_req_get_url_query_str(req, q, sizeof q) != ESP_ERR_NOT_FOUND;
    bool en = strncmp(req->uri, "/i18n-en.js", 11) == 0;
    return send_asset(req, en ? &web_i18n_en : &web_i18n, versioned ? CACHE_FOREVER : UI_CACHE_CONTROL);
}

static const httpd_uri_t s_uri_get_i18n = {
    .uri = "/i18n.js", .method = HTTP_GET, .handler = handle_get_i18n
};
static const httpd_uri_t s_uri_get_i18n_en = {
    .uri = "/i18n-en.js", .method = HTTP_GET, .handler = handle_get_i18n
};

// ── GET /icon.svg ─────────────────────────────────────────────────────────────

static esp_err_t handle_get_icon(httpd_req_t *req) { return send_asset(req, &web_icon, "max-age=86400"); }

static const httpd_uri_t s_uri_get_icon = {
    .uri = "/icon.svg", .method = HTTP_GET, .handler = handle_get_icon
};

// ── GET /wifi/scan ────────────────────────────────────────────────────────────
// Performs an active scan and returns up to 20 APs sorted by RSSI.
// Works in both AP and STA mode (device initialises as APSTA so scanning is
// always available regardless of whether an SSID has been configured).

static esp_err_t handle_get_wifi_scan(httpd_req_t *req)
{
    wifi_scan_config_t scan_cfg = {
        .scan_type              = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min   = 100,
        .scan_time.active.max   = 300,
    };

    if (wifi_hold()) {
        // 掃描會換頻道，ESP-NOW 的 PSU 會斷線而讓充電故障
        httpd_resp_set_status(req, "409 Conflict");
        set_cors(req);
        httpd_resp_sendstr(req, "charging with an ESP-NOW PSU: scan after charging");
        return ESP_OK;
    }
    // 背景正在掃就等它做完（幾秒），不然兩個掃描會互相打斷
    if (xSemaphoreTake(s_scan_lock, pdMS_TO_TICKS(8000)) != pdTRUE) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "scan busy");
        return ESP_FAIL;
    }
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);   // blocking ~300 ms
    xSemaphoreGive(s_scan_lock);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "scan failed");
        return ESP_FAIL;
    }

    uint16_t ap_count = 0;
    esp_wifi_scan_get_ap_num(&ap_count);
    if (ap_count > 20) ap_count = 20;

    cJSON *arr = cJSON_CreateArray();
    if (ap_count > 0) {
        wifi_ap_record_t *ap_list = calloc(ap_count, sizeof(wifi_ap_record_t));
        if (!ap_list) {
            cJSON_Delete(arr);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "alloc failed");
            return ESP_FAIL;
        }
        esp_wifi_scan_get_ap_records(&ap_count, ap_list);
        for (int i = 0; i < ap_count; i++) {
            cJSON *obj = cJSON_CreateObject();
            cJSON_AddStringToObject(obj, "ssid",    (const char *)ap_list[i].ssid);
            cJSON_AddNumberToObject(obj, "rssi",    ap_list[i].rssi);
            cJSON_AddBoolToObject  (obj, "secured", ap_list[i].authmode != WIFI_AUTH_OPEN);
            cJSON_AddItemToArray(arr, obj);
        }
        free(ap_list);
    }

    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);

    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    if (json) {
        httpd_resp_sendstr(req, json);
        free(json);
    } else {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json alloc");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static const httpd_uri_t s_uri_get_wifi_scan = {
    .uri = "/wifi/scan", .method = HTTP_GET, .handler = handle_get_wifi_scan
};

// ── GET /history ──────────────────────────────────────────────────────────────

static esp_err_t handle_get_history(httpd_req_t *req)
{
    static charge_record_t rec[20];   // 640 bytes：不放 httpd 的堆疊。httpd 只有一個 worker，不會同時進來
    uint8_t n = log_svc_get_history(rec, 20);

    cJSON *arr = cJSON_CreateArray();
    for (uint8_t i = 0; i < n; i++) {
        const charge_session_t *b = &rec[i].s;
        cJSON *obj = cJSON_CreateObject();
        // 開始充電的 Unix 秒；0 = 不知道（2026-10-17 前的紀錄，或一直沒對到時）
        cJSON_AddNumberToObject(obj, "start_epoch",      rec[i].start_epoch);
        cJSON_AddNumberToObject(obj, "duration_s",       b->duration_s);
        cJSON_AddNumberToObject(obj, "energy_wh",        (double)b->energy_wh);
        cJSON_AddBoolToObject  (obj, "energy_estimated", b->energy_estimated == 1);
        cJSON_AddBoolToObject  (obj, "energy_approx",    b->energy_estimated == 2);
        if (rec[i].ah >= 0.0f)   // 2026-10-22 前的紀錄沒有 Ah：不送這個欄位，畫面就只顯示 kWh
            cJSON_AddNumberToObject(obj, "ah",           (double)rec[i].ah);
        cJSON_AddNumberToObject(obj, "stop_voltage_v",   (double)b->stop_voltage_v);
        cJSON_AddNumberToObject(obj, "soc_start",        b->soc_start);
        cJSON_AddNumberToObject(obj, "soc_end",          b->soc_end);
        cJSON_AddNumberToObject(obj, "stop_reason",      b->stop_reason);
        cJSON_AddNumberToObject(obj, "session_id",       b->session_id);
        cJSON_AddNumberToObject(obj, "fault_source",     b->fault_source);
        cJSON_AddNumberToObject(obj, "fault_ctx_a",      b->fault_ctx_a);
        if (b->fault_source && b->_pad) cJSON_AddNumberToObject(obj, "fault_code", b->fault_source * 10 + b->_pad);
        // 途中自動續充過才有：哪裡停、為什麼停（pause_log.h）
        charge_pause_t ps[PAUSE_MAX];
        uint8_t np = log_svc_get_pauses(b->session_id, ps);
        cJSON *pa = np ? cJSON_AddArrayToObject(obj, "pauses") : NULL;
        for (uint8_t k = 0; pa && k < np; k++) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "t",     ps[k].t_s);
            cJSON_AddNumberToObject(o, "gap",   ps[k].gap_s);
            cJSON_AddNumberToObject(o, "soc",   ps[k].soc);
            cJSON_AddNumberToObject(o, "req",   ps[k].req_01a / 10.0);
            cJSON_AddNumberToObject(o, "cur",   ps[k].cur_01a / 10.0);
            cJSON_AddNumberToObject(o, "fault", ps[k].fault & (uint8_t)~PAUSE_OWN_STOP);
            if (ps[k].fault & PAUSE_OWN_STOP) cJSON_AddTrueToObject(o, "own");   // 充電樁自己先停的
            cJSON_AddItemToArray(pa, o);
        }
        cJSON_AddItemToArray(arr, obj);
    }

    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);

    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    if (json) {
        httpd_resp_sendstr(req, json);
        free(json);
    } else {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json alloc");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static const httpd_uri_t s_uri_get_history = {
    .uri = "/history", .method = HTTP_GET, .handler = handle_get_history
};

// ── GET /energy ───────────────────────────────────────────────────────────────
// 每月充入電量（log_svc / energy_month.h），給充電紀錄的月圖表。months 由舊到新，最多 36 個月；
// wh 含估算，est_wh 是其中沒接 PSU、電流用設定值估的部分。undated = 沒有開始時間、沒算進去的次數。
// psu_eff / kwh_price 是使用者設的換算參數（kwh_price 0 = 沒設，不換算電費）

static esp_err_t handle_get_energy(httpd_req_t *req)
{
    static energy_book_t book;   // 868 bytes，理由同 /history
    log_svc_get_energy(&book);

    cJSON *root = cJSON_CreateObject();
    cJSON *arr  = cJSON_AddArrayToObject(root, "months");
    for (int i = 0; i < book.count; i++) {
        const energy_month_t *m = &book.m[i];
        cJSON *o = cJSON_CreateObject();
        char ym[12];
        snprintf(ym, sizeof ym, "%04u-%02u", (unsigned)m->year, (unsigned)m->month);
        cJSON_AddStringToObject(o, "ym",           ym);
        cJSON_AddNumberToObject(o, "wh",           (double)m->wh);
        cJSON_AddNumberToObject(o, "est_wh",       (double)m->est_wh);
        cJSON_AddNumberToObject(o, "sessions",     m->sessions);
        cJSON_AddNumberToObject(o, "est_sessions", m->est_sessions);
        cJSON_AddNumberToObject(o, "approx_sessions", m->approx_sessions);
        cJSON_AddNumberToObject(o, "ah",           (double)m->ah);
        cJSON_AddNumberToObject(o, "ah_sessions",  m->ah_sessions);   // ≠ sessions：這個月的 Ah 不完整
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddNumberToObject(root, "undated",   book.undated);
    cJSON_AddNumberToObject(root, "psu_eff",   log_svc_psu_eff_pct());
    cJSON_AddNumberToObject(root, "kwh_price", log_svc_kwh_price_c() / 100.0);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    if (!json) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json alloc");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, json);
    free(json);
    return ESP_OK;
}

static const httpd_uri_t s_uri_get_energy = {
    .uri = "/energy", .method = HTTP_GET, .handler = handle_get_energy
};

// ── GET /devices ──────────────────────────────────────────────────────────────
// 用 mDNS PTR 查詢列出區網上的 TES 控制器（含自己）。
// 只有 TXT 帶 dev=tes-charger 的才算，用來濾掉 NAS / 印表機之類的 _http._tcp 服務。
//
// 這件事必須在裝置端做：瀏覽器沒有 mDNS 瀏覽 API，逐一掃 IP 又慢又容易被擋。

static const char *txt_get(const mdns_result_t *r, const char *key)
{
    for (size_t i = 0; i < r->txt_count; i++) {
        if (r->txt[i].key && strcmp(r->txt[i].key, key) == 0)
            return r->txt[i].value ? r->txt[i].value : "";
    }
    return NULL;
}

// 搜尋在背景做（devices_tick，task_network），結果留著：httpd 只有一個工作執行緒，
// 以前在 handler 裡等 2 秒，那 2 秒內其他所有請求（別的手機、/status）都卡住（2026-12-25）。
#define DEV_SCAN_MS      2000
#define DEV_FRESH_MS     60000          // 這麼新的結果直接用
#define DEV_REFRESH_MS   600000         // 沒人問也每 10 分鐘更新一次，打開網頁時馬上有清單
static SemaphoreHandle_t s_dev_lock;    // 保護 s_dev_json
static char             *s_dev_json;    // 最近一次的 "devices" 陣列；NULL = 還沒搜尋過
static uint32_t          s_dev_ms;
static atomic_bool       s_dev_want;    // 有人要新的
static atomic_bool       s_dev_busy;

static char *devices_build(mdns_result_t *results)
{
    const charger_config_t *cfg = config_svc_get();
    cJSON *arr = cJSON_CreateArray();
    bool self_seen = false;
    {
        for (mdns_result_t *r = results; r; r = r->next) {
            const char *mark = txt_get(r, "dev");
            if (!mark || strcmp(mark, MDNS_DEV_MARKER) != 0) continue;   // 不是我們的裝置

            const char *id = txt_get(r, "id");
            if (id && strcmp(id, cfg->device_id) == 0) self_seen = true;

            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id",       id ? id : "");
            cJSON_AddStringToObject(o, "name",     txt_get(r, "name") ? txt_get(r, "name") : "");
            cJSON_AddStringToObject(o, "version",  txt_get(r, "ver")  ? txt_get(r, "ver")  : "");
            cJSON_AddStringToObject(o, "hostname", r->hostname ? r->hostname : "");
            cJSON_AddNumberToObject(o, "port",     r->port ? r->port : 80);
            cJSON_AddBoolToObject  (o, "self",     id && strcmp(id, cfg->device_id) == 0);

            char ipbuf[16] = "";
            for (mdns_ip_addr_t *a = r->addr; a; a = a->next) {
                if (a->addr.type == ESP_IPADDR_TYPE_V4) {
                    snprintf(ipbuf, sizeof(ipbuf), IPSTR, IP2STR(&a->addr.u_addr.ip4));
                    break;
                }
            }
            cJSON_AddStringToObject(o, "ip", ipbuf);
            cJSON_AddItemToArray(arr, o);
        }
    }

    // 自己不一定會出現在查詢結果裡（多數 mDNS 實作不回應自己發出的查詢），
    // 沒看到就補上，否則列表會少一台。
    if (!self_seen) {
        char nice[40];
        friendly_name(cfg, nice, sizeof(nice));
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id",       cfg->device_id);
        cJSON_AddStringToObject(o, "name",     nice);
        cJSON_AddStringToObject(o, "version",  esp_app_get_description()->version);
        cJSON_AddStringToObject(o, "hostname", s_hostname);
        cJSON_AddNumberToObject(o, "port",     80);
        cJSON_AddBoolToObject  (o, "self",     true);
        cJSON_AddStringToObject(o, "ip",       s_ip_str);
        cJSON_AddItemToArray(arr, o);
    }

    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return json;
}

// task_network 每 100 ms
static void devices_tick(uint32_t now)
{
    static mdns_search_once_t *q;
    if (q) {
        mdns_result_t *res = NULL;
        if (!mdns_query_async_get_results(q, 0, &res, NULL)) return;
        char *json = devices_build(res);
        mdns_query_results_free(res);
        mdns_query_async_delete(q);
        q = NULL;
        xSemaphoreTake(s_dev_lock, portMAX_DELAY);
        char *old = s_dev_json;
        if (json) { s_dev_json = json; s_dev_ms = now; } else old = NULL;
        xSemaphoreGive(s_dev_lock);
        free(old);
        atomic_store(&s_dev_busy, false);
        return;
    }
    if (!s_mdns_ok || !s_connected) return;
    static uint32_t last_try;
    bool due = !s_dev_json || (uint32_t)(now - s_dev_ms) > DEV_REFRESH_MS;
    if (!atomic_load(&s_dev_want) && !(due && (uint32_t)(now - last_try) > 5000)) return;
    last_try = now;
    atomic_store(&s_dev_busy, true);
    atomic_store(&s_dev_want, false);
    q = mdns_query_async_new(NULL, "_http", "_tcp", MDNS_TYPE_PTR, DEV_SCAN_MS, 20, NULL);
    if (!q) atomic_store(&s_dev_busy, false);
}

// GET /devices        結果 60 秒內就直接回，否則等搜尋做完（最多 2.5 秒；App 和舊頁面用）
// GET /devices?fast=1 立刻回手上有的，"scanning":true = 正在更新，等一下再問一次
static esp_err_t handle_get_devices(httpd_req_t *req)
{
    char query[16] = "";
    httpd_req_get_url_query_str(req, query, sizeof query);
    bool fast = strncmp(query, "fast=1", 6) == 0;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);

    xSemaphoreTake(s_dev_lock, portMAX_DELAY);
    bool have = s_dev_json != NULL;
    uint32_t age = now - s_dev_ms;
    xSemaphoreGive(s_dev_lock);
    if (!have || age > (fast ? 5000 : DEV_FRESH_MS)) {
        if (s_mdns_ok && s_connected) atomic_store(&s_dev_want, true);
        for (int i = 0; !fast && i < 25 && (atomic_load(&s_dev_want) || atomic_load(&s_dev_busy)); i++)
            vTaskDelay(pdMS_TO_TICKS(100));
    }

    char *self = NULL;                                   // 還沒搜尋過（或只有熱點）：至少有自己
    xSemaphoreTake(s_dev_lock, portMAX_DELAY);
    const char *arr = s_dev_json;
    if (!arr) arr = self = devices_build(NULL);
    size_t n = arr ? strlen(arr) + 96 : 0;
    char *out = arr ? malloc(n) : NULL;
    if (out) snprintf(out, n, "{\"self_id\":\"%s\",\"known\":%s,\"scanning\":%s,\"devices\":%s}",
                      config_svc_get()->device_id, s_dev_json ? "true" : "false",
                      atomic_load(&s_dev_want) || atomic_load(&s_dev_busy) ? "true" : "false", arr);
    xSemaphoreGive(s_dev_lock);
    free(self);

    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    esp_err_t r = httpd_resp_sendstr(req, out ? out : "{\"devices\":[]}");
    free(out);
    return r;
}

static const httpd_uri_t s_uri_get_devices = {
    .uri = "/devices", .method = HTTP_GET, .handler = handle_get_devices
};

// ── GET /trace ────────────────────────────────────────────────────────────────
// 充電曲線取樣。?session=<id> 省略時取最新一筆 session。
// 回應同時附上 sessions 清單，前端可直接用來做下拉選單。
// samples 用緊湊陣列格式 [t_ms, V*10, I*10, BMSreq*10, soc, state] 以縮小體積。

static uint32_t query_u32(httpd_req_t *req, const char *key, uint32_t defval)
{
    char q[96];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return defval;
    char v[24];
    if (httpd_query_key_value(q, key, v, sizeof(v)) != ESP_OK) return defval;
    return (uint32_t)strtoul(v, NULL, 10);
}

// ── 分塊輸出緩衝 ──────────────────────────────────────────────────────────────
// httpd_resp_sendstr_chunk() 每呼叫一次就送出一個 TCP 分段。曲線與 Log 若每筆
// 各送一次，數百筆就是數百次往返 —— 在 WiFi 延遲下慢到讓前端以為裝置離線，
// 而且期間會一直佔住 httpd 唯一的工作執行緒，讓 /status 等其他請求全部排隊。
// 累積到接近 1KB 才送，往返次數降低約兩個數量級。
typedef struct {
    httpd_req_t *req;
    size_t       len;
    char         buf[1024];
} chunk_out_t;

static void chunk_init(chunk_out_t *co, httpd_req_t *req)
{
    co->req = req;
    co->len = 0;
}

static void chunk_flush(chunk_out_t *co)
{
    if (co->len) {
        httpd_resp_send_chunk(co->req, co->buf, co->len);
        co->len = 0;
    }
}

static void chunk_puts(chunk_out_t *co, const char *s)
{
    size_t n = strlen(s);
    if (n >= sizeof(co->buf)) {          // 單筆就超過緩衝區：先清空再直送
        chunk_flush(co);
        httpd_resp_send_chunk(co->req, s, n);
        return;
    }
    if (co->len + n > sizeof(co->buf)) chunk_flush(co);
    memcpy(co->buf + co->len, s, n);
    co->len += n;
}

// 開機後還沒對時（NTP）就記下的 trace，epoch 是 0，網頁只能顯示「開機 +…」。trace 只在 RAM、
// 一定是這次開機的，而 t_ms 與 esp_timer 同一個時基，所以對時之後可以回推：
// 現在的 epoch − (現在的開機時間 − 當時的開機時間)。讀取時才算，不改 trace_svc 裡存的值
static uint32_t trace_epoch_backfill(uint32_t epoch_s, uint32_t t_ms)
{
    if (epoch_s) return epoch_s;
    time_t now = time(NULL);
    if (now <= 1600000000) return 0;               // 同 trace_svc 的 now_epoch_s()：還沒對時
    uint32_t up_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
    return (uint32_t)now - (up_ms - t_ms) / 1000u;  // 無號相減：跨過 uint32 回捲也對
}

static void trace_emit_sessions(chunk_out_t *co)
{
    trace_session_info_t list[TRACE_MAX_SESSIONS];
    int n = trace_svc_get_sessions(list, TRACE_MAX_SESSIONS);
    char buf[160];

    chunk_puts(co, "\"sessions\":[");
    for (int i = 0; i < n; i++) {
        snprintf(buf, sizeof(buf),
                 "%s{\"id\":%lu,\"start_epoch\":%lu,\"start_uptime_ms\":%lu,"
                 "\"samples\":%lu,\"events\":%lu}",
                 i ? "," : "",
                 (unsigned long)list[i].session_id,
                 (unsigned long)trace_epoch_backfill(list[i].start_epoch_s, list[i].start_t_ms),
                 (unsigned long)list[i].start_t_ms,
                 (unsigned long)list[i].sample_count,
                 (unsigned long)list[i].event_count);
        chunk_puts(co, buf);
    }
    chunk_puts(co, "]");
}

static esp_err_t handle_get_trace(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    set_cors(req);

    if (!trace_svc_is_ready()) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"trace buffer unavailable\"}");
        return ESP_OK;
    }

    uint32_t sid = query_u32(req, "session", 0);
    if (sid == 0) sid = trace_svc_newest_session();

    uint32_t total = trace_svc_sample_count(sid);
    uint32_t limit = query_u32(req, "limit", 2000);
    if (limit == 0 || limit > 8192) limit = 8192;

    // 超過上限時等間隔抽樣，維持曲線形狀
    uint32_t step = (total > limit) ? ((total + limit - 1) / limit) : 1;

    static chunk_out_t co;   // 1KB，放 static 避免佔用 httpd 的 8KB 堆疊
    chunk_init(&co, req);

    char buf[128];
    snprintf(buf, sizeof(buf),
             "{\"ok\":true,\"session\":%lu,\"total\":%lu,\"step\":%lu,",
             (unsigned long)sid, (unsigned long)total, (unsigned long)step);
    chunk_puts(&co, buf);
    trace_emit_sessions(&co);

    chunk_puts(&co, ",\"samples\":[");
    bool first = true;
    for (uint32_t i = 0; i < total; i += step) {
        trace_sample_t s;
        if (!trace_svc_get_sample(sid, i, &s)) continue;   // 已被環形覆蓋則跳過
        snprintf(buf, sizeof(buf), "%s[%lu,%u,%u,%u,%u,%u]",
                 first ? "" : ",",
                 (unsigned long)s.t_ms,
                 (unsigned)s.voltage_01v, (unsigned)s.current_01a,
                 (unsigned)s.req_current_01a, (unsigned)s.soc, (unsigned)s.state);
        chunk_puts(&co, buf);
        first = false;
    }
    chunk_puts(&co, "]}");
    chunk_flush(&co);
    httpd_resp_sendstr_chunk(req, NULL);   // 結束 chunked 回應
    return ESP_OK;
}

static const httpd_uri_t s_uri_get_trace = {
    .uri = "/trace", .method = HTTP_GET, .handler = handle_get_trace
};

// ── GET /tracelog ─────────────────────────────────────────────────────────────
// 數值變動事件 Log。?session=<id>&limit=N（預設回傳最新的 N 筆）

static esp_err_t handle_get_tracelog(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    set_cors(req);

    if (!trace_svc_is_ready()) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"trace buffer unavailable\"}");
        return ESP_OK;
    }

    uint32_t sid = query_u32(req, "session", 0);
    if (sid == 0) sid = trace_svc_newest_session();

    uint32_t total = trace_svc_event_count(sid);
    uint32_t limit = query_u32(req, "limit", 1000);
    if (limit == 0 || limit > 6144) limit = 6144;

    uint32_t start = (total > limit) ? (total - limit) : 0;   // 取最新的 limit 筆

    static chunk_out_t co;   // 1KB，放 static 避免佔用 httpd 的 8KB 堆疊
    chunk_init(&co, req);

    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"ok\":true,\"session\":%lu,\"total\":%lu,\"from\":%lu,\"events\":[",
             (unsigned long)sid, (unsigned long)total, (unsigned long)start);
    chunk_puts(&co, buf);

    bool first = true;
    for (uint32_t i = start; i < total; i++) {
        trace_event_t e;
        if (!trace_svc_get_event(sid, i, &e)) continue;

        // JSON 字串轉義：文字由韌體自行產生，只可能出現 " 與 \，處理這兩個即可
        char esc[TRACE_LOG_TEXT_LEN * 2];
        size_t k = 0;
        for (size_t j = 0; e.text[j] && k < sizeof(esc) - 2; j++) {
            if (e.text[j] == '"' || e.text[j] == '\\') esc[k++] = '\\';
            esc[k++] = e.text[j];
        }
        esc[k] = '\0';

        snprintf(buf, sizeof(buf), "%s[%lu,%lu,\"%s\"]",
                 first ? "" : ",",
                 (unsigned long)e.t_ms, (unsigned long)trace_epoch_backfill(e.epoch_s, e.t_ms), esc);
        chunk_puts(&co, buf);
        first = false;
    }
    chunk_puts(&co, "]}");
    chunk_flush(&co);
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static const httpd_uri_t s_uri_get_tracelog = {
    .uri = "/tracelog", .method = HTTP_GET, .handler = handle_get_tracelog
};

// ── POST /notify/test ─────────────────────────────────────────────────────────

static esp_err_t handle_post_notify_test(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    if (config_svc_get()->notify_url[0] == '\0' && push_svc_count() == 0) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"notify_url not configured and no app registered\"}");
        return ESP_OK;
    }
    if (!s_connected) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no internet (AP mode or disconnected)\"}");
        return ESP_OK;
    }
    // notify_url 與 App 推播都送，跟真正的事件走同一條路
    esp_err_t err = notify_svc_broadcast("TES 充電控制器", "推播通知測試成功 ✓",
                                         "TES charge controller", "Test notification received ✓", 3);
    httpd_resp_sendstr(req, err == ESP_OK ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"send failed\"}");
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_notify_test = {
    .uri = "/notify/test", .method = HTTP_POST, .handler = handle_post_notify_test
};

// ── GET /battery、POST /battery ───────────────────────────────────────────────
// 每顆電池的充電紀錄（battery_log.h）。cur = 這輪（或上一輪）認到的電池編號；sessions 由舊到新，
// cap_ah／r_mohm 沒有 = 沒算出來；meas=false = 電流用設定值估的；warn 1 = 內阻變大、2 = 壓差變大。
// POST {"id":"…","rated_ah":36}：填額定容量，0 = 清掉

static double num_1(uint32_t v, double div) { return v / div; }

static esp_err_t handle_get_battery(httpd_req_t *req)
{
    static batt_book_t b;        // 700 bytes，理由同 /history
    char cur[BATT_ID_LEN];
    battery_log_get(&b, cur);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "cur", cur);
    cJSON *arr = cJSON_AddArrayToObject(root, "batteries");
    for (int k = 0; k < b.n_batt; k++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id",       b.batt[k].id);
        cJSON_AddNumberToObject(o, "rated_ah", num_1(b.batt[k].rated_10, 10));
        cJSON_AddNumberToObject(o, "warn",     batt_book_warn(&b, k));
        cJSON *ss = cJSON_AddArrayToObject(o, "sessions");
        for (int i = 0; i < b.n_rec; i++) {
            const batt_rec_t *r = &b.rec[i];
            if (r->batt != k) continue;
            cJSON *s = cJSON_CreateObject();
            cJSON_AddNumberToObject(s, "start_epoch", r->start_epoch);
            cJSON_AddNumberToObject(s, "soc0",   r->soc0);
            cJSON_AddNumberToObject(s, "soc1",   r->soc1);
            cJSON_AddNumberToObject(s, "ah",     num_1(r->ah_100, 100));
            if (r->cap_10)    cJSON_AddNumberToObject(s, "cap_ah", num_1(r->cap_10, 10));
            if (r->rcell_100) cJSON_AddNumberToObject(s, "r_mohm", num_1(r->rcell_100, 100));
            cJSON_AddNumberToObject(s, "dv_mv",  r->dv_max);
            cJSON_AddNumberToObject(s, "dv_soc", r->dv_soc);
            cJSON_AddNumberToObject(s, "temp",   r->temp_max);
            cJSON_AddBoolToObject  (s, "meas",   (r->flags & BATT_F_MEASURED) != 0);
            cJSON_AddBoolToObject  (s, "approx", (r->flags & BATT_F_APPROX) != 0);
            cJSON_AddItemToArray(ss, s);
        }
        cJSON_AddItemToArray(arr, o);
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    if (!json) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json alloc");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, json);
    free(json);
    return ESP_OK;
}

static const httpd_uri_t s_uri_get_battery = {
    .uri = "/battery", .method = HTTP_GET, .handler = handle_get_battery
};

static esp_err_t handle_post_battery(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    char buf[96];
    int len = req->content_len < sizeof(buf) - 1 ? (int)req->content_len : (int)sizeof(buf) - 1;
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body"); return ESP_FAIL; }
        got += r;
    }
    buf[got] = '\0';
    cJSON *in = cJSON_Parse(buf);
    const cJSON *id = in ? cJSON_GetObjectItem(in, "id") : NULL;
    const cJSON *ah = in ? cJSON_GetObjectItem(in, "rated_ah") : NULL;
    bool ok = cJSON_IsString(id) && batt_id_ok(id->valuestring) && cJSON_IsNumber(ah) &&
              (ah->valuedouble == 0 || (ah->valuedouble >= 1 && ah->valuedouble <= 500));
    bool saved = ok && battery_log_set_rated(id->valuestring, (uint16_t)(ah->valuedouble * 10 + 0.5));
    cJSON_Delete(in);
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    if (!saved) httpd_resp_set_status(req, ok ? "500 Internal Server Error" : "400 Bad Request");
    httpd_resp_sendstr(req, saved ? "{\"ok\":true}" : ok ? "{\"ok\":false,\"error\":\"save failed\"}"
                                                       : "{\"ok\":false,\"error\":\"need id and rated_ah 1-500 (0 = clear)\"}");
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_battery = {
    .uri = "/battery", .method = HTTP_POST, .handler = handle_post_battery
};

// ── POST /push、GET /push ─────────────────────────────────────────────────────
// 手機 App 管理推播：
//   {"op":"add","token":"ExponentPushToken[...]","name":"Galaxy S26 Ultra","lang":"en"}
//                                                                          登記這支（已登記就只更新名稱與語言）
//   {"op":"remove","token":"..."}                                           取消這支
//   {"op":"remove_slot","slot":2}                                           移除別支（App 不知道別人的完整 token）
// 最多 PUSH_MAX_TOKENS 支手機。GET /push 列出名稱、登記時間、token 最後 6 碼，不給完整 token。

static esp_err_t handle_post_push(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    char buf[192];
    int len = req->content_len < sizeof(buf) - 1 ? (int)req->content_len : (int)sizeof(buf) - 1;
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body"); return ESP_FAIL; }
        got += r;
    }
    buf[got] = '\0';

    cJSON *in = cJSON_Parse(buf);
    const cJSON *op  = in ? cJSON_GetObjectItem(in, "op") : NULL;
    const cJSON *tok = in ? cJSON_GetObjectItem(in, "token") : NULL;
    const cJSON *nm  = in ? cJSON_GetObjectItem(in, "name") : NULL;
    const cJSON *sl  = in ? cJSON_GetObjectItem(in, "slot") : NULL;
    const cJSON *lg  = in ? cJSON_GetObjectItem(in, "lang") : NULL;
    // "lang":"en"／"zh"：這支手機的通知語言（App 2026-10-17 起帶）。沒帶就不改，新登記的當中文
    int lang = !cJSON_IsString(lg) ? PUSH_LANG_KEEP
             : strcmp(lg->valuestring, "en") == 0 ? PUSH_LANG_EN : PUSH_LANG_ZH;
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (cJSON_IsString(op)) {
        if (strcmp(op->valuestring, "add") == 0 && cJSON_IsString(tok)) {
            err = push_svc_add(tok->valuestring, cJSON_IsString(nm) ? nm->valuestring : NULL, lang);
        } else if (strcmp(op->valuestring, "remove") == 0 && cJSON_IsString(tok)) {
            err = push_svc_remove(tok->valuestring);
        } else if (strcmp(op->valuestring, "remove_slot") == 0 && cJSON_IsNumber(sl)) {
            err = push_svc_remove_slot(sl->valueint);
        }
    }
    cJSON_Delete(in);

    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    // 取消一個本來就沒登記的 token 也算成功：App 只想確定「之後不會再收到」
    if (err == ESP_OK || err == ESP_ERR_NOT_FOUND) {
        char out[32];
        snprintf(out, sizeof out, "{\"ok\":true,\"count\":%d}", push_svc_count());
        httpd_resp_sendstr(req, out);
    } else if (err == ESP_ERR_NO_MEM) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"too many phones registered\"}");
    } else {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"need op add|remove with an Expo push token, or remove_slot with slot\"}");
    }
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_push = {
    .uri = "/push", .method = HTTP_POST, .handler = handle_post_push
};

static esp_err_t handle_get_push(httpd_req_t *req)
{
    push_phone_info_t list[PUSH_MAX_TOKENS];
    int n = push_svc_list(list);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "max", PUSH_MAX_TOKENS);
    cJSON *arr = cJSON_AddArrayToObject(root, "phones");
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "slot",  list[i].slot);
        cJSON_AddStringToObject(o, "name",  list[i].name);
        cJSON_AddNumberToObject(o, "added", list[i].added);
        cJSON_AddStringToObject(o, "tail",  list[i].tail);
        cJSON_AddStringToObject(o, "lang",  list[i].lang == PUSH_LANG_EN ? "en" : "zh");
        cJSON_AddItemToArray(arr, o);
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    set_cors(req);
    if (!json) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json alloc");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, json);
    free(json);
    return ESP_OK;
}

static const httpd_uri_t s_uri_get_push = {
    .uri = "/push", .method = HTTP_GET, .handler = handle_get_push
};

// ── POST /reboot ──────────────────────────────────────────────────────────────
// 使用者在網頁按「重新啟動」。充電流程中拒絕（409），理由見 restart_svc.h。
// 延遲 500 ms 才重啟，讓這個回應送得出去。

static esp_err_t handle_post_reboot(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    if (!restart_svc_request(500, "web")) {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"charging — stop first\"}");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_reboot = {
    .uri = "/reboot", .method = HTTP_POST, .handler = handle_post_reboot
};

// ── POST /ota/rollback ────────────────────────────────────────────────────────
// 回到另一個分區裡的上一版（2026-10-28）。充電流程中、更新中、沒有上一版、上一版不認得這塊板子 → 409
// 附原因。成功就回 ok，1.5 s 後重新啟動（ota_svc_rollback）

static esp_err_t send_json(httpd_req_t *req, cJSON *root, const char *status);

static esp_err_t handle_post_ota_rollback(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    char why[96] = "";
    if (ota_svc_rollback(why, sizeof why) != ESP_OK) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", false);
        cJSON_AddStringToObject(o, "error", why);
        return send_json(req, o, "409 Conflict");
    }
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_ota_rollback = {
    .uri = "/ota/rollback", .method = HTTP_POST, .handler = handle_post_ota_rollback
};

// ── POST /psu/pair ────────────────────────────────────────────────────────────

static esp_err_t handle_post_psu_pair(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    if (config_svc_get()->psu_transport != PSU_TRANSPORT_ESPNOW) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"psu_transport is not ESP-NOW\"}");
        return ESP_OK;
    }
    // 充電流程中不配對：X25519 在 task_hal_poll 裡要算幾十 ms，而且配對期間
    // START/STOP 被拿去當確認／取消
    if (charger_is_busy()) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"charging — stop first\"}");
        return ESP_OK;
    }
    psu_driver_start_pairing(NULL);   // callback 在 psu_driver_set_transport() 時已由 main.c 登錄
    httpd_resp_sendstr(req, "{\"ok\":true,\"message\":\"pairing started — put the PSU in pairing mode\"}");
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_psu_pair = {
    .uri = "/psu/pair", .method = HTTP_POST, .handler = handle_post_psu_pair
};

// POST /psu/pair/confirm  {"accept":true|false}
// 使用者看了兩邊的配對碼：相同就確認，不同（或想放棄）就取消。
// 跟 OLED 上按 START／STOP 效果相同。
static esp_err_t handle_post_psu_pair_confirm(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    char buf[48];
    int len = req->content_len < sizeof(buf) - 1 ? (int)req->content_len : (int)sizeof(buf) - 1;
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body"); return ESP_FAIL; }
        got += r;
    }
    buf[got] = '\0';
    cJSON *in = cJSON_Parse(buf);
    const cJSON *a = in ? cJSON_GetObjectItem(in, "accept") : NULL;
    bool ok = cJSON_IsBool(a);
    if (ok) psu_driver_pair_user(cJSON_IsTrue(a));
    cJSON_Delete(in);
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    httpd_resp_sendstr(req, ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"need accept:true|false\"}");
    return ESP_OK;
}

static const httpd_uri_t s_uri_post_psu_pair_confirm = {
    .uri = "/psu/pair/confirm", .method = HTTP_POST, .handler = handle_post_psu_pair_confirm
};

// ── GET / POST /psu/ble（藍牙電源控制板，2026-12-26）────────────────────────────
// 裝置用 14 位十六進位的 id 指定（位址類型＋位址）。密碼只寫入 NVS：不寫 log、任何回應都不帶。

static void ble_id(const uint8_t a[7], char out[15])
{
    for (int i = 0; i < 7; i++) snprintf(out + i * 2, 3, "%02x", a[i]);
}

static bool ble_id_parse(const char *s, uint8_t a[7])
{
    if (!s || strlen(s) != 14 || strspn(s, "0123456789abcdef") != 14) return false;
    for (int i = 0; i < 7; i++) {
        char h[3] = { s[i * 2], s[i * 2 + 1], 0 };
        a[i] = (uint8_t)strtoul(h, NULL, 16);
    }
    return true;
}

static esp_err_t handle_get_psu_ble(httpd_req_t *req)
{
    const charger_config_t *cfg = config_svc_get();
    psu_ble_info_t i = psu_ble_get();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject  (o, "running",   i.running);      // false = 要先選藍牙、儲存、重開機
    cJSON_AddBoolToObject  (o, "selected",  cfg->ble_set);
    cJSON_AddStringToObject(o, "name",      cfg->ble_name);
    cJSON_AddBoolToObject  (o, "control",   cfg->ble_control);
    cJSON_AddBoolToObject  (o, "own_12v",   cfg->ble_own12v);
    cJSON_AddNumberToObject(o, "outlet_a",  cfg->ble_outlet_da / 10.0);
    cJSON_AddNumberToObject(o, "outlet110_a", cfg->ble_outlet110_da / 10.0);   // 0 = 沒另外設定（最高 16 A）
    cJSON_AddBoolToObject  (o, "scanning",  i.scanning);
    cJSON_AddNumberToObject(o, "state",     i.state);        // psu_ble_state_t
    cJSON_AddNumberToObject(o, "err",       i.err);          // ccb_err_t
    cJSON_AddBoolToObject  (o, "ready",     i.ready);
    cJSON_AddBoolToObject  (o, "target_ok", i.target_ok);
    cJSON_AddBoolToObject  (o, "testing",   i.testing);
    cJSON_AddNumberToObject(o, "rssi",      i.rssi);
    cJSON_AddNumberToObject(o, "conns",     i.n_conn);
    cJSON_AddNumberToObject(o, "writes",    i.n_writes);
    if (i.ready) {
        cJSON_AddNumberToObject(o, "v",      i.d.v);
        cJSON_AddNumberToObject(o, "a",      i.d.a);
        cJSON_AddNumberToObject(o, "temp_c", i.d.temp_c);
        cJSON_AddNumberToObject(o, "in_v",   i.d.in_v);
        cJSON_AddNumberToObject(o, "in_a",   i.d.in_a);
        cJSON_AddBoolToObject  (o, "output_off", ccb_output_off(i.d.board_state));
        psu_status_t ps = psu_driver_get_status();
        cJSON_AddNumberToObject(o, "outlet_use_a", ps.ac_ilim_da / 10.0);   // 現在的插座（110／220 V）用的上限，0 = 不限
        cJSON_AddNumberToObject(o, "pmax_w", ps.pmax_w);                    // 0 = 不限
        cJSON_AddStringToObject(o, "board",  ccb_state_text(i.d.board_state));
    }
    if (i.d.info_known) cJSON_AddNumberToObject(o, "fw", i.d.fw_x100 / 100.0);
    if (i.d.settings_known) {
        cJSON_AddNumberToObject(o, "set_v", i.d.set_v_cv / 100.0);
        cJSON_AddNumberToObject(o, "set_a", i.d.set_i_ca / 100.0);
        cJSON_AddNumberToObject(o, "board_w", i.d.p_limit_w);    // 控制板上的最大功率，只讀
        cJSON_AddNumberToObject(o, "v_min", i.d.v_min_cv / 100.0);
        cJSON_AddNumberToObject(o, "v_max", i.d.v_max_cv / 100.0);
        cJSON_AddNumberToObject(o, "a_min", ccb_quantize_i(&i.d, 0) / 100.0);
        cJSON_AddNumberToObject(o, "a_max", i.d.i_max_ca / 100.0);
    }
    psu_ble_found_t f[PSU_BLE_FOUND_MAX];
    int n = psu_ble_found(f, PSU_BLE_FOUND_MAX);
    cJSON *l = cJSON_AddArrayToObject(o, "found");
    for (int k = 0; k < n; k++) {
        char id[15];
        ble_id(f[k].addr, id);
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "id",   id);
        cJSON_AddStringToObject(e, "name", f[k].name);
        cJSON_AddNumberToObject(e, "rssi", f[k].rssi);
        cJSON_AddItemToArray(l, e);
    }
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!s) { httpd_resp_send_500(req); return ESP_FAIL; }
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    httpd_resp_sendstr(req, s);
    free(s);
    return ESP_OK;
}

extern volatile float g_adc_cp_voltage;

// 回傳錯誤說明；NULL = 成功
static const char *psu_ble_action(const cJSON *in)
{
    const char *act = cJSON_GetStringValue(cJSON_GetObjectItem(in, "action"));
    if (!act) return "need action";
    if (config_svc_get()->psu_transport != PSU_TRANSPORT_BLE || !psu_ble_get().running)
        return "psu_transport is not Bluetooth (save and reboot first)";
    if (!strcmp(act, "test_end")) { psu_ble_test_end(); return NULL; }
    if (!strcmp(act, "reconnect")) { psu_ble_reconnect(); return NULL; }   // 充電中也可以：結果是照斷線保護停止
    if (charger_is_busy()) return "charging — stop first";

    if (!strcmp(act, "scan")) { psu_ble_scan(); return NULL; }
    if (!strcmp(act, "forget")) {
        if (config_svc_set_ble(NULL, NULL, NULL) != ESP_OK) return "save failed";
        psu_driver_set_ble_control(false);
        psu_ble_select(NULL, NULL);
        return NULL;
    }
    if (!strcmp(act, "select")) {
        uint8_t addr[7];
        const char *pass = cJSON_GetStringValue(cJSON_GetObjectItem(in, "pass"));
        if (!ble_id_parse(cJSON_GetStringValue(cJSON_GetObjectItem(in, "id")), addr)) return "bad id";
        // 空白可以：有些控制板沒有設密碼，讓控制板自己決定收不收
        if (!pass || strlen(pass) > CCB_PASS_MAX) return "bad password";
        // 只收掃描到的：名稱已經在那裡檢查過是支援的型號
        psu_ble_found_t f[PSU_BLE_FOUND_MAX];
        int n = psu_ble_found(f, PSU_BLE_FOUND_MAX), k = 0;
        while (k < n && memcmp(f[k].addr, addr, 7) != 0) k++;
        if (k == n) return "device not in the scan list";
        if (config_svc_set_ble(addr, f[k].name, pass) != ESP_OK) return "save failed";
        psu_driver_set_ble_control(false);
        psu_ble_select(addr, pass);
        return NULL;
    }
    if (!strcmp(act, "control")) {
        const cJSON *on = cJSON_GetObjectItem(in, "on");
        if (!cJSON_IsBool(on)) return "need on:true|false";
        if (cJSON_IsTrue(on) && !config_svc_get()->ble_set) return "no device selected";
        if (config_svc_set_ble_control(cJSON_IsTrue(on)) != ESP_OK) return "save failed";
        psu_driver_set_ble_control(cJSON_IsTrue(on));
        return NULL;
    }
    if (!strcmp(act, "own_12v")) {
        const cJSON *on = cJSON_GetObjectItem(in, "on");
        if (!cJSON_IsBool(on)) return "need on:true|false";
        return config_svc_set_ble_own12v(cJSON_IsTrue(on)) == ESP_OK ? NULL : "save failed";
    }
    if (!strcmp(act, "power")) {
        const cJSON *on = cJSON_GetObjectItem(in, "on");
        if (!cJSON_IsBool(on)) return "need on:true|false";
        if (!psu_ble_get().ready) return "supply not ready";
        // 控制器的 12 V 從同一條輸出降壓而來時，關輸出 = 自己斷電，也就沒辦法再用藍牙打開
        if (!cJSON_IsTrue(on) && !config_svc_get()->ble_own12v) return "controller is powered by this supply";
        if (g_adc_cp_voltage > 1.0f) return "unplug the vehicle first";
        psu_ble_power(cJSON_IsTrue(on));
        return NULL;
    }
    bool o110 = !strcmp(act, "outlet110");   // 0 = 回到預設（最高 16 A）
    if (o110 || !strcmp(act, "outlet")) {
        const cJSON *a = cJSON_GetObjectItem(in, "a");
        if (!cJSON_IsNumber(a) || !(a->valuedouble == 0 || (a->valuedouble >= 5 && a->valuedouble <= 63))) return "outlet out of range";
        uint16_t da = (uint16_t)(a->valuedouble * 10.0 + 0.5);
        if ((o110 ? config_svc_set_ble_outlet110(da) : config_svc_set_ble_outlet(da)) != ESP_OK) return "save failed";
        if (o110) psu_driver_set_ble_outlet110(da);
        else      psu_driver_set_ble_outlet(da);
        return NULL;
    }
    if (!strcmp(act, "test")) {
        const cJSON *v = cJSON_GetObjectItem(in, "v"), *a = cJSON_GetObjectItem(in, "a");
        psu_ble_info_t i = psu_ble_get();
        if (!cJSON_IsNumber(v) || !cJSON_IsNumber(a)) return "need v and a";
        if (!i.ready || !i.d.settings_known) return "supply not ready";
        if (g_adc_cp_voltage > 1.0f) return "unplug the vehicle first";
        if (!(v->valuedouble * 100.0 >= i.d.v_min_cv && v->valuedouble * 100.0 <= i.d.v_max_cv)) return "voltage out of range";
        if (!(a->valuedouble * 100.0 >= ccb_quantize_i(&i.d, 0) && a->valuedouble * 100.0 <= i.d.i_max_ca))
            return "current out of range";
        psu_ble_test((float)v->valuedouble, (float)a->valuedouble);
        return NULL;
    }
    return "unknown action";
}

static esp_err_t handle_post_psu_ble(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;
    char buf[256];
    if (req->content_len >= sizeof buf) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body"); return ESP_FAIL; }
    int got = 0;
    while (got < (int)req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body"); return ESP_FAIL; }
        got += r;
    }
    buf[got] = '\0';
    cJSON *in = cJSON_Parse(buf);
    memset(buf, 0, sizeof buf);              // 可能有密碼
    const char *err = in ? psu_ble_action(in) : "bad JSON";
    cJSON_Delete(in);
    char out[96];
    if (err) snprintf(out, sizeof out, "{\"ok\":false,\"error\":\"%s\"}", err);
    httpd_resp_set_type(req, "application/json");
    set_cors(req);
    httpd_resp_sendstr(req, err ? out : "{\"ok\":true}");
    return ESP_OK;
}

static const httpd_uri_t s_uri_get_psu_ble = {
    .uri = "/psu/ble", .method = HTTP_GET, .handler = handle_get_psu_ble
};
static const httpd_uri_t s_uri_post_psu_ble = {
    .uri = "/psu/ble", .method = HTTP_POST, .handler = handle_post_psu_ble
};

// 配對進度（/status 與 /hw.json 共用）
static void psu_pair_json(cJSON *root)
{
    psu_pair_info_t p = psu_driver_pair_info();
    psu_status_t    s = psu_driver_get_status();
    cJSON *o = cJSON_AddObjectToObject(root, "psu_pair");
    cJSON_AddNumberToObject(o, "state",    p.state);      // psu_pair_state_t
    cJSON_AddNumberToObject(o, "fail",     p.fail);       // psu_pair_fail_t
    cJSON_AddBoolToObject  (o, "busy",     psu_driver_is_pairing());
    if (p.state == 3 /* CONFIRM */ || p.state == 4 /* DONE */) {
        char code[8];
        snprintf(code, sizeof code, "%06lu", (unsigned long)p.code);
        cJSON_AddStringToObject(o, "code", code);
    }
    cJSON_AddBoolToObject  (o, "local_ok", p.local_ok);
    cJSON_AddBoolToObject  (o, "peer_ok",  p.peer_ok);
    cJSON_AddBoolToObject  (o, "legacy",   p.legacy_seen);
    cJSON_AddNumberToObject(o, "age_ms",   p.age_ms);
    cJSON_AddBoolToObject  (o, "link_auth",    s.link_auth);
    cJSON_AddBoolToObject  (o, "needs_repair", s.needs_repair);
    cJSON_AddNumberToObject(o, "auth_rejects", s.auth_rejects);
}

// ── GET /mqtt/link ────────────────────────────────────────────────────────────
// Returns the Cloud PWA URL pre-filled with broker hostname, WS port, and topic.
// WS port mapping: HiveMQ→8000, Mosquitto→8080, others→8083 (EMQX default).

static void extract_broker_host(const char *uri, char *host, size_t len)
{
    // Strip scheme: "mqtt://user:pass@host:port" → "host"
    const char *p = strstr(uri, "://");
    p = p ? p + 3 : uri;
    // Skip user:pass@ if present
    const char *at = strchr(p, '@');
    if (at && (!strchr(p, ':') || strchr(p, ':') > at)) p = at + 1;
    const char *end = strchr(p, ':');
    if (!end) end = strchr(p, '/');
    if (!end) end = p + strlen(p);
    size_t n = (size_t)(end - p) < len - 1 ? (size_t)(end - p) : len - 1;
    memcpy(host, p, n);
    host[n] = '\0';
}

/*
 * Cloud PWA 用的 WebSocket over TLS 埠。PWA 放在 GitHub Pages（HTTPS），瀏覽器擋 HTTPS 頁面裡的
 * 明文 ws://，所以只能用 wss —— 以前回的 8000／8080／8083 都是明文埠，連公開 broker 也連不上。
 * 2026-10-14：HiveMQ Cloud 的免費方案停止新申請，App 改推 EMQX Cloud Serverless（只開 8883／8084）。
 */
static uint16_t broker_ws_port(const char *host)
{
    if (strstr(host, "hivemq"))        return 8884;   /* HiveMQ Cloud、broker.hivemq.com */
    if (strstr(host, "mosquitto.org")) return 8081;   /* test.mosquitto.org */
    return 8084;                                      /* EMQX Cloud（*.emqxsl.com）、broker.emqx.io */
}

static esp_err_t handle_get_mqtt_link(httpd_req_t *req)
{
    const charger_config_t *cfg = config_svc_get();
    httpd_resp_set_type(req, "application/json");
    set_cors(req);

    if (cfg->mqtt_broker_url[0] == '\0') {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"mqtt_broker_url not configured\"}");
        return ESP_OK;
    }

    char host[128];
    extract_broker_host(cfg->mqtt_broker_url, host, sizeof(host));
    uint16_t ws_port = broker_ws_port(host);

    // URL-encode topic prefix (encode '/' as %2F for query param safety)
    char topic_enc[128] = {0};
    const char *src = cfg->mqtt_topic_prefix;
    size_t ti = 0;
    while (*src && ti < sizeof(topic_enc) - 4) {
        if (*src == '/') {
            topic_enc[ti++] = '%';
            topic_enc[ti++] = '2';
            topic_enc[ti++] = 'F';
        } else {
            topic_enc[ti++] = *src;
        }
        src++;
    }

    char url[384];
    snprintf(url, sizeof(url),
             "https://a950523a.github.io/TES-Taiwan-Electric-Scooter-Charging-Controller"
             "/monitor.html#b=%s&p=%u&t=%s",
             host, (unsigned)ws_port, topic_enc);

    char resp[420];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"url\":\"%s\"}", url);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

static const httpd_uri_t s_uri_get_mqtt_link = {
    .uri = "/mqtt/link", .method = HTTP_GET, .handler = handle_get_mqtt_link
};

// ── 硬體狀態頁：GET /hw、GET /hw.json、POST /hw/test ───────────────────────────
//
// /hw.json 是給 /hw 每 0.5 秒輪詢的，刻意跟 /status 分開：/status 已經 1.5 KB 以上，
// 這裡只放「腳位與硬體」—— 輸出腳實際電位、按鈕、ADC 原始讀值、PSU 連線、CAN
// 控制器、系統資源。/control 有「載入一兩次後吞吐量崩掉」的未解問題（CLAUDE.md
// Known Technical Debt），所以這頁要小、要能獨立運作。

// main 擁有這些（同 display_svc 的 extern 慣例）
extern volatile float    g_adc_cp_voltage;
extern volatile float    g_adc_output_voltage;
extern volatile uint8_t  g_btn_stable;
extern atomic_uint       g_btn_latch;
extern atomic_bool       g_emergency_stop;
extern bool g_task_stack_info(int i, const char **name, int *free_bytes);

// ESP32-S3 內建溫度感測器量的是**晶片溫度**，不是外殼內的氣溫 —— 開著 WiFi 時
// 通常比環境高 10–20 °C。用來看趨勢，也用來追 CLAUDE.md 記的「R8 模組只耐
// 65 °C 環境溫度」問題。量測範圍選 20–100 °C（誤差 < 2 °C）：關心的是高溫端，
// −10–80 °C 那一檔在晶片最熱時會飽和。
static temperature_sensor_handle_t s_tsens;
static bool s_tsens_ok;

static void tsens_init_once(void)
{
    static bool tried;          // 只有 httpd 的單一 worker 會呼叫，不需要鎖
    if (tried) return;
    tried = true;
    temperature_sensor_config_t c = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
    if (temperature_sensor_install(&c, &s_tsens) == ESP_OK &&
        temperature_sensor_enable(s_tsens) == ESP_OK) {
        s_tsens_ok = true;
    } else {
        ESP_LOGW(TAG, "temperature sensor unavailable");
    }
}

static const char *reset_reason_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "poweron";
    case ESP_RST_EXT:       return "ext";
    case ESP_RST_SW:        return "sw";        // esp_restart()：OTA、設定後重開
    case ESP_RST_PANIC:     return "panic";     // 當機
    case ESP_RST_INT_WDT:   return "int_wdt";
    case ESP_RST_TASK_WDT:  return "task_wdt";
    case ESP_RST_WDT:       return "wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT:  return "brownout";  // 電源掉壓
    case ESP_RST_SDIO:      return "sdio";
    case ESP_RST_USB:       return "usb";
    case ESP_RST_JTAG:      return "jtag";
    default:                return "unknown";
    }
}

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

// ── lwIP TCP 連線快照 ─────────────────────────────────────────────────────────
// 為了查 CLAUDE.md「/control 載入一兩次後吞吐量崩掉」：兩個假設，一個是內部 RAM
// 不足拖住 WiFi 傳送緩衝，一個是 TCP PCB 卡在 TIME_WAIT（TCP_MSL=60s 與「約 60 秒
// 恢復」吻合）。這裡把每條連線的狀態、佇列、壅塞視窗、重傳次數攤開：
//   - 崩的時候大傳輸那條 nrtx 一直漲、rto 拉長、cwnd 縮小 → 封包送不出去（假設 1）
//   - TIME_WAIT 堆滿、新連線開不起來 → TCP 資源（假設 2）
//
// 本專案沒開 LWIP_TCPIP_CORE_LOCKING，PCB 串列只能在 tcpip 執行緒裡走訪，
// 所以用 tcpip_api_call() 把 tcp_snap_fn 丟過去同步執行。只複製數字，
// 字串格式化回到 httpd 執行緒再做。
#define TCP_SNAP_MAX 20

typedef struct {
    uint8_t   state;       // enum tcp_state
    uint8_t   nrtx;        // 目前這個分段的重傳次數
    uint16_t  lport, rport;
    ip_addr_t rip;
    uint16_t  queuelen;    // 送出佇列的 pbuf 數（上限 TCP_SND_QUEUELEN）
    uint16_t  snd_buf;     // 還能寫進去的位元組
    uint32_t  cwnd;        // 壅塞視窗
    uint32_t  rto_ms;      // 重傳逾時
    uint32_t  idle_ms;     // 距離上次活動（TIME_WAIT 則為進入後經過多久）
} tcp_conn_t;

typedef struct {
    struct tcpip_api_call_data call;   // 必須是第一個成員
    int        n_active, n_tw, n_listen, n;
    tcp_conn_t c[TCP_SNAP_MAX];
} tcp_snap_t;

static void tcp_snap_add(tcp_snap_t *s, const struct tcp_pcb *p)
{
    if (s->n >= TCP_SNAP_MAX) return;
    tcp_conn_t *c = &s->c[s->n++];
    c->state    = (uint8_t)p->state;
    c->nrtx     = p->nrtx;
    c->lport    = p->local_port;
    c->rport    = p->remote_port;
    ip_addr_copy(c->rip, p->remote_ip);
    c->queuelen = p->snd_queuelen;
    c->snd_buf  = p->snd_buf;
    c->cwnd     = p->cwnd;
    c->rto_ms   = (uint32_t)(p->rto > 0 ? p->rto : 0) * TCP_SLOW_INTERVAL;
    c->idle_ms  = (tcp_ticks - p->tmr) * TCP_SLOW_INTERVAL;
}

static err_t tcp_snap_fn(struct tcpip_api_call_data *d)
{
    tcp_snap_t *s = (tcp_snap_t *)d;
    for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next) { s->n_active++; tcp_snap_add(s, p); }
    for (struct tcp_pcb *p = tcp_tw_pcbs;     p; p = p->next) { s->n_tw++;     tcp_snap_add(s, p); }
    for (struct tcp_pcb_listen *l = tcp_listen_pcbs.listen_pcbs; l; l = l->next) s->n_listen++;
    return ERR_OK;
}

static void tcp_json(cJSON *root)
{
    // 約 800 bytes —— 放 static 免得吃 httpd 的堆疊；只有 httpd 單一 worker 會進來
    static tcp_snap_t s;
    memset(&s, 0, sizeof(s));
    if (tcpip_api_call(tcp_snap_fn, &s.call) != ERR_OK) return;

    cJSON *o = cJSON_AddObjectToObject(root, "tcp");
    cJSON_AddNumberToObject(o, "active", s.n_active);
    cJSON_AddNumberToObject(o, "tw",     s.n_tw);
    cJSON_AddNumberToObject(o, "listen", s.n_listen);
    cJSON_AddNumberToObject(o, "max",    MEMP_NUM_TCP_PCB);     // CONFIG_LWIP_MAX_ACTIVE_TCP
    {
        size_t n = CONFIG_LWIP_MAX_SOCKETS;
        int    fds[CONFIG_LWIP_MAX_SOCKETS];
        if (s_server && httpd_get_client_list(s_server, &n, fds) == ESP_OK)
            cJSON_AddNumberToObject(o, "httpd", (double)n);
        cJSON_AddNumberToObject(o, "httpd_max", s_httpd_max_sockets);
    }
    cJSON *arr = cJSON_AddArrayToObject(o, "conns");
    for (int i = 0; i < s.n; i++) {
        const tcp_conn_t *c = &s.c[i];
        char ip[IPADDR_STRLEN_MAX];
        ipaddr_ntoa_r(&c->rip, ip, sizeof(ip));
        cJSON *r = cJSON_CreateArray();
        cJSON_AddItemToArray(r, cJSON_CreateNumber(c->state));
        cJSON_AddItemToArray(r, cJSON_CreateString(ip));
        cJSON_AddItemToArray(r, cJSON_CreateNumber(c->rport));
        cJSON_AddItemToArray(r, cJSON_CreateNumber(c->lport));
        cJSON_AddItemToArray(r, cJSON_CreateNumber(c->queuelen));
        cJSON_AddItemToArray(r, cJSON_CreateNumber(c->snd_buf));
        cJSON_AddItemToArray(r, cJSON_CreateNumber(c->cwnd));
        cJSON_AddItemToArray(r, cJSON_CreateNumber(c->nrtx));
        cJSON_AddItemToArray(r, cJSON_CreateNumber(c->rto_ms));
        cJSON_AddItemToArray(r, cJSON_CreateNumber(c->idle_ms));
        cJSON_AddItemToArray(arr, r);
    }
}

static cJSON *hwtest_json(cJSON *parent, const char *key)
{
    hwtest_status_t t = hwtest_svc_status(now_ms());
    cJSON *o = cJSON_AddObjectToObject(parent, key);
    cJSON_AddBoolToObject  (o, "active",   t.active);
    cJSON_AddNumberToObject(o, "mask",     t.mask);
    cJSON_AddNumberToObject(o, "lease_ms", t.lease_left_ms);
    cJSON_AddNumberToObject(o, "owner",    t.owner);
    cJSON_AddStringToObject(o, "block",    hwtest_block_name(t.block));
    cJSON_AddStringToObject(o, "last_end", hwtest_block_name(t.last_end));
    return o;
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root, const char *status)
{
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (status) httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    set_cors(req);
    if (!json) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json alloc");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, json);
    free(json);
    return ESP_OK;
}

static esp_err_t handle_get_hw_page(httpd_req_t *req) { return send_asset(req, &web_hw, UI_CACHE_CONTROL); }

static const httpd_uri_t s_uri_get_hw_page = {
    .uri = "/hw", .method = HTTP_GET, .handler = handle_get_hw_page
};

// GET /hw/board.svg —— /hw 頁面的電路板圖，依硬體決定給哪一張（2026-10-05）：
//   出廠資料有效（原廠生產的 V1.3 起）→ 完整的生產板圖，從出廠資料讀，不在公開韌體裡
//   V1.1／V1.2（AIN3 接地，級數 0）   → 舊版底圖 hw_board_base.svg：這兩版的擺放
//                                        早已公開，現場的都是原廠板，一律當原廠
//   其他（V1.3 起但沒有有效出廠資料、或認不出版本）→ 404，頁面只顯示數值
// 圖由私有硬體 repo 的 tools/make_hw_board_svg.py 產生。
static esp_err_t handle_get_hw_board(httpd_req_t *req)
{
    const factory_info_t *fi = factory_svc_get();
    if (fi->state != FACTORY_VALID && adc_driver_board()->level == 0)
        return send_asset(req, &web_board_base, UI_CACHE_CONTROL);
    httpd_resp_set_hdr(req, "Cache-Control", UI_CACHE_CONTROL);
    if (fi->state == FACTORY_VALID) {
        httpd_resp_set_type(req, "image/svg+xml");
        httpd_resp_set_hdr(req, "Content-Encoding", "gzip");   // 出廠時就是 gzip 存的
        char buf[1024];
        for (size_t off = 0; off < fi->drawing_len; ) {
            size_t n = fi->drawing_len - off < sizeof buf ? fi->drawing_len - off : sizeof buf;
            if (factory_svc_read_drawing(off, buf, n) != ESP_OK ||
                httpd_resp_send_chunk(req, buf, n) != ESP_OK) {
                httpd_resp_send_chunk(req, NULL, 0);
                return ESP_FAIL;
            }
            off += n;
        }
        return httpd_resp_send_chunk(req, NULL, 0);
    }
    httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "board drawing is shown on factory-provisioned hardware only");
}

static const httpd_uri_t s_uri_get_hw_board = {
    .uri = "/hw/board.svg", .method = HTTP_GET, .handler = handle_get_hw_board
};

static esp_err_t handle_get_hw_json(httpd_req_t *req)
{
    tes_snapshot_t snap;
    if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(10)) != pdTRUE) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "snapshot busy");
        return ESP_FAIL;
    }
    snap = g_snapshot;
    xSemaphoreGive(g_snapshot_mutex);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "state",   state_name(snap.state));
    cJSON_AddNumberToObject(root, "up_s",    (double)(esp_timer_get_time() / 1000000));
    cJSON_AddStringToObject(root, "reset",   reset_reason_name(esp_reset_reason()));
    hal_i2c_stats_t is = hal_i2c_stats();
    cJSON_AddNumberToObject(root, "i2c_err", is.errors);
    cJSON_AddNumberToObject(root, "i2c_max_ms",  is.max_ms);
    const crash_rec_t *cr = crash_rec_get();
    if (cr) {
        cJSON *o = cJSON_AddObjectToObject(root, "crash");
        cJSON_AddStringToObject(o, "reason", cr->reason);
        cJSON_AddNumberToObject(o, "core",   cr->core);
        cJSON_AddNumberToObject(o, "up_ms",  cr->uptime_ms);
        cJSON_AddNumberToObject(o, "intr",   cr->intr);
        cJSON_AddNumberToObject(o, "inten",  cr->inten);
        cJSON_AddNumberToObject(o, "i2c_clk", cr->i2c_clk);
        cJSON_AddNumberToObject(o, "i2c_raw", cr->i2c_raw);
        cJSON_AddNumberToObject(o, "i2c_ena", cr->i2c_ena);
        for (int c = 0; c < 2; c++) {
            char bt[CRASH_REC_DEPTH * 9 + 1];
            int  k = 0;
            bt[0] = '\0';
            for (int i = 0; i < cr->n[c]; i++) k += snprintf(bt + k, sizeof bt - k, "%08lx ", (unsigned long)cr->pc[c][i]);
            cJSON_AddStringToObject(o, c ? "task1" : "task0", cr->task[c]);
            cJSON_AddStringToObject(o, c ? "bt1" : "bt0", bt);
        }
    }

    // 輸出：實際寫到腳位的電位（HAL_OUT_* 位元），不是狀態機的期望
    cJSON_AddNumberToObject(root, "out",     hal_gpio_outputs_get());
    // 按鈕：目前按著的 + 上次讀取後按過的（讀走即清）
    cJSON_AddNumberToObject(root, "btn",     g_btn_stable);
    cJSON_AddNumberToObject(root, "btn_seen", atomic_exchange(&g_btn_latch, 0));
    cJSON_AddBoolToObject  (root, "estop",   atomic_load(&g_emergency_stop));
    cJSON_AddBoolToObject  (root, "oled",    display_driver_is_ok());   // 開機時 I²C 0x3C 有沒有回應

    // 類比：ADS1115 原始換算值（與 PSU 回報分開看）
    cJSON *a = cJSON_AddObjectToObject(root, "adc");
    cJSON_AddNumberToObject(a, "cp_v",     (double)g_adc_cp_voltage);
    cJSON_AddNumberToObject(a, "cp_state", snap.cp_state);        // cp_state_t
    cJSON_AddNumberToObject(a, "vout_v",   (double)g_adc_output_voltage);
    cJSON_AddNumberToObject(a, "fails",    adc_driver_fail_count());
    {
        const adc_board_t *hw = adc_driver_board();
        cJSON_AddStringToObject(a, "hw_rev",   hw->name);
        cJSON_AddBoolToObject  (a, "hw_known", hw->known);
        cJSON_AddNumberToObject(a, "hw_level", hw->level);
        cJSON_AddNumberToObject(a, "hw_id_v",  (double)hw->id_volts);
        cJSON_AddNumberToObject(a, "ratio",    (double)hw->volt_ratio);
        cJSON_AddStringToObject(a, "hw_source",  hw->from_factory ? "factory" : "ain3");
        cJSON_AddNumberToObject(a, "ain3_level", hw->ain3_level);
        cJSON_AddBoolToObject  (a, "hw_id_mismatch", hw->id_mismatch);
    }

    // PSU 連線
    {
        psu_status_t p = psu_driver_get_status();
        const charger_config_t *cfg = config_svc_get();
        cJSON *o = cJSON_AddObjectToObject(root, "psu");
        cJSON_AddNumberToObject(o, "transport", (int)cfg->psu_transport);
        cJSON_AddBoolToObject  (o, "connected", p.connected);
        cJSON_AddNumberToObject(o, "v",         (double)p.voltage);
        cJSON_AddNumberToObject(o, "i",         (double)p.current);
        cJSON_AddBoolToObject  (o, "caps_known", p.caps_known);
        cJSON_AddNumberToObject(o, "node_type", p.node_type);
        cJSON_AddNumberToObject(o, "caps",      p.caps);
        cJSON_AddNumberToObject(o, "fw",        p.fw_ver);
        cJSON_AddNumberToObject(o, "proto",     p.proto_ver);
        cJSON_AddBoolToObject  (o, "info_known", p.info_known);
        if (p.info_known) {                       // INF（2026-10-28）：硬體、完整版本、開機程式、識別碼
            char uid[2 * PSU_UID_MAX + 1];
            for (int k = 0; k < p.uid_len; k++) snprintf(uid + 2 * k, 3, "%02X", p.uid[k]);
            uid[2 * p.uid_len] = '\0';
            cJSON_AddNumberToObject(o, "hw",     p.hw_rev);
            cJSON_AddStringToObject(o, "fw_str", p.fw_str);
            cJSON_AddStringToObject(o, "boot",   p.boot_str);
            cJSON_AddStringToObject(o, "uid",    uid);
        }
        cJSON_AddNumberToObject(o, "st_age_ms", p.status_age_ms);
        cJSON_AddNumberToObject(o, "rx",        p.rx_frames);
        cJSON_AddNumberToObject(o, "crc_err",   p.rx_crc_errors);
        cJSON_AddNumberToObject(o, "bad",       p.rx_bad_frames);
        cJSON_AddNumberToObject(o, "rssi",      p.rssi);
    }

    // WiFi / ESP-NOW 事件，由舊到新：[t_ms, 名稱, a, b]（意義見 drivers/netlog.h）
    {
        static netlog_entry_t ev[NETLOG_LEN];   // static：httpd 堆疊只有 8 KB
        size_t n = netlog_read(ev, NETLOG_LEN);
        cJSON *arr = cJSON_AddArrayToObject(root, "netlog");
        for (size_t i = 0; i < n; i++) {
            cJSON *e = cJSON_CreateArray();
            cJSON_AddItemToArray(e, cJSON_CreateNumber(ev[i].t_ms));
            cJSON_AddItemToArray(e, cJSON_CreateString(netlog_name(ev[i].code)));
            cJSON_AddItemToArray(e, cJSON_CreateNumber(ev[i].a));
            cJSON_AddItemToArray(e, cJSON_CreateNumber(ev[i].b));
            cJSON_AddItemToArray(arr, e);
        }
    }

    // CAN 控制器與收發活性（細節在 /control 的 CAN 診斷面板）
    {
        cJSON *o = cJSON_AddObjectToObject(root, "can");
        cJSON_AddNumberToObject(o, "state",    snap.can.bus_state);
        cJSON_AddNumberToObject(o, "tec",      snap.can.bus_tx_err);
        cJSON_AddNumberToObject(o, "rec",      snap.can.bus_rx_err);
        cJSON_AddNumberToObject(o, "bus_err",  snap.can.bus_err_count);
        cJSON_AddNumberToObject(o, "rx500_age", snap.can.rx_500_age_ms);
        cJSON_AddNumberToObject(o, "rx",       snap.can.rx_500_count + snap.can.rx_501_count
                                               + snap.can.rx_5f0_count);
        cJSON_AddNumberToObject(o, "tx",       snap.can.tx_508_count + snap.can.tx_509_count
                                               + snap.can.tx_5f8_count);
        cJSON_AddNumberToObject(o, "tx_fail",  snap.can.tx_fail_count);
    }

    // 系統
    {
        tsens_init_once();
        cJSON *o = cJSON_AddObjectToObject(root, "sys");
        cJSON_AddNumberToObject(o, "heap",     heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        cJSON_AddNumberToObject(o, "heap_min", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
        cJSON_AddNumberToObject(o, "heap_blk", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        cJSON_AddNumberToObject(o, "psram",    heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        float tc;
        if (s_tsens_ok && temperature_sensor_get_celsius(s_tsens, &tc) == ESP_OK)
            cJSON_AddNumberToObject(o, "temp_c", (double)((int)(tc * 10.0f + 0.5f)) / 10.0);
        else
            cJSON_AddNullToObject(o, "temp_c");
        wifi_ap_record_t ap = {0};
        if (s_connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
            cJSON_AddNumberToObject(o, "rssi", ap.rssi);
        else
            cJSON_AddNullToObject(o, "rssi");
        {   // 無線電實際的狀態（設定值不等於生效值）：頻道、頻寬 1=20/2=40 MHz、省電 0=關、發射功率 dBm
            uint8_t ch = 0; wifi_second_chan_t sc2 = 0; wifi_bandwidth_t bw = 0; wifi_ps_type_t ps = 0; int8_t p = 0;
            esp_wifi_get_channel(&ch, &sc2); esp_wifi_get_bandwidth(WIFI_IF_STA, &bw);
            esp_wifi_get_ps(&ps); esp_wifi_get_max_tx_power(&p);
            cJSON *w = cJSON_AddObjectToObject(o, "wifi");
            cJSON_AddNumberToObject(w, "ch", ch);  cJSON_AddNumberToObject(w, "ch2", sc2);
            cJSON_AddNumberToObject(w, "bw", bw);  cJSON_AddNumberToObject(w, "ps", ps);
            cJSON_AddNumberToObject(w, "tx_dbm", p / 4.0);
            if (s_connected) cJSON_AddBoolToObject(w, "n11", ap.phy_11n);
        }
        cJSON *tasks = cJSON_AddArrayToObject(o, "tasks");
        const char *name;
        int free_b;
        for (int i = 0; g_task_stack_info(i, &name, &free_b); i++) {
            cJSON *t = cJSON_CreateArray();
            cJSON_AddItemToArray(t, cJSON_CreateString(name));
            cJSON_AddItemToArray(t, cJSON_CreateNumber(free_b));
            cJSON_AddItemToArray(tasks, t);
        }
    }

    tcp_json(root);
    psu_pair_json(root);
    {
        // 出廠資料：決定 /hw/board.svg 給哪張圖，也讓維修時看得到序號
        const factory_info_t *fi = factory_svc_get();
        cJSON *o = cJSON_AddObjectToObject(root, "factory");
        cJSON_AddStringToObject(o, "state", fi->state == FACTORY_VALID ? "valid" :
                                            fi->state == FACTORY_INVALID ? "invalid" : "none");
        cJSON_AddStringToObject(o, "reason", fi->reason);
        if (fi->state == FACTORY_VALID) {
            cJSON_AddStringToObject(o, "serial", fi->serial);
            cJSON_AddNumberToObject(o, "made", fi->made_unix);
        }
    }
    hwtest_json(root, "test");
    return send_json(req, root, NULL);
}

static const httpd_uri_t s_uri_get_hw_json = {
    .uri = "/hw.json", .method = HTTP_GET, .handler = handle_get_hw_json
};

// POST /hw/test  {"cmd":"start"|"set"|"keepalive"|"stop", "owner":<u32>, "mask":<HWTEST_OUT_*>}
// 能不能接管由 task_tes_sm 每 tick 判斷；這裡只把最近一次的判斷回給頁面。
static esp_err_t handle_post_hw_test(httpd_req_t *req)
{
    if (!csrf_ok(req)) return ESP_FAIL;

    char buf[128];
    int len = req->content_len < sizeof(buf) - 1 ? (int)req->content_len : (int)sizeof(buf) - 1;
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body"); return ESP_FAIL; }
        got += r;
    }
    buf[got] = '\0';

    cJSON *in = cJSON_Parse(buf);
    const cJSON *jc = in ? cJSON_GetObjectItem(in, "cmd")   : NULL;
    const cJSON *jo = in ? cJSON_GetObjectItem(in, "owner") : NULL;
    const cJSON *jm = in ? cJSON_GetObjectItem(in, "mask")  : NULL;
    if (!cJSON_IsString(jc) || !cJSON_IsNumber(jo) || jo->valuedouble < 1) {
        cJSON_Delete(in);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "need cmd + owner");
        return ESP_FAIL;
    }
    uint32_t owner = (uint32_t)jo->valuedouble;
    uint32_t now   = now_ms();
    const char *err = NULL;

    if (strcmp(jc->valuestring, "start") == 0) {
        hwtest_block_t b = hwtest_svc_start(owner, now);
        if (b != HWTEST_OK) err = hwtest_block_name(b);
        else ESP_LOGW(TAG, "bench test started from the web page — outputs under manual control");
    } else if (strcmp(jc->valuestring, "set") == 0) {
        if (!cJSON_IsNumber(jm) || !hwtest_svc_set(owner, (uint8_t)jm->valueint, now))
            err = "not_active";
    } else if (strcmp(jc->valuestring, "keepalive") == 0) {
        if (!hwtest_svc_keepalive(owner, now)) err = "not_active";
    } else if (strcmp(jc->valuestring, "stop") == 0) {
        hwtest_svc_stop(owner);
    } else {
        err = "bad_cmd";
    }
    cJSON_Delete(in);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", err == NULL);
    if (err) cJSON_AddStringToObject(root, "error", err);
    hwtest_json(root, "test");
    return send_json(req, root, err ? "409 Conflict" : NULL);
}

static const httpd_uri_t s_uri_post_hw_test = {
    .uri = "/hw/test", .method = HTTP_POST, .handler = handle_post_hw_test
};

// ── WiFi event handler ────────────────────────────────────────────────────────

// 建立（或更新）mDNS 廣告。AP 與 STA 兩條路徑共用。
// ip4 = 目前這個介面的 IPv4，delegated hostname 必須明確給位址。
static void mdns_publish(uint32_t ip4_addr)
{
    const charger_config_t *cfg = config_svc_get();
    char nice[40];
    friendly_name(cfg, nice, sizeof(nice));

    if (!s_mdns_ok) {
        if (mdns_init() != ESP_OK) {
            ESP_LOGE(TAG, "mdns_init failed");
            return;
        }
        mdns_hostname_set(s_hostname);
        mdns_instance_name_set(nice);
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
        // 讓區網掃描能直接辨識是哪一台，不必逐一開網頁確認。
        // "dev" 是我們自己的標記，GET /devices 用它把本產品和區網上其他
        // _http._tcp 服務（NAS、印表機…）區分開。
        mdns_service_txt_item_set("_http", "_tcp", "dev",  MDNS_DEV_MARKER);
        mdns_service_txt_item_set("_http", "_tcp", "id",   cfg->device_id);
        mdns_service_txt_item_set("_http", "_tcp", "name", nice);
        mdns_service_txt_item_set("_http", "_tcp", "ver",
                                  esp_app_get_description()->version);
        s_mdns_ok = true;
        ESP_LOGI(TAG, "mDNS: %s.local (\"%s\")", s_hostname, nice);
    }

    // 相容別名 tes-charger.local —— 兩台都掛時由其中一台回應，
    // 但各自的 tes-<id>.local 一定準確。失敗不影響主要主機名。
    mdns_ip_addr_t a = {0};
    a.addr.type            = ESP_IPADDR_TYPE_V4;
    a.addr.u_addr.ip4.addr = ip4_addr;
    a.next                 = NULL;
    esp_err_t dr = mdns_delegate_hostname_add(LEGACY_HOSTNAME, &a);
    if (dr != ESP_OK) dr = mdns_delegate_hostname_set_address(LEGACY_HOSTNAME, &a);

    // 光註冊 delegated hostname 不一定足夠 —— 掛一個服務在它底下，
    // 確保 mDNS 會為這個名字回應 A 查詢（否則 tes-charger.local 可能查不到）。
    if (dr == ESP_OK && !s_legacy_svc_ok) {
        if (mdns_service_add_for_host("TES Charger", "_http", "_tcp",
                                      LEGACY_HOSTNAME, 80, NULL, 0) == ESP_OK) {
            s_legacy_svc_ok = true;
            ESP_LOGI(TAG, "mDNS alias: %s.local -> %s", LEGACY_HOSTNAME, s_ip_str);
        }
    }
}

// ── WiFi：記住的網路、自動熱點（2026-10-17）─────────────────────────────────
// 什麼時候掃描、什麼時候開熱點由 wifi_plan.c 決定（純函式、有主機測試）；這裡是 ESP-IDF 的手腳。
// 掃描是非同步的：network_svc_wifi_tick()（task_network）開始掃；SCAN_DONE 事件只立旗標，
// 下一圈 tick 讀結果、挑網路、連線（事件任務只有 2.3 KB 堆疊）。
// s_scan_lock 讓背景掃描與 GET /wifi/scan 輪流用掃描器。

#define WIFI_CONNECT_TIMEOUT_MS 20000
#define WIFI_SCAN_MAX_RECORDS   16

static int ap_client_count(void)
{
    if (!s_ap_mode) return 0;
    wifi_sta_list_t l;
    return esp_wifi_ap_get_sta_list(&l) == ESP_OK ? l.num : 0;
}

// PSU 走 ESP-NOW 而且正在充電：不准掃描（掃描會換頻道，PSU 斷線超過 2 秒就故障）
static bool wifi_hold(void)
{
    if (config_svc_get()->psu_transport != PSU_TRANSPORT_ESPNOW) return false;
    tes_state_t st = TES_STATE_IDLE;
    if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(5)) == pdTRUE) {
        st = g_snapshot.state;
        xSemaphoreGive(g_snapshot_mutex);
    } else {
        return true;   // 讀不到就當在充電：寧可晚一點掃
    }
    return st != TES_STATE_IDLE && st != TES_STATE_FAULT && st != TES_STATE_EMERGENCY;
}

// 開／關熱點。已經開著就不改設定（加密方式也不變）：正在用熱點的手機不能被踢掉
static void ap_apply(bool on, bool secure)
{
    if (on == s_ap_mode) return;
    if (on) {
        wifi_config_t ap = { .ap = { .max_connection = 4 } };
        size_t n = strlen(s_ap_ssid);
        memcpy(ap.ap.ssid, s_ap_ssid, n);
        ap.ap.ssid_len = (uint8_t)n;
        // 用目前的頻道：STA 連著就只能同一個；沒連著也不換，ESP-NOW 的 PSU 不用重新找
        uint8_t ch = 1;
        wifi_second_chan_t sc;
        if (s_wifi_started && esp_wifi_get_channel(&ch, &sc) != ESP_OK) ch = 1;
        ap.ap.channel = ch ? ch : 1;
        if (secure) {
            config_svc_get_ap_pass((char *)ap.ap.password);
            ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
        } else {
            ap.ap.authmode = WIFI_AUTH_OPEN;
        }
        s_ap_secure = secure;
        esp_wifi_set_mode(WIFI_MODE_APSTA);
        esp_wifi_set_config(WIFI_IF_AP, &ap);
        ESP_LOGI(TAG, "hotspot on: %s ch%u (%s)", s_ap_ssid, (unsigned)ap.ap.channel, secure ? "WPA2" : "open");
        netlog_add(NETLOG_AP_ON, ap.ap.channel, secure);
    } else {
        esp_wifi_set_mode(WIFI_MODE_STA);
        ESP_LOGI(TAG, "hotspot off");
        netlog_add(NETLOG_AP_OFF, 0, 0);
    }
    s_ap_mode = on;
}

static void start_scan(void)
{
    if (xSemaphoreTake(s_scan_lock, 0) != pdTRUE) return;   // GET /wifi/scan 在用
    wifi_scan_config_t sc = {
        .scan_type            = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min = 100,
        .scan_time.active.max = 300,
    };
    s_mgr_scanning = true;
    netlog_add(NETLOG_SCAN_START, 0, 0);
    if (esp_wifi_scan_start(&sc, false) != ESP_OK) {
        s_mgr_scanning = false;
        xSemaphoreGive(s_scan_lock);
    }
}

// 背景掃描做完（task_network）：記住的網路裡挑訊號最強、這一輪還沒失敗過的，連過去
static void wifi_try_connect(const wifi_list_t *wl, int idx, const wifi_ap_record_t *ap);

static void wifi_scan_done(void)
{
    static wifi_ap_record_t rec[WIFI_SCAN_MAX_RECORDS];
    static wifi_list_t      wl;
    static const char      *seen[WIFI_SCAN_MAX_RECORDS];
    static int8_t           rssi[WIFI_SCAN_MAX_RECORDS];
    static uint8_t          bssid[WIFI_SCAN_MAX_RECORDS][6];
    uint16_t n = WIFI_SCAN_MAX_RECORDS;
    if (esp_wifi_scan_get_ap_records(&n, rec) != ESP_OK) n = 0;   // 也會釋放掃描結果
    netlog_add(NETLOG_SCAN_DONE, n, 0);
    if (s_connected || !s_sta_enabled_boot) return;
    config_svc_wifi_get(&wl);
    for (int i = 0; i < n; i++) {
        seen[i] = (const char *)rec[i].ssid;
        rssi[i] = rec[i].rssi;
        memcpy(bssid[i], rec[i].bssid, 6);
    }
    // 全都試過就清掉重來，這一輪就連（以前在這裡 return，只有一組網路時每次失敗要多等一整輪 ——
    // 熱點開了以後是 60 s × 2）
    int idx = 0, r = wifi_list_pick_ap(&wl, seen, bssid, rssi, n, &s_bad_ap, &idx);
    if (r >= 0) wifi_try_connect(&wl, idx, &rec[r]);
}

// 連 wl.e[idx]。ap = 掃描看到的那一台（NULL = 還沒掃描，交給驅動自己找）
static void wifi_try_connect(const wifi_list_t *wl, int idx, const wifi_ap_record_t *ap)
{
    wifi_config_t w = {0};
    strcpy((char *)w.sta.ssid, wl->e[idx].ssid);
    strcpy((char *)w.sta.password, wl->e[idx].pass);
    uint8_t ch = ap ? ap->primary : 0;
    memset(s_try_bssid, 0, sizeof s_try_bssid);
    if (ap) {
        w.sta.channel   = ch;            // 剛掃到的頻道，連線時不必再掃一遍
        w.sta.bssid_set = true;          // 指定哪一台：同名的有好幾台時，失敗才換得了
        memcpy(w.sta.bssid, ap->bssid, 6);
        memcpy(s_try_bssid, ap->bssid, 6);
    }
    // 先用 b/g，連兩次都失敗才換 b/g/n 試兩次，如此輪流（2026-12-25）：有的路由器跟這顆晶片用 11n，
    // 大一點的傳輸會越傳越慢（112 → 13 KB/s），上傳韌體會停住；改 b/g 一直有 57–177 KB/s。
    // 網頁和 OTA 用不到 11n 的速率；留著 11n 是給只收 11n 的路由器
    bool n11 = (s_tries++ & 2) != 0;
    esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | (n11 ? WIFI_PROTOCOL_11N : 0));
    esp_wifi_set_config(WIFI_IF_STA, &w);
    strcpy(s_try_ssid, wl->e[idx].ssid);
    s_connect_start_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_connecting = true;
    s_wifi_attempts++;
    netlog_add(NETLOG_WIFI_TRY, ch, (int32_t)s_wifi_attempts);
    ESP_LOGI(TAG, "connecting to \"%s\" (ch%u, attempt %lu)", s_try_ssid, (unsigned)ch,
             (unsigned long)s_wifi_attempts);
    esp_err_t e = esp_wifi_connect();
    s_wifi_last_err = e;
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_connect: %s", esp_err_to_name(e));
        s_connecting = false;
        wifi_bad_add(&s_bad_ap, s_try_bssid);
        s_retry_req = true;
    }
}

void network_svc_wifi_tick(void)
{
    static uint32_t last;
    if (!s_wifi_started) return;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    devices_tick(now);
    if (s_bad_clear)   { s_bad_clear = false; s_bad_ap.n = 0; }
    if (s_bad_pending) { s_bad_pending = false; wifi_bad_add(&s_bad_ap, s_bad_bssid); }
    if (s_scan_ready) {
        s_scan_ready = false;
        s_mgr_scanning = false;
        wifi_scan_done();
        xSemaphoreGive(s_scan_lock);
    }
    if (s_disc_reason >= 0) {
        int r = s_disc_reason;
        s_disc_reason = -1;
        if (s_disc_was_try) ESP_LOGW(TAG, "WiFi \"%s\" failed (reason %d)", s_try_ssid, r);
        else                ESP_LOGW(TAG, "WiFi lost (reason %d)", r);
    }
    if ((uint32_t)(now - last) < 500) return;
    last = now;

    static wifi_list_t wl;
    config_svc_wifi_get(&wl);
    uint32_t gen = config_svc_wifi_gen();
    if (gen != s_wifi_gen_seen) {
        // 清單改了：重新來過；連著的那組被刪掉就斷開
        s_wifi_gen_seen = gen;
        s_bad_ap.n = 0;
        wifi_plan_retry_soon(&s_plan, now - WIFI_PLAN_RETRY_MS);
        if (s_connected && wifi_list_find(&wl, s_sta_ssid) < 0) esp_wifi_disconnect();
    }
    if (s_retry_req) {
        s_retry_req = false;
        wifi_plan_retry_soon(&s_plan, now);
    }
    if (s_connecting && (uint32_t)(now - s_connect_start_ms) > WIFI_CONNECT_TIMEOUT_MS) {
        ESP_LOGW(TAG, "WiFi \"%s\" connect timeout", s_try_ssid);
        netlog_add(NETLOG_WIFI_TIMEOUT, 0, 0);
        esp_wifi_disconnect();           // 會收到 DISCONNECTED，走失敗的路
    }

    // 開機第一次：不先掃描，直接連清單第一組（最近加入／上次用的）—— 跟舊版一樣快。
    // 連不上（不在範圍、密碼錯）才由下面的計畫掃描、挑訊號最強的
    if (!s_boot_try_done) {
        s_boot_try_done = true;
        if (s_sta_enabled_boot && wifi_list_count(&wl) > 0 && !s_connected && !s_connecting && !s_mgr_scanning)
            wifi_try_connect(&wl, 0, NULL);
    }

    s_sta_wanted = s_sta_enabled_boot && wifi_list_count(&wl) > 0;
    wifi_plan_in_t in = {
        .now_ms     = now,
        .sta_wanted = s_sta_enabled_boot && wifi_list_count(&wl) > 0,
        .sta_up     = s_connected,
        .sta_busy   = s_mgr_scanning || s_connecting,
        .hold       = wifi_hold(),
        .ap_on      = s_ap_mode,
        .ap_clients = ap_client_count(),
    };
    wifi_plan_out_t out;
    wifi_plan_tick(&s_plan, &in, &out);
    // 掃描或連線到一半不開熱點（2026-10-20）：開熱點要換模式、把無線電定在當下的頻道，
    // 連線中的那一次會被打斷，又多等一輪。等這一次有結果（最多 WIFI_CONNECT_TIMEOUT_MS）再開
    if (!(out.ap_on && !s_ap_mode && in.sta_busy)) ap_apply(out.ap_on, out.ap_secure);
    if (out.scan) start_scan();

    // 頻道還沒定（掃描中、連線中、要連卻還沒連上也還沒開熱點）：ESP-NOW 先別握手
    psu_driver_set_radio_busy(s_mgr_scanning || s_connecting ||
                              (in.sta_wanted && !s_connected && !s_ap_mode));
}

static void wifi_event_handler(void *arg, esp_event_base_t base,
                                int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_AP_START) {
            // 熱點的位址固定 192.168.4.1；STA 連著的話對外仍用 STA 的位址
            ESP_LOGI(TAG, "AP \"%s\" started (%s)", s_ap_ssid, s_ap_secure ? "WPA2" : "open");
            if (!s_connected) {
                strncpy(s_ip_str, "192.168.4.1", sizeof(s_ip_str) - 1);
                mdns_publish(ESP_IP4TOADDR(192, 168, 4, 1));
            }
        } else if (id == WIFI_EVENT_AP_STOP) {
            if (!s_connected) s_ip_str[0] = '\0';
            ESP_LOGI(TAG, "AP stopped");
        } else if (id == WIFI_EVENT_SCAN_DONE) {
            // 事件任務只有 2.3 KB 堆疊：讀結果、挑網路、連線都交給 task_network。
            // GET /wifi/scan 的阻塞掃描自己讀結果
            if (s_mgr_scanning) s_scan_ready = true;
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *d = data;
            bool was = s_connected;
            if (s_connecting || was) netlog_add(NETLOG_WIFI_DOWN, d ? d->reason : 0, s_connecting);
            s_connected  = false;
            s_sta_ssid[0] = '\0';
            strcpy(s_ip_str, s_ap_mode ? "192.168.4.1" : "");
            if (s_connecting) {
                // 這一台連不上（密碼錯、訊號太弱…）：這一輪先跳過，換下一台
                s_connecting = false;
                static const uint8_t none[6];
                memcpy(s_bad_bssid, d && memcmp(d->bssid, none, 6) ? d->bssid : s_try_bssid, 6);
                s_bad_pending = true;
                s_retry_req = true;
                s_disc_was_try = true;
                s_disc_reason = d ? d->reason : 0;
                s_wifi_last_reason = s_disc_reason;
            } else if (was) {
                s_retry_req = true;          // 斷線：馬上找一次，不等完整間隔
                s_disc_was_try = false;
                s_disc_reason = d ? d->reason : 0;
                s_wifi_last_reason = s_disc_reason;
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        s_connected  = true;
        s_connecting = false;
        s_bad_clear  = true;
        s_tries      = 0;
        strcpy(s_sta_ssid, s_try_ssid);
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        {
            uint8_t ch = 0; wifi_second_chan_t sc;
            esp_wifi_get_channel(&ch, &sc);
            netlog_add(NETLOG_WIFI_UP, ch, 0);
        }

        // DHCP 換過 IP 也會再進來一次，delegated hostname 的位址要跟著更新
        mdns_publish(ev->ip_info.ip.addr);

        charger_event_t evt = { .type = EVT_WIFI_CHANGED };
        event_bus_publish(&evt);
        ESP_LOGI(TAG, "STA connected, IP: %s  (%s.local)", s_ip_str, s_hostname);
    }
}

// ── HTTP server ───────────────────────────────────────────────────────────────

// 每條新連線都關閉 Nagle。
// esp_http_server 送回應時，標頭與主體是分開兩次 send()。Nagle 會扣住第二個
// 小分段，等第一段被 ACK 才送 —— 小回應（/config 527B、/history 157B）因此要等
// lwIP 慢速計時器才沖出去，實測固定慢 1.4 秒；而 /status（1528B，超過 MSS）
// 因為分段是滿的可以立即送出，反而不受影響，形成「大的快、小的慢」的怪現象。
static esp_err_t http_sock_open(httpd_handle_t hd, int sockfd)
{
    (void)hd;
    int one = 1;
    if (setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
        ESP_LOGW(TAG, "TCP_NODELAY failed on sock %d", sockfd);
    }
    // 對方消失（手機出門從 WiFi 換到行動網路）時連線不會關，httpd 也沒有閒置逾時，
    // 這條就永遠佔著一個名額。TCP keepalive：閒置 30 s 開始探測，每 10 s 一次、3 次沒回就關。
    int idle = 30, intvl = 10, cnt = 3;
    if (setsockopt(sockfd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one)) != 0 ||
        setsockopt(sockfd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)) != 0 ||
        setsockopt(sockfd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl)) != 0 ||
        setsockopt(sockfd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt)) != 0) {
        ESP_LOGW(TAG, "TCP keepalive failed on sock %d", sockfd);
    }
    return ESP_OK;
}

static void start_http_server(void)
{
    httpd_config_t cfg  = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size        = 8192;
    cfg.max_uri_handlers  = 40;   // 目前註冊 37 個，留餘裕
    cfg.recv_wait_timeout = 30;   // allow slow WiFi during firmware upload
    cfg.open_fn           = http_sock_open;
    // 名額滿了就關掉最久沒用的那條，而不是拒絕新的。沒開時（2026-10-14 前）幾支手機進出家門
    // 留下的死連線就能把 7 個名額佔滿：之後每個新連線一 accept 就被關掉（curl: Empty reply），
    // 網頁和 App 都連不上，MQTT 卻照常——只有重開機會好。keepalive（http_sock_open）是第二道。
    cfg.lru_purge_enable  = true;
    s_httpd_max_sockets   = cfg.max_open_sockets;

    if (httpd_start(&s_server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "HTTP server start failed");
        return;
    }

    httpd_register_uri_handler(s_server, &s_uri_get_root);
    httpd_register_uri_handler(s_server, &s_uri_get_control);
    httpd_register_uri_handler(s_server, &s_uri_get_devices);
    httpd_register_uri_handler(s_server, &s_uri_get_status);
    httpd_register_uri_handler(s_server, &s_uri_get_config);
    httpd_register_uri_handler(s_server, &s_uri_post_config);
    httpd_register_uri_handler(s_server, &s_uri_post_start);
    httpd_register_uri_handler(s_server, &s_uri_post_stop);
    httpd_register_uri_handler(s_server, &s_uri_post_ota);
    httpd_register_uri_handler(s_server, &s_uri_post_ota_upload);
    httpd_register_uri_handler(s_server, &s_uri_get_manifest);
    httpd_register_uri_handler(s_server, &s_uri_get_sw);
    httpd_register_uri_handler(s_server, &s_uri_get_i18n);
    httpd_register_uri_handler(s_server, &s_uri_get_i18n_en);
    httpd_register_uri_handler(s_server, &s_uri_get_icon);
    httpd_register_uri_handler(s_server, &s_uri_get_wifi_scan);
    httpd_register_uri_handler(s_server, &s_uri_get_history);
    httpd_register_uri_handler(s_server, &s_uri_get_energy);
    httpd_register_uri_handler(s_server, &s_uri_get_battery);
    httpd_register_uri_handler(s_server, &s_uri_post_battery);
    httpd_register_uri_handler(s_server, &s_uri_get_trace);
    httpd_register_uri_handler(s_server, &s_uri_get_tracelog);
    httpd_register_uri_handler(s_server, &s_uri_post_notify_test);
    httpd_register_uri_handler(s_server, &s_uri_post_push);
    httpd_register_uri_handler(s_server, &s_uri_get_push);
    httpd_register_uri_handler(s_server, &s_uri_post_reboot);
    httpd_register_uri_handler(s_server, &s_uri_post_ota_rollback);
    httpd_register_uri_handler(s_server, &s_uri_post_node_upload);
    httpd_register_uri_handler(s_server, &s_uri_post_psu_pair);
    httpd_register_uri_handler(s_server, &s_uri_post_psu_pair_confirm);
    httpd_register_uri_handler(s_server, &s_uri_get_psu_ble);
    httpd_register_uri_handler(s_server, &s_uri_post_psu_ble);
    httpd_register_uri_handler(s_server, &s_uri_get_mqtt_link);
    httpd_register_uri_handler(s_server, &s_uri_get_hw_page);
    httpd_register_uri_handler(s_server, &s_uri_get_hw_board);
    httpd_register_uri_handler(s_server, &s_uri_get_hw_json);
    httpd_register_uri_handler(s_server, &s_uri_post_hw_test);
    ESP_LOGI(TAG, "HTTP server started on port 80");
}

// ── Public API ────────────────────────────────────────────────────────────────

esp_err_t network_svc_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);   // 網路清單自己存在 NVS；驅動那份每次連線都會變，不要一直寫快閃

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,    wifi_event_handler, NULL);
    esp_event_handler_register(IP_EVENT,   IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL);

    const charger_config_t *cfg = config_svc_get();

    // 每台唯一的識別字串，mDNS 主機名與 AP SSID 都由它衍生
    snprintf(s_hostname, sizeof(s_hostname), "tes-%s",         cfg->device_id);
    snprintf(s_ap_ssid,  sizeof(s_ap_ssid),  "TES-Charger-%s", cfg->device_id);

    // 熱點隨時可能要開（連不上 WiFi 時），兩個介面一開始就都建好
    esp_netif_create_default_wifi_ap();
    esp_netif_create_default_wifi_sta();
    s_scan_lock = xSemaphoreCreateBinary();
    s_dev_lock  = xSemaphoreCreateMutex();
    xSemaphoreGive(s_scan_lock);
    s_sta_enabled_boot = cfg->sta_enabled;
    s_wifi_gen_seen    = config_svc_wifi_gen();

    // 首次設定（沒記住網路）或使用者固定熱點：一開機就開不加密的熱點，跟以前一樣。
    // 其他情況先只開 STA，連不上才由 network_svc_wifi_tick() 開熱點
    static wifi_list_t wl;
    config_svc_wifi_get(&wl);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    if (wifi_list_count(&wl) == 0 || !cfg->sta_enabled) {
        ap_apply(true, false);
        ESP_LOGI(TAG, "%s — AP %s (open)", cfg->sta_enabled ? "no WiFi saved" : "STA off", s_ap_ssid);
    } else {
        ESP_LOGI(TAG, "STA mode: %d network(s) saved", wifi_list_count(&wl));
    }
    wifi_plan_init(&s_plan, (uint32_t)(esp_timer_get_time() / 1000));
    return ESP_OK;
}

void network_svc_start(void)
{
    start_http_server();
    esp_wifi_start();

    // 關閉 WiFi 省電。ESP-IDF 的 STA 預設是 WIFI_PS_MIN_MODEM，無線電只在
    // 每 3 個 beacon（約 307ms）醒來一次，每次 TCP 往返都要等，網頁會慢到像離線。
    // 這台裝置是市電供電的固定設備，省那點電流沒有意義。
    // 電源走藍牙時例外：WiFi 和藍牙共用一支天線，IDF 規定一定要開省電（不開會直接 abort）
    bool ble = config_svc_get()->psu_transport == PSU_TRANSPORT_BLE;
    esp_err_t ps = esp_wifi_set_ps(ble ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
    if (ps != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_ps failed: %s", esp_err_to_name(ps));
    }

    // 20 MHz（2026-12-25）：預設的 40 MHz 在公寓的 2.4 GHz 會吃到隔壁頻道的干擾，封包一直掉。
    // 網頁和 OTA 用不到 40 MHz 的速率，少掉包比較重要
    esp_err_t bw = esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    if (bw != ESP_OK) ESP_LOGW(TAG, "esp_wifi_set_bandwidth: %s", esp_err_to_name(bw));

    // 連線由 network_svc_wifi_tick() 處理：先掃描，挑記住的網路裡訊號最強的。
    // 第一次 tick 前就先擋住 ESP-NOW 握手：開機掃描會路過每個頻道
    if (s_sta_enabled_boot && !s_ap_mode) psu_driver_set_radio_busy(true);
    s_wifi_started = true;
}
