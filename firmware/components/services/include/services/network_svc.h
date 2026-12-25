#pragma once
#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// WiFi + HTTP server service.
// When no SSID configured: opens "TES-Charger-<id>" AP at 192.168.4.1.
// When SSID configured: STA mode + mDNS hostname tes-<id>.local
//                       (plus a "tes-charger.local" alias for single-device setups).
// <id> = last 3 bytes of the MAC, so two units on one LAN never collide.
// REST API: GET /status, GET /config, POST /config, POST /start, POST /stop.

esp_err_t network_svc_init        (void);
void      network_svc_start       (void);
bool      network_svc_is_connected(void);
bool      network_svc_is_ap_mode  (void);   // 熱點開著（可能同時連著 WiFi）
// 有存 WiFi、STA 開著、還沒連上（含重試之間的空檔）—— OLED 的「搜尋中」轉圈
bool      network_svc_is_searching(void);
// 連著路由器時填入目前的 RSSI（dBm）並回傳 true；沒連上回傳 false
bool      network_svc_get_rssi    (int8_t *rssi);
// task_network 每 100 ms 呼叫：掃描找記住的 WiFi、連不上時開熱點（2026-10-17）
void      network_svc_wifi_tick   (void);
void      network_svc_get_ip_str  (char *buf, size_t len);

// 本機唯一的 mDNS 主機名（不含 .local），例如 "tes-a1b2c3"
void      network_svc_get_hostname(char *buf, size_t len);
// 顯示名稱：使用者取的名字，沒取就是 "TES Charger <id>"
void      network_svc_get_friendly_name(char *buf, size_t len);
bool      network_svc_mdns_ready  (void);   // mDNS 已啟動，可以加自己的服務
