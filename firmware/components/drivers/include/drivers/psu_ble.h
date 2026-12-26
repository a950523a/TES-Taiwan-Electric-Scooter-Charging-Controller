#pragma once
// 藍牙電源控制板的連線（NimBLE central）。協定與控制規則在 ccb_link.c，這裡只管掃描、連線、收送。
// 只有「電源連線方式」選藍牙時才啟動；沒選時 psu_ble_release() 把藍牙保留的記憶體還給系統。
#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>
#include "drivers/ccb_link.h"

#define PSU_BLE_NAME_MAX   24
#define PSU_BLE_FOUND_MAX  8

typedef struct {
    uint8_t addr[7];                 // [0] 位址類型，[1..6] 位址（NimBLE 的順序，低位在前）
    char    name[PSU_BLE_NAME_MAX];
    int8_t  rssi;
} psu_ble_found_t;

typedef enum {
    PSU_BLE_IDLE = 0,       // 還沒選裝置
    PSU_BLE_CONNECTING,     // 找裝置、連線、找服務
    PSU_BLE_LOGIN,
    PSU_BLE_READY,
    PSU_BLE_AUTH_FAILED,    // 密碼錯，等使用者改
} psu_ble_state_t;

typedef struct {
    bool            running;         // 藍牙已啟動
    bool            scanning;
    psu_ble_state_t state;
    ccb_err_t       err;
    bool            ready;           // 已登入而且讀值新鮮
    bool            target_ok;       // 設定值已寫入並讀回確認
    bool            control;         // 充電流程可以設定它（使用者在網頁打開）
    bool            testing;         // 正在做設定測試
    int8_t          rssi;
    uint32_t        n_conn, n_writes;
    ccb_data_t      d;
} psu_ble_info_t;

// addr_7 = NULL：還沒選裝置。要在 WiFi 啟動之後呼叫
esp_err_t psu_ble_start      (const uint8_t *addr_7, const char *password, bool control);
void      psu_ble_release    (void);

// 以下可從任何任務呼叫，都不會卡住
void      psu_ble_select     (const uint8_t *addr_7, const char *password);   // NULL = 忘記裝置
void      psu_ble_set_control(bool on);                                       // 關掉時不再寫任何設定
void      psu_ble_set_voltage(float v);      // 充電流程用；control 關著時只會結束測試，不會寫
void      psu_ble_set_current(float a);
void      psu_ble_test       (float v, float a);   // 手動測試：不管 control，直接設定
void      psu_ble_test_end   (void);
void      psu_ble_power      (bool on);            // 開關電源輸出，送一次。關閉前呼叫端要確認控制器不是靠它供電
void      psu_ble_reconnect  (void);               // 斷開後自動重連；充電中會照斷線保護停止
void      psu_ble_scan       (void);               // 掃 6 秒
int       psu_ble_found      (psu_ble_found_t *out, int max);
psu_ble_info_t psu_ble_get   (void);
