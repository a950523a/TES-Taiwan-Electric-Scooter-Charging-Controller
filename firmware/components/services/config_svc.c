#include "services/config_svc.h"
#include "hal/hal_nvs.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "config_svc";

#define NVS_NS          "tes_cfg"
#define NVS_KEY_MAX_V   "max_v"
#define NVS_KEY_MAX_A   "max_a"
#define NVS_KEY_SOC     "target_soc"
#define NVS_KEY_SSID    "wifi_ssid"
#define NVS_KEY_PASS    "wifi_pass"
#define NVS_KEY_STA_EN  "sta_en"
#define NVS_KEY_WIFI_NETS "wifi_nets"   // blob：wifi_list_t
#define NVS_KEY_AP_PASS "ap_pass"
#define NVS_KEY_BEACON  "beacon"
#define NVS_KEY_AUTO_V  "auto_v"
#define NVS_KEY_STOP_M  "stop_m"
#define NVS_KEY_STOP_V  "stop_v"
#define NVS_KEY_STOP_E  "stop_e"   // 充入電量目標（Wh），stop_mode=ENERGY
#define NVS_KEY_TIMER_M "timer_m"
#define NVS_KEY_NOTIFY     "notify_url"
#define NVS_KEY_MQTT_URL      "mqtt_url"
#define NVS_KEY_MQTT_TOPIC    "mqtt_topic"
#define NVS_KEY_MQTT_CMD      "mqtt_cmd"
#define NVS_KEY_ESPHOME       "esphome_en"
#define NVS_KEY_SCHED_EN      "sched_en"
#define NVS_KEY_SCHED_START   "sched_start"
#define NVS_KEY_SCHED_STOP_EN "sched_stop_en"
#define NVS_KEY_SCHED_STOP    "sched_stop"
#define NVS_KEY_AUTO_START    "auto_s"
#define NVS_KEY_PSU_TRANS     "psu_trans"
#define NVS_KEY_PSU_MAC       "psu_mac"
#define NVS_KEY_PSU_LTK       "psu_ltk"   // 32 B，配對的長期金鑰（不進 RAM 快取）
#define NVS_KEY_BLE_ADDR      "ble_addr"  // 7 B：位址類型＋位址
#define NVS_KEY_BLE_NAME      "ble_name"
#define NVS_KEY_BLE_PASS      "ble_pass"  // 不進 RAM 快取、不出現在任何 API
#define NVS_KEY_BLE_CTL       "ble_ctl"
#define NVS_KEY_BLE_OWN12V    "ble_own12v"
#define NVS_KEY_BLE_OUTLET110 "ble_out110" // 接 110 V 時的插座電流上限 0.1 A，0 = 沒設
#define NVS_KEY_BLE_OUTLET    "ble_outlet" // 插座電流上限 0.1 A
#define NVS_KEY_DEV_NAME      "dev_name"
#define NVS_KEY_OLED_LANG     "oled_lang"
#define NVS_KEY_OLED_ANIM     "oled_anim"
#define NVS_KEY_SS_MIN        "ss_min"
#define NVS_KEY_SS_STYLE      "ss_style"

#define DEFAULT_MAX_V   1000   // 100.0 V
#define DEFAULT_MAX_A   100    // 10.0 A
#define DEFAULT_SOC     80
#define DEFAULT_STOP_V  1000   // 100.0 V
#define DEFAULT_TIMER_M 120    // 120 min
#define DEFAULT_STOP_E  1000   // 1.0 kWh

static charger_config_t s_cfg;
static wifi_list_t      s_wifi;      // 記住的 WiFi；s_cfg.wifi_ssid／pass 是它的第一組
static uint32_t         s_wifi_gen;
static char             s_ap_pass[WIFI_PASS_MAX_LEN + 1];

// 保護 s_cfg 的多欄位更新。setter 由 HTTP / display task 呼叫，
// 讀取端（task_tes_sm）每 10ms 會取用。臨界區內只有 memcpy，非常短。
static portMUX_TYPE s_cfg_mux = portMUX_INITIALIZER_UNLOCKED;

#define CFG_WRITE_BEGIN()  taskENTER_CRITICAL(&s_cfg_mux)
#define CFG_WRITE_END()    taskEXIT_CRITICAL(&s_cfg_mux)

void config_svc_get_copy(charger_config_t *out)
{
    if (!out) return;
    taskENTER_CRITICAL(&s_cfg_mux);
    memcpy(out, &s_cfg, sizeof(*out));
    taskEXIT_CRITICAL(&s_cfg_mux);
}

esp_err_t config_svc_init(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));

    // 裝置識別碼：MAC 後 3 bytes。efuse 讀取，不需要 WiFi 已啟動。
    // 同網段兩台機器就是靠這組值區分 mDNS 主機名與 AP SSID。
    {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(s_cfg.device_id, sizeof(s_cfg.device_id),
                 "%02x%02x%02x", mac[3], mac[4], mac[5]);
    }
    if (hal_nvs_get_str(NVS_NS, NVS_KEY_DEV_NAME,
                        s_cfg.device_name, sizeof(s_cfg.device_name)) != ESP_OK) {
        s_cfg.device_name[0] = '\0';
    }

    uint32_t tmp;
    s_cfg.max_voltage_01v = (hal_nvs_get_u32(NVS_NS, NVS_KEY_MAX_V, &tmp) == ESP_OK)
                            ? (uint16_t)tmp : DEFAULT_MAX_V;
    s_cfg.max_current_01a = (hal_nvs_get_u32(NVS_NS, NVS_KEY_MAX_A, &tmp) == ESP_OK)
                            ? (uint16_t)tmp : DEFAULT_MAX_A;

    int32_t soc;
    s_cfg.target_soc = (hal_nvs_get_i32(NVS_NS, NVS_KEY_SOC, &soc) == ESP_OK)
                       ? (int8_t)soc : DEFAULT_SOC;

    if (hal_nvs_get_str(NVS_NS, NVS_KEY_SSID, s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid)) != ESP_OK) {
        s_cfg.wifi_ssid[0] = '\0';
    }
    if (hal_nvs_get_str(NVS_NS, NVS_KEY_PASS, s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass)) != ESP_OK) {
        s_cfg.wifi_pass[0] = '\0';
    }

    // 記住的 WiFi 清單。沒有（2026-10-17 前的韌體）就把舊的那一組搬進來
    {
        size_t len = sizeof(s_wifi);
        if (hal_nvs_get_blob(NVS_NS, NVS_KEY_WIFI_NETS, &s_wifi, &len) != ESP_OK || len != sizeof(s_wifi)) {
            memset(&s_wifi, 0, sizeof(s_wifi));
            if (s_cfg.wifi_ssid[0]) {
                wifi_list_add(&s_wifi, s_cfg.wifi_ssid, s_cfg.wifi_pass);
                hal_nvs_set_blob(NVS_NS, NVS_KEY_WIFI_NETS, &s_wifi, sizeof(s_wifi));
                ESP_LOGI(TAG, "migrated wifi_ssid into wifi_nets");
            }
        }
        wifi_list_sanitize(&s_wifi);
        ESP_LOGI(TAG, "%d WiFi network(s) remembered", wifi_list_count(&s_wifi));
    }
    // 自動熱點的密碼：沒有就產生一組。去掉 0/o、1/l/i 這類容易看錯的字
    if (hal_nvs_get_str(NVS_NS, NVS_KEY_AP_PASS, s_ap_pass, sizeof(s_ap_pass)) != ESP_OK || strlen(s_ap_pass) < 8) {
        static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
        for (int i = 0; i < 10; i++) s_ap_pass[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)];
        s_ap_pass[10] = '\0';
        hal_nvs_set_str(NVS_NS, NVS_KEY_AP_PASS, s_ap_pass);
        ESP_LOGI(TAG, "generated hotspot password");
    }

    // 預設 true —— 舊機器升級上來時 NVS 沒有這個鍵，必須維持原本會連線的行為，
    // 否則 OTA 之後全部退回 AP 模式，使用者會以為機器壞了。
    bool sta_en;
    s_cfg.sta_enabled = (hal_nvs_get_bool(NVS_NS, NVS_KEY_STA_EN, &sta_en) == ESP_OK) ? sta_en : true;

    bool beacon;
    s_cfg.beacon_unlocked = (hal_nvs_get_bool(NVS_NS, NVS_KEY_BEACON, &beacon) == ESP_OK) && beacon;

    bool auto_v;
    s_cfg.auto_voltage = (hal_nvs_get_bool(NVS_NS, NVS_KEY_AUTO_V, &auto_v) == ESP_OK) && auto_v;

    {
        uint32_t tmp;
        s_cfg.stop_mode = (hal_nvs_get_u32(NVS_NS, NVS_KEY_STOP_M, &tmp) == ESP_OK && tmp <= 3)
                          ? (stop_mode_t)tmp : STOP_MODE_SOC;
        s_cfg.stop_voltage_01v = (hal_nvs_get_u32(NVS_NS, NVS_KEY_STOP_V, &tmp) == ESP_OK)
                                 ? (uint16_t)tmp : DEFAULT_STOP_V;
        s_cfg.charge_timer_min = (hal_nvs_get_u32(NVS_NS, NVS_KEY_TIMER_M, &tmp) == ESP_OK
                                  && tmp >= 1 && tmp <= 600)
                                 ? (uint16_t)tmp : DEFAULT_TIMER_M;
        s_cfg.stop_energy_wh = (hal_nvs_get_u32(NVS_NS, NVS_KEY_STOP_E, &tmp) == ESP_OK
                                && tmp >= STOP_ENERGY_MIN_WH && tmp <= STOP_ENERGY_MAX_WH)
                               ? (uint16_t)tmp : DEFAULT_STOP_E;
    }

    if (hal_nvs_get_str(NVS_NS, NVS_KEY_NOTIFY, s_cfg.notify_url, sizeof(s_cfg.notify_url)) != ESP_OK) {
        s_cfg.notify_url[0] = '\0';
    }

    if (hal_nvs_get_str(NVS_NS, NVS_KEY_MQTT_URL, s_cfg.mqtt_broker_url, sizeof(s_cfg.mqtt_broker_url)) != ESP_OK) {
        s_cfg.mqtt_broker_url[0] = '\0';
    }
    if (hal_nvs_get_str(NVS_NS, NVS_KEY_MQTT_TOPIC, s_cfg.mqtt_topic_prefix, sizeof(s_cfg.mqtt_topic_prefix)) != ESP_OK) {
        // 預設帶上 device_id：兩台機器共用同一個 broker 時，
        // 舊的固定值 "tes/charger" 會讓兩邊互相覆蓋彼此的狀態與指令。
        // 已經設定過 MQTT 的裝置 NVS 裡有值，不受影響。
        snprintf(s_cfg.mqtt_topic_prefix, sizeof(s_cfg.mqtt_topic_prefix),
                 "tes/%s", s_cfg.device_id);
    }

    // 遠端指令（訂閱 {prefix}/cmd）。預設 true 是為了不讓既有使用者在 OTA 之後
    // 突然失去遠端啟停 —— 但這代表任何能對該 broker 發佈的人都能操作充電器，
    // 公開 broker 上尤其危險（可用萬用字元列舉出所有裝置）。網頁 UI 有明確警告。
    bool mqtt_cmd;
    s_cfg.mqtt_cmd_enabled = (hal_nvs_get_bool(NVS_NS, NVS_KEY_MQTT_CMD, &mqtt_cmd) == ESP_OK)
                             ? mqtt_cmd : true;
    bool esphome;
    s_cfg.esphome_enabled = hal_nvs_get_bool(NVS_NS, NVS_KEY_ESPHOME, &esphome) == ESP_OK && esphome;

    {
        bool b;
        uint32_t tmp;
        s_cfg.sched_enabled  = (hal_nvs_get_bool(NVS_NS, NVS_KEY_SCHED_EN,      &b)   == ESP_OK) && b;
        s_cfg.sched_start_min = (hal_nvs_get_u32(NVS_NS, NVS_KEY_SCHED_START,   &tmp) == ESP_OK
                                  && tmp < 1440) ? (uint16_t)tmp : 0;
        s_cfg.sched_stop_en  = (hal_nvs_get_bool(NVS_NS, NVS_KEY_SCHED_STOP_EN, &b)   == ESP_OK) && b;
        s_cfg.sched_stop_min  = (hal_nvs_get_u32(NVS_NS, NVS_KEY_SCHED_STOP,    &tmp) == ESP_OK
                                  && tmp < 1440) ? (uint16_t)tmp : 360;
    }

    {
        bool b;
        s_cfg.auto_start = (hal_nvs_get_bool(NVS_NS, NVS_KEY_AUTO_START, &b) == ESP_OK) && b;
    }

    {
        uint32_t tmp;
        s_cfg.psu_transport = (hal_nvs_get_u32(NVS_NS, NVS_KEY_PSU_TRANS, &tmp) == ESP_OK && tmp <= 2)
                              ? (uint8_t)tmp : 0;
        size_t mac_len = 6;
        s_cfg.psu_paired = (hal_nvs_get_blob(NVS_NS, NVS_KEY_PSU_MAC,
                                             s_cfg.psu_peer_mac, &mac_len) == ESP_OK && mac_len == 6);
        size_t al = sizeof s_cfg.ble_addr;
        s_cfg.ble_set = (hal_nvs_get_blob(NVS_NS, NVS_KEY_BLE_ADDR, s_cfg.ble_addr, &al) == ESP_OK
                         && al == sizeof s_cfg.ble_addr);
        if (hal_nvs_get_str(NVS_NS, NVS_KEY_BLE_NAME, s_cfg.ble_name, sizeof s_cfg.ble_name) != ESP_OK)
            s_cfg.ble_name[0] = '\0';
        bool b;
        s_cfg.ble_control = s_cfg.ble_set && (hal_nvs_get_bool(NVS_NS, NVS_KEY_BLE_CTL, &b) == ESP_OK) && b;
        s_cfg.ble_own12v = (hal_nvs_get_bool(NVS_NS, NVS_KEY_BLE_OWN12V, &b) == ESP_OK) && b;
        uint32_t da;
        s_cfg.ble_outlet_da = hal_nvs_get_u32(NVS_NS, NVS_KEY_BLE_OUTLET, &da) == ESP_OK && da <= 630 ? (uint16_t)da : 150;
        s_cfg.ble_outlet110_da = hal_nvs_get_u32(NVS_NS, NVS_KEY_BLE_OUTLET110, &da) == ESP_OK && da >= 50 && da <= 630 ? (uint16_t)da : 0;
    }

    {
        // 沒有這幾個鍵（OTA 上來的舊機器）= 中文、動畫全開、5 分鐘烏龜螢幕保護
        uint32_t tmp;
        s_cfg.oled_lang = (hal_nvs_get_u32(NVS_NS, NVS_KEY_OLED_LANG, &tmp) == ESP_OK && tmp <= OLED_LANG_EN)
                          ? (uint8_t)tmp : OLED_LANG_ZH;
        s_cfg.oled_anim = (hal_nvs_get_u32(NVS_NS, NVS_KEY_OLED_ANIM, &tmp) == ESP_OK && tmp <= OLED_ANIM_MAX)
                          ? (uint8_t)tmp : OLED_ANIM_BOTH;
        s_cfg.ss_min    = (hal_nvs_get_u32(NVS_NS, NVS_KEY_SS_MIN, &tmp) == ESP_OK && OLED_SS_MIN_VALID(tmp))
                          ? (uint8_t)tmp : 5;
        s_cfg.ss_style  = (hal_nvs_get_u32(NVS_NS, NVS_KEY_SS_STYLE, &tmp) == ESP_OK && tmp <= OLED_SS_DARK)
                          ? (uint8_t)tmp : OLED_SS_TURTLE;
    }

    ESP_LOGI(TAG, "device: id=%s name=\"%s\"", s_cfg.device_id, s_cfg.device_name);
    ESP_LOGI(TAG, "loaded: V=%u A=%u SOC=%d beacon=%d auto_v=%d stop=%d stpV=%u timer=%u",
             s_cfg.max_voltage_01v, s_cfg.max_current_01a, s_cfg.target_soc,
             (int)s_cfg.beacon_unlocked, (int)s_cfg.auto_voltage,
             (int)s_cfg.stop_mode, s_cfg.stop_voltage_01v, s_cfg.charge_timer_min);
    return ESP_OK;
}

const charger_config_t *config_svc_get(void)
{
    return &s_cfg;
}

esp_err_t config_svc_set_device_name(const char *name)
{
    if (!name) return ESP_ERR_INVALID_ARG;
    CFG_WRITE_BEGIN();
    strncpy(s_cfg.device_name, name, sizeof(s_cfg.device_name) - 1);
    s_cfg.device_name[sizeof(s_cfg.device_name) - 1] = '\0';
    CFG_WRITE_END();
    return hal_nvs_set_str(NVS_NS, NVS_KEY_DEV_NAME, s_cfg.device_name);
}

esp_err_t config_svc_set_charging(uint16_t v_01v, uint16_t a_01a, int8_t soc)
{
    CFG_WRITE_BEGIN();
    s_cfg.max_voltage_01v = v_01v;
    s_cfg.max_current_01a = a_01a;
    s_cfg.target_soc      = soc;
    CFG_WRITE_END();
    esp_err_t r = hal_nvs_set_u32(NVS_NS, NVS_KEY_MAX_V, v_01v);
    r |= hal_nvs_set_u32(NVS_NS, NVS_KEY_MAX_A, a_01a);
    r |= hal_nvs_set_i32(NVS_NS, NVS_KEY_SOC, soc);
    return r;
}

esp_err_t config_svc_set_wifi(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0]) return ESP_OK;
    return config_svc_wifi_add(ssid, pass);
}

// 清單改了：寫 NVS，第一組同步到 s_cfg 與舊的 wifi_ssid／wifi_pass（降版也連得上）
static esp_err_t wifi_commit(const wifi_list_t *l)
{
    CFG_WRITE_BEGIN();
    s_wifi = *l;
    strcpy(s_cfg.wifi_ssid, l->e[0].ssid);
    strcpy(s_cfg.wifi_pass, l->e[0].pass);
    s_wifi_gen++;
    CFG_WRITE_END();
    esp_err_t r = hal_nvs_set_blob(NVS_NS, NVS_KEY_WIFI_NETS, l, sizeof(*l));
    r |= hal_nvs_set_str(NVS_NS, NVS_KEY_SSID, l->e[0].ssid);
    r |= hal_nvs_set_str(NVS_NS, NVS_KEY_PASS, l->e[0].pass);
    return r;
}

void config_svc_wifi_get(wifi_list_t *out)
{
    CFG_WRITE_BEGIN();
    *out = s_wifi;
    CFG_WRITE_END();
}

uint32_t config_svc_wifi_gen(void)
{
    return s_wifi_gen;
}

esp_err_t config_svc_wifi_add(const char *ssid, const char *pass)
{
    // 485 bytes：放 static，不吃呼叫端（httpd）的堆疊。只有 httpd 會改清單
    static wifi_list_t l;
    config_svc_wifi_get(&l);
    wifi_list_err_t e = wifi_list_add(&l, ssid, pass);
    if (e == WIFI_LIST_FULL)    return ESP_ERR_NO_MEM;
    if (e != WIFI_LIST_OK)      return ESP_ERR_INVALID_ARG;
    return wifi_commit(&l);
}

esp_err_t config_svc_wifi_remove(const char *ssid)
{
    static wifi_list_t l;
    config_svc_wifi_get(&l);
    if (wifi_list_remove(&l, ssid) != WIFI_LIST_OK) return ESP_ERR_NOT_FOUND;
    return wifi_commit(&l);
}

void config_svc_get_ap_pass(char out[WIFI_PASS_MAX_LEN + 1])
{
    CFG_WRITE_BEGIN();
    strcpy(out, s_ap_pass);
    CFG_WRITE_END();
}

esp_err_t config_svc_set_ap_pass(const char *pass)
{
    size_t n = pass ? strlen(pass) : 0;
    if (n < 8 || n > WIFI_PASS_MAX_LEN) return ESP_ERR_INVALID_ARG;
    for (size_t i = 0; i < n; i++)
        if (pass[i] < 0x21 || pass[i] > 0x7E) return ESP_ERR_INVALID_ARG;   // 可見 ASCII，不含空白
    CFG_WRITE_BEGIN();
    strcpy(s_ap_pass, pass);
    CFG_WRITE_END();
    return hal_nvs_set_str(NVS_NS, NVS_KEY_AP_PASS, pass);
}

esp_err_t config_svc_set_sta_enabled(bool enabled)
{
    CFG_WRITE_BEGIN();
    s_cfg.sta_enabled = enabled;
    CFG_WRITE_END();
    return hal_nvs_set_bool(NVS_NS, NVS_KEY_STA_EN, enabled);
}

esp_err_t config_svc_set_beacon(bool unlocked)
{
    s_cfg.beacon_unlocked = unlocked;
    return hal_nvs_set_bool(NVS_NS, NVS_KEY_BEACON, unlocked);
}

esp_err_t config_svc_set_auto_voltage(bool enabled)
{
    s_cfg.auto_voltage = enabled;
    return hal_nvs_set_bool(NVS_NS, NVS_KEY_AUTO_V, enabled);
}

esp_err_t config_svc_set_stop(stop_mode_t mode, uint16_t stop_voltage_01v, uint16_t charge_timer_min)
{
    CFG_WRITE_BEGIN();
    s_cfg.stop_mode        = mode;
    s_cfg.stop_voltage_01v = stop_voltage_01v;
    s_cfg.charge_timer_min = charge_timer_min;
    CFG_WRITE_END();
    esp_err_t r = hal_nvs_set_u32(NVS_NS, NVS_KEY_STOP_M, (uint32_t)mode);
    r |= hal_nvs_set_u32(NVS_NS, NVS_KEY_STOP_V, stop_voltage_01v);
    r |= hal_nvs_set_u32(NVS_NS, NVS_KEY_TIMER_M, charge_timer_min);
    return r;
}

esp_err_t config_svc_set_oled(uint8_t lang, uint8_t anim, uint8_t ss_min, uint8_t ss_style)
{
    if (lang > OLED_LANG_EN || anim > OLED_ANIM_MAX || !OLED_SS_MIN_VALID(ss_min) || ss_style > OLED_SS_DARK)
        return ESP_ERR_INVALID_ARG;
    CFG_WRITE_BEGIN();
    s_cfg.oled_lang = lang;
    s_cfg.oled_anim = anim;
    s_cfg.ss_min    = ss_min;
    s_cfg.ss_style  = ss_style;
    CFG_WRITE_END();
    esp_err_t r = hal_nvs_set_u32(NVS_NS, NVS_KEY_OLED_LANG, lang);
    r |= hal_nvs_set_u32(NVS_NS, NVS_KEY_OLED_ANIM, anim);
    r |= hal_nvs_set_u32(NVS_NS, NVS_KEY_SS_MIN, ss_min);
    r |= hal_nvs_set_u32(NVS_NS, NVS_KEY_SS_STYLE, ss_style);
    return r;
}

esp_err_t config_svc_set_stop_energy(uint16_t wh)
{
    if (wh < STOP_ENERGY_MIN_WH || wh > STOP_ENERGY_MAX_WH) return ESP_ERR_INVALID_ARG;
    CFG_WRITE_BEGIN();
    s_cfg.stop_energy_wh = wh;
    CFG_WRITE_END();
    return hal_nvs_set_u32(NVS_NS, NVS_KEY_STOP_E, wh);
}

esp_err_t config_svc_set_notify_url(const char *url)
{
    CFG_WRITE_BEGIN();
    strncpy(s_cfg.notify_url, url, sizeof(s_cfg.notify_url) - 1);
    s_cfg.notify_url[sizeof(s_cfg.notify_url) - 1] = '\0';
    CFG_WRITE_END();
    return hal_nvs_set_str(NVS_NS, NVS_KEY_NOTIFY, s_cfg.notify_url);
}

esp_err_t config_svc_set_mqtt_cmd(bool enabled)
{
    CFG_WRITE_BEGIN();
    s_cfg.mqtt_cmd_enabled = enabled;
    CFG_WRITE_END();
    return hal_nvs_set_bool(NVS_NS, NVS_KEY_MQTT_CMD, enabled);
}

esp_err_t config_svc_set_esphome(bool enabled)
{
    CFG_WRITE_BEGIN();
    s_cfg.esphome_enabled = enabled;
    CFG_WRITE_END();
    return hal_nvs_set_bool(NVS_NS, NVS_KEY_ESPHOME, enabled);
}

esp_err_t config_svc_set_mqtt(const char *broker_url, const char *topic_prefix)
{
    CFG_WRITE_BEGIN();
    strncpy(s_cfg.mqtt_broker_url,   broker_url,    sizeof(s_cfg.mqtt_broker_url) - 1);
    strncpy(s_cfg.mqtt_topic_prefix, topic_prefix,  sizeof(s_cfg.mqtt_topic_prefix) - 1);
    s_cfg.mqtt_broker_url[sizeof(s_cfg.mqtt_broker_url) - 1]     = '\0';
    s_cfg.mqtt_topic_prefix[sizeof(s_cfg.mqtt_topic_prefix) - 1] = '\0';
    CFG_WRITE_END();
    esp_err_t r = hal_nvs_set_str(NVS_NS, NVS_KEY_MQTT_URL,   s_cfg.mqtt_broker_url);
    r |= hal_nvs_set_str(NVS_NS, NVS_KEY_MQTT_TOPIC, s_cfg.mqtt_topic_prefix);
    return r;
}

esp_err_t config_svc_set_scheduler(bool enabled, uint16_t start_min, bool stop_en, uint16_t stop_min)
{
    CFG_WRITE_BEGIN();
    s_cfg.sched_enabled   = enabled;
    s_cfg.sched_start_min = start_min;
    s_cfg.sched_stop_en   = stop_en;
    s_cfg.sched_stop_min  = stop_min;
    CFG_WRITE_END();
    esp_err_t r = hal_nvs_set_bool(NVS_NS, NVS_KEY_SCHED_EN,      enabled);
    r |= hal_nvs_set_u32(NVS_NS, NVS_KEY_SCHED_START,   start_min);
    r |= hal_nvs_set_bool(NVS_NS, NVS_KEY_SCHED_STOP_EN, stop_en);
    r |= hal_nvs_set_u32(NVS_NS, NVS_KEY_SCHED_STOP,    stop_min);
    return r;
}

esp_err_t config_svc_set_auto_start(bool enabled)
{
    s_cfg.auto_start = enabled;
    return hal_nvs_set_bool(NVS_NS, NVS_KEY_AUTO_START, enabled);
}

esp_err_t config_svc_set_psu(uint8_t transport, const uint8_t *peer_mac_6, bool paired)
{
    uint8_t mac[6];
    if (peer_mac_6) memcpy(mac, peer_mac_6, 6);   // 呼叫端可能傳入 &s_cfg.psu_peer_mac 本身

    CFG_WRITE_BEGIN();
    s_cfg.psu_transport = transport;
    s_cfg.psu_paired    = paired;
    if (peer_mac_6) memcpy(s_cfg.psu_peer_mac, mac, 6);
    CFG_WRITE_END();

    esp_err_t r = hal_nvs_set_u32(NVS_NS, NVS_KEY_PSU_TRANS, transport);
    if (peer_mac_6) r |= hal_nvs_set_blob(NVS_NS, NVS_KEY_PSU_MAC, mac, 6);
    return r;
}

void config_svc_get_ble_pass(char out[33])
{
    if (hal_nvs_get_str(NVS_NS, NVS_KEY_BLE_PASS, out, 33) != ESP_OK) out[0] = '\0';
}

esp_err_t config_svc_set_ble(const uint8_t *addr_7, const char *name, const char *pass)
{
    // 換裝置、換密碼都把控制關掉：每一台都要重新做過假負載測試才打開。先關再改，中途斷電也不會留著開
    esp_err_t r = config_svc_set_ble_control(false);
    if (addr_7) {
        r |= hal_nvs_set_blob(NVS_NS, NVS_KEY_BLE_ADDR, addr_7, 7);
        r |= hal_nvs_set_str(NVS_NS, NVS_KEY_BLE_NAME, name);
        r |= hal_nvs_set_str(NVS_NS, NVS_KEY_BLE_PASS, pass);
    } else {
        r |= hal_nvs_set_blob(NVS_NS, NVS_KEY_BLE_ADDR, "", 1);    // 長度不是 7 = 沒有裝置
        r |= hal_nvs_set_str(NVS_NS, NVS_KEY_BLE_PASS, "");
    }
    CFG_WRITE_BEGIN();
    s_cfg.ble_set = addr_7 != NULL;
    if (addr_7) memcpy(s_cfg.ble_addr, addr_7, 7);
    strlcpy(s_cfg.ble_name, addr_7 ? name : "", sizeof s_cfg.ble_name);
    CFG_WRITE_END();
    return r;
}

esp_err_t config_svc_set_ble_control(bool on)
{
    s_cfg.ble_control = on;
    return hal_nvs_set_bool(NVS_NS, NVS_KEY_BLE_CTL, on);
}

esp_err_t config_svc_set_ble_outlet(uint16_t da)
{
    s_cfg.ble_outlet_da = da;
    return hal_nvs_set_u32(NVS_NS, NVS_KEY_BLE_OUTLET, da);
}

esp_err_t config_svc_set_ble_outlet110(uint16_t da)
{
    s_cfg.ble_outlet110_da = da;
    return hal_nvs_set_u32(NVS_NS, NVS_KEY_BLE_OUTLET110, da);
}

esp_err_t config_svc_set_ble_own12v(bool on)
{
    s_cfg.ble_own12v = on;
    return hal_nvs_set_bool(NVS_NS, NVS_KEY_BLE_OWN12V, on);
}

bool config_svc_get_psu_ltk(uint8_t ltk_32[32])
{
    size_t len = 32;
    return hal_nvs_get_blob(NVS_NS, NVS_KEY_PSU_LTK, ltk_32, &len) == ESP_OK && len == 32;
}

esp_err_t config_svc_set_psu_pairing(const uint8_t peer_mac_6[6], const uint8_t ltk_32[32])
{
    // 先寫金鑰再寫 MAC：中途斷電時最多留下「有金鑰沒 MAC」—— 視同未配對，
    // 而不會變成「新 MAC 配上舊金鑰」。
    esp_err_t r = hal_nvs_set_blob(NVS_NS, NVS_KEY_PSU_LTK, ltk_32, 32);
    r |= config_svc_set_psu(1 /* ESP-NOW */, peer_mac_6, true);
    return r;
}

static volatile uint16_t s_volt_over_01v;

void config_svc_set_volt_over(uint16_t v_01v)
{
    if (v_01v && !s_volt_over_01v)
        ESP_LOGW(TAG, "auto-voltage: PSU reads %u.%uV, above this board's limit",
                 v_01v / 10, v_01v % 10);
    s_volt_over_01v = v_01v;
}

uint16_t config_svc_volt_over(void)
{
    return s_volt_over_01v;
}

void config_svc_override_voltage(uint16_t v_01v)
{
    s_cfg.max_voltage_01v = v_01v;
    ESP_LOGI(TAG, "auto-voltage: max_v overridden to %u.%uV", v_01v / 10, v_01v % 10);
}
