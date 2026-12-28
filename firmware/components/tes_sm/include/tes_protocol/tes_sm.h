#pragma once
// tes_sm.h — TES-0D-02-01 狀態機（純函數式，零平台依賴）
//
// 設計原則：
//   tes_sm_tick() 只讀 inputs，只寫 outputs，不呼叫任何 HAL/Driver/OS API。
//   時序由 caller 提供 tick_ms，硬體操作由 task_tes_sm.c 在 tick 後執行。
//   這樣狀態機可以在 PC 上以純 C 單元測試。
#include "tes_protocol/tes_types.h"
#include <stdint.h>
#include <stdbool.h>

// ─── 狀態機輸入（由 task_tes_sm 在每次 tick 前組裝）──────────────────────────

typedef struct {
    uint32_t tick_ms;               // 當前時間（ms），由 platform_tick_ms() 提供

    // 來自 CAN 解碼（最新一次收到的車端資料）
    tes_vehicle_status_t    vehicle_status;
    tes_vehicle_params_t    vehicle_params;
    bool                    vehicle_emergency;  // H'5F0 bit0
    // 車端 CAN 受信異常（TES-0D-02-01 12.5）：本次 session 收過車端訊框之後，
    // 超過 1 秒沒有任何 0x500/0x501/0x5F0。由 task_tes_sm 判斷（它知道收到的時間），
    // 待機時一律 false。true 時狀態機不再相信最後一幀 0x500。
    bool                    vehicle_can_lost;

    // 來自 ADC / PSU（由 hal_poll_task 更新後傳入）
    float    cp_voltage;            // V，ADS1115 量測
    uint32_t cp_sample_seq;         // 每次 cp_voltage 取得新取樣就 +1
                                    // SM 用它判斷「這是不是新資料」——tick 頻率（10ms）
                                    // 遠高於 ADC 取樣頻率（100ms），若不分辨就會把同一個
                                    // 壞取樣重複計入 cp_error_count，使去抖形同虛設。
    float    measured_voltage;      // V，輸出側電壓（繼電器閉合後）
    bool     psu_connected;         // PSU UART 連線狀態
    float    psu_voltage;           // V，PSU 回報
    float    psu_current;           // A，PSU 回報
    // 實測電流（2026-10-17）：電源節點回報了有效電流（LianMing，或只量電流的量測節點），
    // true 時 0x509、即時顯示、充電量都用 measured_current；讀到 ~0 A 時 tes_sm 的 check_no_current 會停機
    bool     current_measured;
    float    measured_current;      // A
    // 電源能不能被命令（節點接受 SET 電流）。不能命令（旋鈕電源＋量測節點）時才做硬過電流保護：
    // 可命令的電源電流由我們設定，旋鈕電源只能靠停機
    bool     psu_commandable;
    // 反應慢的可命令電源（藍牙控制板，2026-12-26）：讀值約 1 秒一筆，而且斷線後會繼續輸出。
    // true 時 ENDING 不等電流降下來、立刻斷開主繼電器（要搶在車端接觸器之前），並且照樣做過電流判斷（對車端請求，不是對最大電流設定）
    bool     psu_slow_link;
    // 要靠命令的電源還沒準備好（還沒連上，或設定值還沒寫入並讀回確認）：主繼電器先不閉合。
    // 其他電源一律 false
    bool     psu_not_ready;
    // 反應慢的電源跟不上車子這次降的電流：正常停充，之後由 slow_retry 用新電流接續（2026-12-28）。
    // 停止原因記成 STOP_REASON_BMS（車端要求造成的），接續不成時紀錄上就是這個
    bool     slow_pause;

    // 來自 config_svc（每次 tick 更新）
    uint16_t    max_voltage_01v;
    uint16_t    max_current_01a;
    int8_t      target_soc;
    stop_mode_t stop_mode;          // 充電停止條件
    uint16_t    stop_voltage_01v;   // 停止電壓（stop_mode=VOLTAGE 時有效）
    uint16_t    charge_timer_min;   // 充電時長上限（stop_mode=TIMER 時有效，分鐘）
    uint16_t    stop_energy_wh;     // 充入電量目標（stop_mode=ENERGY 時有效，Wh）
    float       session_energy_wh;  // 本次已充入的電量（Wh，task_tes_sm 累加；沒接 PSU 時是估算值）

    // 來自按鈕 / remote（atomic flags，讀後清除）
    bool start_requested;
    bool stop_requested;
    bool emergency_requested;       // 硬體緊急按鈕，不經 queue
    bool fault_clear_requested;     // 手動復歸緊急停止（設定選單觸發）

    // Beta: 自動充電模式
    bool auto_start_enabled;        // true = VP 常通 + CAN/CP 邊緣自動觸發充電
} tes_sm_inputs_t;

// ─── 狀態機輸出（由 task_tes_sm 在 tick 後執行）──────────────────────────────

typedef struct {
    // 硬體控制
    bool  relay_on;
    bool  coupler_lock;
    bool  vp_relay;

    // PSU 指令（僅在 set_psu_* 為 true 時有效）
    bool  set_psu_voltage;
    float psu_voltage_target;       // V
    bool  set_psu_current;
    float psu_current_target;       // A

    // CAN 發送請求（task 讀到 true 後立刻發送）
    bool tx_charger_status;         // H'508
    bool tx_charger_params;         // H'509
    bool tx_emergency;              // H'5F8

    tes_charger_status_t    status_508;
    tes_charger_params_t    params_509;
    tes_charger_emergency_t emergency_5f8;
} tes_sm_outputs_t;

// ─── 狀態機內部狀態（concrete struct，靜態分配，不需 heap）───────────────────

typedef struct {
    tes_state_t          state;
    tes_sm_config_t      cfg;

    // 對外發送的值（維護中間狀態以計算 delta）
    tes_charger_status_t status_508;
    tes_charger_params_t params_509;

    // 流程控制旗標
    bool             vehicle_ready;
    bool             fault_latched;
    bool             charge_complete_latched;

    // 預充電子步驟
    precharge_step_t precharge_step;
    uint32_t         relay_delay_start_ms;

    // 計時器
    uint32_t state_start_ms;
    uint32_t last_periodic_ms;
    uint32_t last_cp_seq;          // 最後處理過的 cp_sample_seq

    bool     timer_running;
    uint32_t elapsed_seconds;
    uint32_t total_seconds;
    uint32_t last_timer_ms;

    // CP 狀態（狀態機內部去抖計數）
    cp_state_t cp_state;
    uint8_t    cp_error_count;

    // 快照用 latch 數據
    float    last_valid_req_current;
    uint16_t last_vehicle_voltage_01v;
    uint16_t live_voltage_01v;
    uint16_t live_current_01a;
    uint8_t  last_fault_flags;
    uint8_t  fault_source;         // fault_source_t，enter_fault/enter_emergency 設定
    uint16_t fault_ctx_a;          // 故障當下的情境數值，意義依 fault_source 而定
    uint16_t fault_ctx_b;
    uint8_t  last_stop_reason;     // stop_reason_t，enter_ending/fault/emergency 設定
    uint8_t  soc;

    // remote control flags（由 network / web 設定，tick 內讀取後清除）
    bool remote_start;
    bool remote_stop;
    bool remote_fault_clear;

    // 緊急停止來源追蹤
    bool emergency_hw_triggered;   // true=硬體按鈕，false=車端 0x5F0
    // 上一個 session 回到 IDLE 的時刻（0 = 開機後還沒有）。session 結束後 POST_SESSION_5F0_MS 內
    // 車端 0x5F0 不當緊急停止（iE125 每次結束都會送），見 tes_sm_tick
    uint32_t     session_end_ms;
    tes_state_t  prev_tick_state;
    bool         permit_withdrawn;   // 這次 ENDING 是車端收回充電許可造成的（充到 100% 時改記成充電完成）
    bool         ending_relay_open;  // ENDING 中主繼電器已經斷了（電流降到 1 A 以下或等滿 0.5 s），不再閉合

    // 故障自動復歸逾時（enter_fault 設預設值，特定情況可覆寫）
    uint32_t   fault_timeout_ms;

    // Beta auto_start 邊緣偵測
    cp_state_t cp_prev;            // 上次 CP 更新前的狀態（偵測 OFF→ON 邊緣）
    bool       last_can_permit;    // 上一 tick 的 CAN 許可位元（偵測 0→1 邊緣）

    // ENDING 狀態繼電器延遲計時（曾為 local static，移至此處以確保 re-entrancy）
    uint32_t   relay_open_delay_ms;

    // PSU 連線模式：進入 CHARGING 時快照；true = 有 PSU，斷線須 FAULT；false = PSU-less ADC 模式
    bool       psu_session_connected;

    // 硬過電流：實測超過最大電流 + OC_HARD_MARGIN_01A 開始的時間，0 = 沒超過
    uint32_t   oc_hard_since;
    // 量不到電流（電源沒有輸出）：車端要求 ≥ NO_CURRENT_REQ_01A、實測卻 < NO_CURRENT_LOW_A 開始的時間，
    // 0 = 沒有在累計。見 tes_sm.c check_no_current()
    uint32_t   no_current_since;
    // 反應慢的電源：實測超過「車端請求與最大電流取小」+ OC_SLOW_MARGIN_01A 開始的時間，0 = 沒超過
    uint32_t   oc_slow_since;
    uint32_t oc_slow_min_ms;           // 上次又降 0.3 A 的時間
    uint16_t oc_slow_min;              // 這段期間最低的電流 (0.1 A)
} tes_sm_t;

// ─── 公開 API ────────────────────────────────────────────────────────────────

void           tes_sm_init        (tes_sm_t *sm, const tes_sm_config_t *cfg);
void           tes_sm_tick        (tes_sm_t *sm, const tes_sm_inputs_t *in, tes_sm_outputs_t *out);
tes_snapshot_t tes_sm_get_snapshot(const tes_sm_t *sm);

// 遠端控制（由 network_svc / display_svc 呼叫，thread-safe by atomic flag）
void tes_sm_request_start       (tes_sm_t *sm);
void tes_sm_request_stop        (tes_sm_t *sm);
void tes_sm_request_fault_clear (tes_sm_t *sm);
