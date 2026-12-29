#pragma once
// 藍牙電源控制板（名稱開頭 "CAN_" 的新版二進位協定）的連線邏輯：登入、讀值、設定電壓電流。
// 純 C、零相依，不碰藍牙堆疊與時鐘 —— 藍牙收送在 psu_ble.c，主機測試在 test/test_ccb_link.c。
//
// 安全前提（2026-12-26 使用者實測）：**藍牙斷線後控制板會繼續輸出**。所以
//   · 斷線不等於停機：充電中斷線由狀態機開主繼電器（FAULT_SRC_PSU_LOST）
//   · 目標值留著；重新連上的第一件事就是把它（故障後是最低電流）寫進去並讀回確認
//   · 停機是「電流降到最低」，不是關掉輸出：控制器的 12 V 從同一條輸出降壓而來，關輸出 = 自己斷電
// 即時資料約 1 秒一筆，不能當快速保護。
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CCB_PASS_MAX         32
#define CCB_TX_MAX           (1 + CCB_PASS_MAX)
// 我們不另外設電流上限（使用者 2026-12-27）：上限 = 可用功率 ÷ 輸出電壓（psu_driver_current_cap_01a），
// 寫入時只再套控制板自己回報的最大電流 —— 超過它控制板不會收
#define CCB_I_FLOOR_CA       100     // 「0 A」實際寫 1.00 A：控制器自己要從這條輸出取電。控制板的下限更高就用它的（實機 2 A）

#define CCB_LIVE_TIMEOUT_MS  4000u   // 這麼久沒有有效讀值 = 斷線
#define CCB_LOGIN_TIMEOUT_MS 4000u
#define CCB_TX_GAP_MS        100u    // 指令間隔
#define CCB_RAISE_GAP_MS     2000u   // 調高電流的最短間隔（調低不等）
#define CCB_READBACK_MS      300u    // 寫入後多久讀回
#define CCB_READBACK_TMO_MS  1500u
#define CCB_CONFIRM_TMO_MS   6000u   // 這麼久還讀不回目標值 = 控制失敗
#define CCB_RECHECK_MS       30000u  // 控制中定期讀回，抓「被別處改掉」

typedef enum {
    CCB_OFF = 0,      // 藍牙沒連上
    CCB_HELLO,        // 送出裝置資訊要求
    CCB_LOGIN,        // 等登入結果
    CCB_READY,
    CCB_AUTH_FAILED,  // 密碼錯：不自動重試，等使用者改密碼
} ccb_state_t;

typedef enum {
    CCB_ERR_NONE = 0,
    CCB_ERR_AUTH,       // 密碼錯
    CCB_ERR_LOGIN_TMO,  // 登入沒有回應
    CCB_ERR_NO_DATA,    // 沒有有效讀值（含控制板回報 CAN 通訊異常）
    CCB_ERR_SET,        // 寫入設定後讀不回來
    CCB_ERR_RANGE,      // 目標電壓低於控制板下限，沒有寫
} ccb_err_t;

typedef struct {
    // ── 即時讀值 ──
    bool     live_ok;          // 曾收到有效讀值，而且還新鮮
    uint32_t live_ms;          // 最後一筆有效讀值的時間
    uint8_t  board_state;      // 控制板狀態碼
    bool     can_ok;           // 控制板與模組的 CAN 通訊
    float    v, a, temp_c, in_v, in_a;
    uint8_t  fault[8];
    // ── 裝置與設定 ──
    bool     info_known;
    uint8_t  proto_type;
    uint16_t fw_x100;
    bool     settings_known;
    uint8_t  group;            // 使用中的快捷組 1–4
    uint16_t set_v_cv, set_i_ca;            // 讀回的設定值
    uint16_t i_min_ca, i_max_ca, v_min_cv, v_max_cv;
    uint16_t p_limit_w;        // 控制板上設定的最大功率，只讀不寫；0 = 沒有限制或讀不到
} ccb_data_t;

typedef struct {
    ccb_state_t state;
    ccb_err_t   err;
    bool        drop;          // 要求藍牙層斷線重連（讀完由藍牙層呼叫 ccb_on_disconnect）
    char        pass[CCB_PASS_MAX + 1];
    ccb_data_t  d;

    uint32_t    state_ms, last_tx_ms;
    uint8_t     hello_step;

    // 目標（跨斷線保留）。v = 0 表示還沒指定電壓：沿用控制板目前的設定
    bool        want;
    uint16_t    want_v_cv, want_i_ca;       // 呼叫端要求的原始值
    // 寫入與讀回
    bool        write_due, wait_read, read_sent;
    uint16_t    sent_v_cv, sent_i_ca;
    uint32_t    write_ms, read_ms, unconf_ms, raise_ms, recheck_ms;
    bool        confirmed;
    // 開關輸出（使用者手動；狀態機不用，見檔頭）
    int8_t      power_req;     // -1 無、0 關、1 開
    uint32_t    n_writes;      // 寫了幾次設定（看會不會太常寫）
} ccb_t;

void ccb_init         (ccb_t *c, const char *password);
void ccb_set_password (ccb_t *c, const char *password);   // 清掉 AUTH_FAILED
void ccb_on_connect   (ccb_t *c, uint32_t now_ms);        // 通知已訂閱完成
void ccb_on_disconnect(ccb_t *c, ccb_err_t why);
void ccb_on_notify    (ccb_t *c, const uint8_t *p, size_t n, uint32_t now_ms);

// 目標設定（0.01 V、0.01 A）。每 tick 呼叫都行，值沒變不會重送。v_cv = 0 = 不改電壓
void ccb_set_target   (ccb_t *c, uint16_t v_cv, uint16_t i_ca);
void ccb_clear_target (ccb_t *c);                          // 不再管設定值；控制板留在目前的值
void ccb_request_power(ccb_t *c, bool on);                  // 送一次，斷線就作廢
bool ccb_output_off   (uint8_t board_state);               // 控制板回報輸出已關閉
// 目標已寫入而且讀回相符（沒有目標時 = 已登入且讀得到值）
bool ccb_target_ok    (const ccb_t *c);

// 推進計時；回傳要送出的位元組數（0 = 這一拍沒有），內容在 out（至少 CCB_TX_MAX）
size_t ccb_tick       (ccb_t *c, uint32_t now_ms, uint8_t *out);

// 要求值 → 實際寫進去的值：電流往下取到 0.5 A 一階（不超過車端請求）、不低於下限；電壓往下取到 0.1 V
uint16_t ccb_quantize_i(const ccb_data_t *d, uint16_t i_ca);
uint16_t ccb_quantize_v(const ccb_data_t *d, uint16_t v_cv);   // 0 = 低於控制板下限，不能設

// AC 是 220 V 插座嗎（false = 110 V，或讀不到、或電壓異常偏低）。充電中只會從 true 變 false
typedef struct { bool high, low; uint32_t low_ms; } ccb_ac_t;   // 全 0 = 還不知道
bool ccb_ac_high(ccb_ac_t *t, float in_v, float out_a, uint32_t now_ms);
bool ccb_ac_normal(float in_v);   // 在 110 或 220 V 的正常範圍內

// 可用功率（W，DC 輸出）：110 或 220 V（用讀到的 AC 電壓分辨）× 插座電流上限 × 效率，和控制板設定的最大功率取小。0 = 兩個都不限
// outlet_da：插座電流上限 0.1 A，0 = 專用迴路不限
uint16_t ccb_power_w(bool ac_high, uint16_t outlet_da, uint16_t board_limit_w);

// 實際用的插座上限（0.1 A，0 = 不限）。220 V 用 outlet_da。110 V（和讀不到電壓時）：
// 使用者設了 outlet110_da 就照它，沒設（0）= outlet_da 但最高 CCB_OUTLET110_DEF_DA
#define CCB_OUTLET110_DEF_DA 160
uint16_t ccb_outlet_da(bool ac_high, uint16_t outlet_da, uint16_t outlet110_da);

bool ccb_name_supported(const char *name);
const char *ccb_state_text(uint8_t board_state);   // 控制板狀態碼的中文說明
