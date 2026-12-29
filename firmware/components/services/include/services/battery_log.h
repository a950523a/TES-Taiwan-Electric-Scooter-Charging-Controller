#pragma once
// battery_log.h — 依電池編號記錄每次充電的容量估算、單體內阻、單體壓差、溫度，看電池老化的趨勢
//
// 編號與電池數值來自 vehicle_ext 擷取的標準外訊框（實車 2026-12-25 推測出來的，不是規範）：
//   0x623＋0x624  16 bytes ASCII 編號（跟著電池走，換電池就變）
//   0x625  byte 1-2 電池總電壓（0.1 V，小端）、byte 4／5 最高／最低單體 mV 的末兩位、byte 6 溫度 °C
// 沒有這幾個 ID、或 0x625 的總電壓跟充電樁量到的差太多（別家車的同 ID 不同意思）就不記。
// ⚠️ 只供顯示，不得拿來影響充電判斷。

#include "services/vehicle_ext.h"
#include <stdbool.h>
#include <stdint.h>

#define BATT_ID_LEN   17
#define BATT_MAX      6        // 電池數；滿了丟掉最久沒充的那顆
#define BATT_RECS     24       // 全部電池合計
#define BATT_WARN_R     0x01   // 內阻比最早的紀錄明顯變大
#define BATT_WARN_DV    0x02   // 單體壓差明顯變大
#define BATT_F_MEASURED 0x01   // 電流是量到的；沒有 = 用設定值估的
#define BATT_F_APPROX   0x02   // 量到的電流只是約略（藍牙控制板）

typedef struct {
    uint32_t session_id;
    uint32_t start_epoch;      // 0 = 沒對到時
    uint16_t ah_100;           // 充入 0.01 Ah
    uint16_t cap_10;           // 推算滿電容量 0.1 Ah；0 = SOC 變化太小、沒算
    uint16_t rcell_100;        // 單體內阻 0.01 mΩ（電流變化後 20 秒）；0 = 沒量到
    uint8_t  batt;             // 哪一顆（batt[] 的索引）
    uint8_t  soc0, soc1;
    uint8_t  dv_max, dv_soc;   // 最大單體壓差 mV（只有末兩位可算，≥ 100 mV 分不出來）與當時 SOC
    int8_t   temp_max;         // °C
    uint8_t  flags;
    uint8_t  _pad;
} batt_rec_t;                  // 24 bytes

typedef struct {
    char     id[BATT_ID_LEN];
    uint8_t  _pad;
    uint16_t rated_10;         // 額定 0.1 Ah，使用者填；0 = 沒填
} batt_t;                      // 20 bytes

typedef struct {
    uint8_t    n_batt, n_rec;
    uint8_t    _pad[2];
    batt_t     batt[BATT_MAX];
    batt_rec_t rec[BATT_RECS]; // 由舊到新
} batt_book_t;                 // 700 bytes

// 一次充電的累計。每秒餵一次
typedef struct {
    char     id[BATT_ID_LEN];
    bool     bad;              // 0x625 對不上：這輪不記
    uint8_t  mismatch;
    bool     have_soc;
    uint8_t  soc0, soc;
    uint8_t  soc_a, soc_b;     // 容量用：第一次與最近一次「SOC 跳一格」那一刻
    float    ah_a, ah_b;
    bool     edge_a;
    float    ah;
    uint8_t  dv_max, dv_soc;
    int8_t   temp_max;
    bool     measured;
    // 內阻：電流變化前後的單體電壓
    bool     ref_ok;           // ref_mv／ref_i 有效
    uint8_t  hold;             // 目前電流已經穩定幾秒
    float    ref_i, last_i;
    float    ref_mv;           // 末兩位（0-100）的平均
    uint8_t  step_s;           // 電流變化後過了幾秒；0 = 沒有在量
    float    best_di, rcell;   // mΩ
} batt_acc_t;

// ── 純邏輯（主機測試用）──
bool batt_parse_id(const vehicle_ext_t *t, char out[BATT_ID_LEN]);
void batt_acc_start(batt_acc_t *a);
void batt_acc_tick(batt_acc_t *a, const vehicle_ext_t *t, uint32_t now_ms, bool charging, uint8_t soc,
                   float volt, float amp, float ah, bool measured);
bool batt_acc_finish(const batt_acc_t *a, batt_rec_t *out);                 // false = 沒東西可記
void batt_book_add(batt_book_t *b, const char *id, const batt_rec_t *r);    // r->batt 由這裡填
bool batt_id_ok(const char *id);
void batt_book_set_rated(batt_book_t *b, const char *id, uint16_t rated_10);  // 沒充過的電池也能先填
uint8_t batt_book_warn(const batt_book_t *b, int k);                        // BATT_WARN_*
bool batt_book_valid(const batt_book_t *b);

// ── 全域的那一份（韌體用）──
void battery_log_init(void);
void battery_log_session_start(void);                                       // task_tes_sm
void battery_log_tick(uint32_t now_ms, bool charging, uint8_t soc, float volt, float amp, float ah, bool measured);
void battery_log_session_end(uint32_t session_id, bool approx);                       // task_tes_sm：結束，等存檔
void battery_log_save(uint32_t start_epoch);                                // task_log：寫 NVS
void battery_log_set_epoch(uint32_t session_id, uint32_t start_epoch);      // task_log：補開始時間
void battery_log_get(batt_book_t *out, char cur_id[BATT_ID_LEN]);           // cur_id：這輪連著的電池，沒有 = ""
bool battery_log_set_rated(const char *id, uint16_t rated_10);
