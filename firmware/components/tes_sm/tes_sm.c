#include "tes_protocol/tes_sm.h"
#include <string.h>

// CP 電壓判斷門檻（與 V2 config.h 一致）
#define CP_OFF_MAX_V        1.9f
#define CP_ON_MIN_V         7.4f
#define CP_ON_MAX_V         13.7f
#define CP_HYSTERESIS       0.3f
#define CP_ERROR_THRESHOLD  2
// OFF 的下限。ADS1115 單端量 AIN2，0 V 附近的零點偏移與雜訊會讀出極小的負數
// （畫面四捨五入成 0.00 V）。舊版下限是 0.0：只要偏移偏負，0 V 就被判成 ERROR 並一直卡住，
// 待機時按 START 毫無反應（2026-10-08 實機回報：停止充電後按 START 沒反應，CP 顯示 0 V、判定異常）。
#define CP_OFF_MIN_V        (-0.5f)

// 充電中電壓檢查參數
#define VOLTAGE_CHECK_DELAY_MS   1000u
#define VOLTAGE_CHECK_TOLERANCE  0.1f

// CAN 週期發送間隔（協議要求 100ms ± 10ms）
#define PERIODIC_SEND_MS    100u

// session 回到 IDLE 後，這段時間內車端 0x5F0 不當緊急停止（iE125 每次結束都會送；規範給車端
// 0.5–10 s 結束 CAN 通訊，再留一點餘裕）
#define POST_SESSION_5F0_MS 15000u

// ENDING：電源可命令時，主繼電器等電流降到這以下再斷，最多等這麼久
#define ENDING_RELAY_I_A       1.0f
#define ENDING_RELAY_WAIT_MS   500u
// 硬過電流：實測超過最大電流 1.5 A 持續 1 秒 → FAULT。只在電源不能被命令時判斷
#define OC_HARD_MARGIN_01A   15u
#define OC_HARD_MS         1000u
// 量不到電流 → 停（2026-12-08，現場：充電中插座斷電，旋鈕電源停止輸出，車端接觸器沒斷，電池經充電槍
// 倒灌回電源輸出端；降壓模組接在同一條線上，控制器照樣有電、照樣回報充電中，充電停不下來）。
// 門檻與基礎款 isense_check 相同：車端請求 ≥ 2.0 A、實測 < 0.3 A 連續 10 秒
#define NO_CURRENT_REQ_01A   20u
#define NO_CURRENT_LOW_A     0.3f
#define NO_CURRENT_MS     10000u
// FAULT_SRC_PSU_LOST 的 ctx_b 標記：有這個位元 = 節點還連著，但電源沒有輸出；低 15 位是當時車端請求（0.1 A）。
// 沒有這個位元（ctx_b = 0）= 和節點失去連線
#define PSU_LOST_NO_OUTPUT   0x8000u
// 閉合主繼電器前等不到電源就緒（藍牙控制板沒連上，或設定值讀不回來）
#define PSU_LOST_NOT_READY   0x4000u
#define PSU_READY_WAIT_MS   10000u
// 反應慢的電源（in->psu_slow_link，2026-12-26）：讀值 1 秒一筆、寫入要讀回，時間都要放長。
#define OC_SLOW_MARGIN_01A     20u
#define OC_SLOW_MS           6000u
// 控制板每秒只降約 1 A，大幅降電流（10 → 3 A）6 秒降不完。電流還在降就繼續等，最久 OC_SLOW_MAX_MS；
// OC_SLOW_STALL_MS 內沒再降 0.3 A 就算停住（2026-12-26 使用者同意）
#define OC_SLOW_STALL_MS     2500u
#define OC_SLOW_MAX_MS      20000u
#define OC_SLOW_STEP_01A        3u

// ─── 私有函數原型 ──────────────────────────────────────────────────────────────

static cp_state_t  update_cp_state(tes_sm_t *sm, float cp_v);
static bool        check_battery_compatibility(tes_sm_t *sm, const tes_sm_inputs_t *in);
static void        prepare_periodic_tx(tes_sm_t *sm, const tes_sm_inputs_t *in, tes_sm_outputs_t *out);
static float       output_voltage(const tes_sm_inputs_t *in);
static uint16_t    reported_current_01a(const tes_sm_t *sm, const tes_sm_inputs_t *in, bool output_on);
static bool        check_over_current(tes_sm_t *sm, const tes_sm_inputs_t *in, tes_sm_outputs_t *out);
static bool        check_no_current(tes_sm_t *sm, const tes_sm_inputs_t *in, tes_sm_outputs_t *out);
static void        run_monitoring(tes_sm_t *sm, const tes_sm_inputs_t *in, tes_sm_outputs_t *out);
static void        update_timer(tes_sm_t *sm, const tes_sm_inputs_t *in);

// enter_*() 一律自行設定 state_start_ms —— 呼叫端不得再另外設定。
// （舊版由呼叫端負責，run_monitoring 的路徑漏設，導致 FAULT/ENDING 沿用
//   進入 CHARGING 的時間戳而立刻逾時。）
//
// ctx_a / ctx_b 是故障當下的情境數值，意義依 src 而定（見 fault_source_t）。
// 顯示層靠它把「Code:0x01」變成「車端要求 72.0V，超過設定上限 60.0V」。
static void enter_fault    (tes_sm_t *sm, tes_sm_outputs_t *out, uint32_t tick_ms,
                            uint8_t src, uint16_t ctx_a, uint16_t ctx_b);
static void enter_ending   (tes_sm_t *sm, tes_sm_outputs_t *out, uint32_t tick_ms, uint8_t reason);
static void enter_emergency(tes_sm_t *sm, tes_sm_outputs_t *out, uint32_t tick_ms,
                            uint8_t src, uint16_t ctx_a);

// 0x509 額定功率（50 W/bit，表 16 上限 12700 W）＝設定的電壓 × 電流
static uint8_t rated_power_50w(uint16_t v_01v, uint16_t i_01a)
{
    uint32_t u = (uint32_t)v_01v * i_01a / 100u / 50u;
    return (uint8_t)(u > 254u ? 254u : u);
}

// ─── 公開 API ─────────────────────────────────────────────────────────────────

// 握手期間先設的小電流：最多 5 A，也不能超過使用者設的上限（設 3 A 時不能從 5 A 開始）
static float start_current(const tes_sm_inputs_t *in)
{
    return (float)(in->max_current_01a < 50u ? in->max_current_01a : 50u) / 10.0f;
}

void tes_sm_init(tes_sm_t *sm, const tes_sm_config_t *cfg)
{
    memset(sm, 0, sizeof(*sm));
    sm->cfg   = *cfg;
    sm->state = TES_STATE_IDLE;

    // 初始化 0x508 廣播值
    sm->status_508.available_voltage     = cfg->max_voltage_01v;
    sm->status_508.available_current     = cfg->max_current_01a;
    sm->status_508.fault_detect_voltage  = cfg->max_voltage_01v;

    // 初始化 0x509 廣播值
    sm->params_509.seq_num            = 18; // 硬編碼
    sm->params_509.rated_power_50w    = rated_power_50w(cfg->max_voltage_01v, cfg->max_current_01a);
    sm->params_509.remaining_time_min = 0xFFFF;
}

void tes_sm_tick(tes_sm_t *sm, const tes_sm_inputs_t *in, tes_sm_outputs_t *out)
{
    memset(out, 0, sizeof(*out));

    // 每 tick 同步設定值（外部可能已更新）
    sm->cfg.max_voltage_01v = in->max_voltage_01v;
    sm->cfg.max_current_01a = in->max_current_01a;
    sm->cfg.target_soc      = in->target_soc;
    sm->status_508.available_voltage    = in->max_voltage_01v;
    sm->status_508.available_current    = in->max_current_01a;
    sm->status_508.fault_detect_voltage = in->max_voltage_01v;
    sm->params_509.rated_power_50w      = rated_power_50w(in->max_voltage_01v, in->max_current_01a);

    // 更新 BMS SOC
    sm->soc = in->vehicle_params.soc;

    // 更新計時器
    update_timer(sm, in);

    // CP 更新：只在 ADC 真的取得新取樣時才跑一次
    // （記錄前一狀態供 auto_start 邊緣偵測及充電完成清除判斷）
    if (in->cp_sample_seq != sm->last_cp_seq) {
        sm->last_cp_seq = in->cp_sample_seq;
        sm->cp_prev     = sm->cp_state;
        sm->cp_state    = update_cp_state(sm, in->cp_voltage);
    }

    // 緊急停止：最高優先，任何狀態都處理
    // 車端 0x5F0 在 IDLE 充電完成後忽略，防止自動恢復後立刻重入
    {
        // FAULT 中也不理車端 0x5F0（2026-11-09，模擬器抓到）：輸出已經全關，而 iE125 在 session
        // 結束後照例會送 0x5F0 —— 把故障升級成「車端緊急停止」只會蓋掉真正的故障原因（例如
        // CAN 中斷），使用者看到的是錯的。硬體緊急按鈕不受影響
        // 結束後的 0x5F0 也用時間擋（2026-11-09，模擬器抓到）：原本只靠 charge_complete_latched，
        // 但車子結束時照規範會先把 CP 放掉，CP OFF 兩次就解除鎖存 —— 鎖存比 iE125 的 0x5F0 先消失，
        // 那幀就變成真的緊急停止：切 VP、5 秒後復歸、VP 回來車子又醒來 → auto_start 又開始一輪
        bool post_session = sm->state == TES_STATE_IDLE && sm->session_end_ms != 0 &&
                            in->tick_ms - sm->session_end_ms < POST_SESSION_5F0_MS;
        bool vehicle_emerg = in->vehicle_emergency &&
                             !(sm->state == TES_STATE_IDLE && sm->charge_complete_latched) &&
                             !post_session &&
                             sm->state != TES_STATE_FAULT;
        if (in->emergency_requested || vehicle_emerg) {
            if (sm->state != TES_STATE_EMERGENCY) {
                sm->emergency_hw_triggered = in->emergency_requested;
                enter_emergency(sm, out, in->tick_ms,
                                in->emergency_requested ? FAULT_SRC_EMERGENCY_BTN
                                                        : FAULT_SRC_EMERGENCY_VEHICLE,
                                in->emergency_requested ? 0u : 1u);
            }
        }
    }

    // 車端 CAN 受信異常（TES-0D-02-01 12.5，2026-11-09，和基礎款同一套）：
    // vehicle_status 只是「最後一幀」，CAN 斷了它還在，狀態機會以為車子仍允許充電、
    // 接觸器仍閉合 —— 握手到充電中會照舊輸出，ENDING 會等一個永遠不會來的
    // 「接觸器已斷開」直到 10 秒逾時。
    //   握手～充電中 → 故障（VEHICLE_TIMEOUT，ctx_b 的 0x100 = CAN 中斷，
    //                  與 PARAM_EXCHANGE 等不到許可的逾時區分；顯示層據此換文字）
    //   ENDING      → 本來就在停，不算故障；不再等車端接觸器，但主繼電器保持邏輯照跑，
    //                 斷開之後才結束（最多多等 ENDING_RELAY_WAIT_MS）
    if (in->vehicle_can_lost) {
        if (sm->state >= TES_STATE_PARAM_EXCHANGE && sm->state <= TES_STATE_CHARGING) {
            enter_fault(sm, out, in->tick_ms, FAULT_SRC_VEHICLE_TIMEOUT,
                        (uint16_t)sm->state, (uint16_t)(0x100u | in->vehicle_status.status_flags));
        }
        // ENDING：不在這裡處理。CAN 中斷只是「不再等車端的接觸器已斷開」，我們自己的帶載保護
        // （主繼電器等電流降下來）照跑，見 ENDING 的 finalize 條件（2026-11-18，總協調審查要求）
    }

    // 主狀態機
    switch (sm->state) {

    case TES_STATE_IDLE:
        out->relay_on     = false;
        out->coupler_lock = false;
        // Beta auto_start: VP 常通，讓車端上電後能送 CAN（電流 > 15A 時禁用）
        out->vp_relay     = in->auto_start_enabled && (in->max_current_01a <= 150u);
        sm->vehicle_ready          = false;
        sm->timer_running          = false;
        sm->precharge_step         = PRECHARGE_STEP_INIT;
        sm->params_509.remaining_time_min = 0xFFFF;
        // 確保 IDLE 時 status_508 保持乾淨的待機狀態
        sm->status_508.status_flags = C508_ST_STOP_CONTROL;  // 停止狀態（非充電中、鎖已解除）
        sm->status_508.fault_flags  = 0;

        // Beta: 充電完成後 CP 穩定斷開（兩次讀取皆 OFF）才允許下次自動觸發
        // 同步重置 last_can_permit，確保下次 CAN bit0=1 能偵測到 0→1 邊緣
        if (in->auto_start_enabled && sm->charge_complete_latched &&
            sm->cp_state == CP_STATE_OFF && sm->cp_prev == CP_STATE_OFF) {
            sm->charge_complete_latched = false;
            sm->last_can_permit         = false;
        }

        // Reset Fault：在 IDLE 也要能消化，否則自動復歸後留在畫面上的故障說明
        // 沒有任何方式可以關掉（舊版只有 EMERGENCY 狀態處理這個旗標）
        if (in->fault_clear_requested || sm->remote_fault_clear) {
            sm->remote_fault_clear = false;
            sm->fault_latched      = false;
            sm->last_fault_flags   = 0;
            sm->fault_source       = FAULT_SRC_NONE;
        }

        // 手動 START（按鈕或遠端）：清除故障鎖存，強制進入流程
        if (in->start_requested || sm->remote_start) {
            sm->remote_start            = false;
            sm->fault_latched           = false;
            sm->last_fault_flags        = 0;
            sm->fault_source            = FAULT_SRC_NONE;
            sm->charge_complete_latched = false;
            out->vp_relay = true;
            // 不看 CP 判定一律進入流程。舊版只在 CP 為 OFF/ON 時才進入，其他時候 START
            // 被默默丟掉、OLED 與網頁都沒有任何反應。待機時 VP 是關的，CP 本來就沒有
            // 意義；VP 打開後 PARAM_EXCHANGE／PRE_CHARGE 會檢查 CP，車沒準備好就照正常
            // 流程逾時並留下故障說明 —— 按下去一定看得到結果。主繼電器要到 PRE_CHARGE 確認
            // CP=ON、車端許可、車端接觸器閉合之後才會閉合，所以這裡不會讓槍頭帶電。
            sm->state          = TES_STATE_PARAM_EXCHANGE;
            sm->state_start_ms = in->tick_ms;
            out->set_psu_current    = true;
            out->psu_current_target = start_current(in);
            break;
        }

        // Beta auto_start：CP OFF→ON 邊緣（CP 比 CAN 更早出現）或 CAN bit0 0→1 邊緣皆可觸發
        // 時序：VP ON → CP ON → CAN bit0=1 → 充電 → CAN ends → CP OFF
        // 不清除 fault_latched — 故障後仍須手動按 START 確認
        if (in->auto_start_enabled && (in->max_current_01a <= 150u) &&
            !sm->fault_latched && !sm->charge_complete_latched) {
            bool cp_edge  = (sm->cp_state == CP_STATE_ON && sm->cp_prev != CP_STATE_ON);
            bool can_edge = (in->vehicle_status.status_flags & V500_ST_CHARGE_PERMIT) && !sm->last_can_permit;
            if (cp_edge || can_edge) {
                out->vp_relay = true;
                // 開始新的一輪就清掉上一次的故障說明，否則這次結束回到 IDLE 時
                // 會把上一次的故障畫面又叫出來（顯示層以 fault_source 判斷）
                sm->fault_source   = FAULT_SRC_NONE;
                sm->state          = TES_STATE_PARAM_EXCHANGE;
                sm->state_start_ms = in->tick_ms;
                out->set_psu_current    = true;
                out->psu_current_target = start_current(in);
            }
        }
        break;

    case TES_STATE_PARAM_EXCHANGE:
        // 握手中按 STOP（按鈕、網頁、App、MQTT 都走 stop_requested）= 取消。這時主繼電器
        // 還沒閉合、車端接觸器也還沒閉合，直接回 IDLE。以前握手中 STOP 沒有作用，只能等
        // 15／20 秒逾時並留下故障畫面。charge_complete_latched 是 auto_start 的重入防護：
        // 不設的話回到 IDLE 時 CP 還是 ON，下一拍又自動開始；拔槍（CP OFF）後才解除。
        // 停止原因是 USER，LED 不亮綠燈（見 tes_sm_get_snapshot 的 completed_ok）
        if (in->stop_requested || sm->remote_stop) {
            sm->remote_stop             = false;
            sm->charge_complete_latched = true;
            sm->last_stop_reason        = STOP_REASON_USER;
            sm->state                   = TES_STATE_IDLE;
            sm->state_start_ms          = in->tick_ms;
            out->vp_relay               = false;
            out->set_psu_current        = true;
            out->psu_current_target     = 0.0f;
            break;
        }
        out->vp_relay = true;
        if (!sm->vehicle_ready && (in->vehicle_status.status_flags & V500_ST_CHARGE_PERMIT)) {
            sm->vehicle_ready = true;
        }
        if (sm->vehicle_ready) {
            if (check_battery_compatibility(sm, in)) {
                sm->state          = TES_STATE_PRE_CHARGE;
                sm->state_start_ms = in->tick_ms;
                out->set_psu_voltage    = true;
                out->psu_voltage_target = (float)sm->status_508.fault_detect_voltage / 10.0f;
            } else {
                // 0x508 故障位元由 enter_fault() 依 fault_source 統一決定
                // 留下「車端要多少 / 我們只給到多少」，使用者才知道要把上限調高
                enter_fault(sm, out, in->tick_ms, FAULT_SRC_VOLTAGE_INCOMPAT,
                            in->vehicle_status.charge_voltage_limit, in->max_voltage_01v);
            }
        } else if (in->tick_ms - sm->state_start_ms > 15000u) {
            enter_fault(sm, out, in->tick_ms, FAULT_SRC_VEHICLE_TIMEOUT,
                        (uint16_t)((in->tick_ms - sm->state_start_ms) / 1000u),
                        in->vehicle_status.status_flags);
        }
        break;

    case TES_STATE_PRE_CHARGE: {
        const tes_vehicle_status_t *vs = &in->vehicle_status;

        // 握手中按 STOP = 取消。車端接觸器可能已經閉合，RELAY_DELAY 之後主繼電器也可能已閉合，
        // 所以不能直接回 IDLE：走 ENDING，先送 0x508 停止控制、等車端斷開接觸器再解鎖
        if (in->stop_requested || sm->remote_stop) {
            sm->remote_stop = false;
            enter_ending(sm, out, in->tick_ms, STOP_REASON_USER);
            break;
        }
        if (vs->status_flags & V500_ST_NORMAL_STOP_REQ) {
            enter_ending(sm, out, in->tick_ms, STOP_REASON_NORMAL);
            break;
        }
        if (!(sm->cp_state == CP_STATE_ON && (vs->status_flags & V500_ST_CHARGE_PERMIT))) {
            if (in->tick_ms - sm->state_start_ms > 20000u) {
                // CP 電壓 + 車端 status：可分辨是槍沒插好還是車還沒給許可
                enter_fault(sm, out, in->tick_ms, FAULT_SRC_PRECHARGE_TIMEOUT,
                            (uint16_t)(in->cp_voltage * 10.0f), vs->status_flags);
            }
            break;
        }

        out->vp_relay     = true;
        out->coupler_lock = (sm->precharge_step >= PRECHARGE_STEP_CONTACTOR_WAIT);

        switch (sm->precharge_step) {
        case PRECHARGE_STEP_INIT:
            if (in->psu_not_ready) {
                if (in->tick_ms - sm->state_start_ms > PSU_READY_WAIT_MS)
                    enter_fault(sm, out, in->tick_ms, FAULT_SRC_PSU_LOST, 0, PSU_LOST_NOT_READY);
                break;
            }
            out->coupler_lock = true;
            sm->status_508.status_flags &= ~C508_ST_STOP_CONTROL;
            sm->status_508.status_flags |=  C508_ST_COUPLER_LOCKED;
            out->tx_charger_status  = true;
            out->status_508         = sm->status_508;
            sm->precharge_step      = PRECHARGE_STEP_CONTACTOR_WAIT;
            sm->state_start_ms      = in->tick_ms;
            break;

        case PRECHARGE_STEP_CONTACTOR_WAIT:
            if (!(vs->status_flags & V500_ST_CONTACTOR_OPEN)) {
                sm->relay_delay_start_ms = in->tick_ms;
                sm->precharge_step       = PRECHARGE_STEP_RELAY_DELAY;
            } else if (in->tick_ms - sm->state_start_ms > 10000u) {
                enter_fault(sm, out, in->tick_ms, FAULT_SRC_CONTACTOR_TIMEOUT,
                            (uint16_t)((in->tick_ms - sm->state_start_ms) / 1000u),
                            vs->status_flags);
            }
            break;

        case PRECHARGE_STEP_RELAY_DELAY:
            if (in->psu_not_ready) {
                // 上一關過了之後才掉線或改了設定值：車端接觸器已閉合，但我們不把狀態不明的電源接上去
                if (in->tick_ms - sm->relay_delay_start_ms > PSU_READY_WAIT_MS)
                    enter_fault(sm, out, in->tick_ms, FAULT_SRC_PSU_LOST, 0, PSU_LOST_NOT_READY);
            } else if (in->tick_ms - sm->relay_delay_start_ms >= 250u) {
                out->relay_on           = true;
                sm->status_508.status_flags |= C508_ST_CHARGING;
                out->tx_charger_status  = true;
                out->status_508         = sm->status_508;
                sm->precharge_step      = PRECHARGE_STEP_COMPLETE;
            }
            break;

        case PRECHARGE_STEP_COMPLETE:
            out->relay_on             = true;   // 上一拍已閉合；輸出每拍歸零，漏了這行觸點會跳開 10 ms
            sm->state                 = TES_STATE_CHARGING;
            sm->oc_hard_since         = 0;
            sm->no_current_since      = 0;
            sm->oc_slow_since         = 0;
            sm->state_start_ms        = in->tick_ms;
            sm->timer_running         = true;
            sm->elapsed_seconds       = 0;
            sm->total_seconds         = 0;
            sm->last_timer_ms         = in->tick_ms;
            sm->psu_session_connected = in->psu_connected; // 快照：決定本次充電是否依賴 PSU
            break;

        default:
            break;
        }
        break;
    }

    case TES_STATE_CHARGING:
        out->relay_on     = true;
        out->coupler_lock = true;
        out->vp_relay     = true;

        {
            float bms_req = (float)in->vehicle_status.charge_current_cmd / 10.0f;
            if (bms_req > 0.0f)
                sm->last_valid_req_current = bms_req;
            if (in->vehicle_status.charge_voltage_limit > 0)
                sm->last_vehicle_voltage_01v = in->vehicle_status.charge_voltage_limit;
        }

        // 車端要 0 A 也要跟（2026-11-09，模擬器抓到）：原本只在 bms_req > 0 時才更新，車子照規範
        // 結束時先把請求降到 0、等電流 ≤ 1 A 再斷接觸器 —— 電源卻停在上一個值（例如 10 A），
        // 車子等到逾時就帶載斷開接觸器。ENDING 本來就送 0 A，電源可以接受 0
        if (in->psu_connected) {
            float bms_req = (float)in->vehicle_status.charge_current_cmd / 10.0f;
            float user_limit = (float)in->max_current_01a / 10.0f;
            if (bms_req > 0.0f) sm->last_valid_req_current = bms_req;
            out->set_psu_current    = true;
            out->psu_current_target = (bms_req < user_limit) ? bms_req : user_limit;
        }

        run_monitoring(sm, in, out);
        break;

    case TES_STATE_ENDING: {
        // 充到 100% 時車子會自己收回許可，和 SOC 變成 100% 幾乎同時（2026-12-28 實車）：算充電完成。
        // 在這裡判斷，SOC 晚幾幀才到也接得到；車子有報故障、姿勢不對就維持「車輛停止」。只改記錄的原因
        if (sm->permit_withdrawn && sm->last_stop_reason == STOP_REASON_BMS && sm->soc >= 100u &&
            in->vehicle_status.fault_flags == 0 && !(in->vehicle_status.status_flags & V500_ST_POSTURE_NG))
            sm->last_stop_reason = STOP_REASON_NORMAL;
        if (in->psu_connected) {
            out->set_psu_current    = true;
            out->psu_current_target = 0.0f;
        }
        // 主繼電器等電流降下來才斷（2026-11-09）：原本進 ENDING 的同一拍就把電源設 0 A 又斷繼電器，
        // 電源還沒降下來觸點就分開 —— 每次結束都帶載斷開、燒觸點。現在電源可命令時先等實測電流
        // ≤ ENDING_RELAY_I_A，最多 ENDING_RELAY_WAIT_MS；斷了就不再閉合。旋鈕電源（沒有連線或不能命令）
        // 等了也不會降，照舊立刻斷。
        // 反應慢的電源（psu_slow_link）也立刻斷（使用者 2026-12-28）：它約 2 秒後才開始降，車子約 0.7 秒就斷開
        // 自己的接觸器，等下去就變成車子先帶載斷開。順序固定是我們先斷、車子後斷，磨損留在我們這邊
        const bool relay_was_open = sm->ending_relay_open;   // 本 tick 之前就斷了（見下面 CAN 中斷的結束條件）
        {
            float i_now = in->current_measured ? in->measured_current : in->psu_current;
            bool  hold  = !sm->ending_relay_open && in->psu_connected && in->psu_commandable && !in->psu_slow_link &&
                          i_now > ENDING_RELAY_I_A && in->tick_ms - sm->state_start_ms < ENDING_RELAY_WAIT_MS;
            out->relay_on = hold;
            if (!hold) sm->ending_relay_open = true;
        }
        // auto_start：VP 在結束流程中也保持（2026-11-09，模擬器抓到）。原本 ENDING/FINALIZE 的 VP
        // 是關的、回到 IDLE 又打開 —— 對車子來說等於拔槍再插，它重新喚醒、重新要求充電，
        // 充滿的電池也會被一輪接一輪地重新開始。跟 IDLE、FAULT 一樣「VP 常通」
        out->vp_relay = in->auto_start_enabled && (in->max_current_01a <= 150u);

        if (sm->relay_open_delay_ms == 0) {
            sm->relay_open_delay_ms = in->tick_ms;
        }

        const tes_vehicle_status_t *vs = &in->vehicle_status;
        // 車端 CAN 中斷（12.5）：接觸器狀態再也等不到，主繼電器斷開之後（至少隔一個 tick）
        // 直接結束，不用等 250 ms／10 s。電子鎖在 ENDING 一開始就不再輸出（輸出每 tick 歸零）
        if (in->vehicle_can_lost && relay_was_open) {
            out->coupler_lock = false;
            sm->status_508.status_flags &= ~C508_ST_COUPLER_LOCKED;
            sm->relay_open_delay_ms = 0;
            sm->state               = TES_STATE_FINALIZE;
            sm->state_start_ms      = in->tick_ms;
            break;
        }
        if (in->tick_ms - sm->relay_open_delay_ms >= 250u) {
            sm->status_508.status_flags |=  C508_ST_STOP_CONTROL;
            sm->status_508.status_flags &= ~C508_ST_CHARGING;
            if ((vs->status_flags & V500_ST_CONTACTOR_OPEN) && sm->cp_state == CP_STATE_OFF) {
                out->coupler_lock = false;
                sm->status_508.status_flags &= ~C508_ST_COUPLER_LOCKED;
                sm->relay_open_delay_ms = 0;
                sm->state               = TES_STATE_FINALIZE;
                sm->state_start_ms      = in->tick_ms;
            } else if (in->tick_ms - sm->state_start_ms > 10000u) {
                out->coupler_lock = false;
                sm->status_508.status_flags &= ~C508_ST_COUPLER_LOCKED;
                sm->relay_open_delay_ms = 0;
                sm->state               = TES_STATE_FINALIZE;
                sm->state_start_ms      = in->tick_ms;
            }
        }
        break;
    }

    case TES_STATE_FAULT:
        out->relay_on     = false;
        out->coupler_lock = false;
        out->vp_relay     = in->auto_start_enabled && (in->max_current_01a <= 150u);
        if (in->tick_ms - sm->state_start_ms > sm->fault_timeout_ms) {
            sm->fault_latched          = false;
            sm->state                  = TES_STATE_IDLE;
            sm->status_508.fault_flags = 0;
        }
        break;

    case TES_STATE_EMERGENCY:
        out->relay_on     = false;
        out->coupler_lock = false;
        out->vp_relay     = false;
        if (in->fault_clear_requested || sm->remote_fault_clear) {
            sm->remote_fault_clear            = false;
            sm->fault_latched                 = false;
            sm->fault_source                  = FAULT_SRC_NONE;
            sm->state                         = TES_STATE_IDLE;
            sm->status_508.fault_flags        = 0;
            sm->params_509.remaining_time_min = 0xFFFF;
        } else if (!sm->emergency_hw_triggered &&
                   in->tick_ms - sm->state_start_ms > 5000u) {
            sm->fault_latched                 = false;
            sm->fault_source                  = FAULT_SRC_NONE;
            sm->state                         = TES_STATE_IDLE;
            sm->status_508.fault_flags        = 0;
            sm->params_509.remaining_time_min = 0xFFFF;
        }
        break;

    case TES_STATE_FINALIZE:
        out->relay_on = false;
        out->vp_relay = in->auto_start_enabled && (in->max_current_01a <= 150u);   // 見 ENDING
        sm->state     = TES_STATE_IDLE;
        break;

    default:
        sm->state = TES_STATE_IDLE;
        break;
    }

    // 週期性 CAN 廣播（協議要求 100ms）
    // auto_start IDLE 也廣播 0x508：VP 常通時車端插槍即可立刻收到充電樁回應，
    // 避免車端在 CP ON 後等待 0x508 而超時（等同手動按下 START 後 VP ON 即開始廣播）
    bool should_broadcast = (sm->state >= TES_STATE_PARAM_EXCHANGE && sm->state < TES_STATE_FAULT)
                         || (sm->state == TES_STATE_IDLE && in->auto_start_enabled && in->max_current_01a <= 150u);
    if (should_broadcast) {
        prepare_periodic_tx(sm, in, out);
        if (in->vehicle_status.charge_voltage_limit > 0)
            sm->last_vehicle_voltage_01v = in->vehicle_status.charge_voltage_limit;
    }

    // Live voltage/current: prefer PSU measured; fallback to ADC when PSU not reporting V/I
    sm->live_voltage_01v = (uint16_t)(output_voltage(in) * 10.0f);
    sm->live_current_01a = reported_current_01a(sm, in, out->relay_on);

    // Beta auto_start: update CAN permit edge-detection latch for next tick
    sm->last_can_permit = (in->vehicle_status.status_flags & V500_ST_CHARGE_PERMIT) != 0;

    // 記下 session 回到 IDLE 的時刻（給結束後的 0x5F0 防護用）；tick_ms 剛好是 0 時用 1，0 代表「沒有」
    if (sm->state == TES_STATE_IDLE && sm->prev_tick_state != TES_STATE_IDLE)
        sm->session_end_ms = in->tick_ms ? in->tick_ms : 1u;
    sm->prev_tick_state = sm->state;

    // Remote flags 一律只存活一個 tick。
    // 若某狀態沒有消耗它（例如在 IDLE 收到 remote_stop），舊版會永久殘留，
    // 導致下一次進入 CHARGING 時立刻被停止。
    sm->remote_start       = false;
    sm->remote_stop        = false;
    sm->remote_fault_clear = false;
}

tes_snapshot_t tes_sm_get_snapshot(const tes_sm_t *sm)
{
    tes_snapshot_t snap = {0};
    snap.state                  = sm->state;
    snap.fault_latched          = sm->fault_latched;
    snap.charge_complete        = sm->charge_complete_latched;
    snap.soc                    = sm->soc;
    snap.output_voltage         = sm->live_voltage_01v / 10.0f;
    snap.output_current         = sm->live_current_01a / 10.0f;
    snap.vehicle_req_voltage    = sm->last_vehicle_voltage_01v / 10.0f;
    snap.vehicle_req_current    = sm->last_valid_req_current;
    snap.timer_running          = sm->timer_running;
    snap.elapsed_seconds        = sm->elapsed_seconds;
    snap.total_seconds          = sm->total_seconds;
    snap.remaining_seconds      = (sm->total_seconds > sm->elapsed_seconds)
                                  ? (sm->total_seconds - sm->elapsed_seconds) : 0;
    snap.max_voltage_01v        = sm->cfg.max_voltage_01v;
    snap.max_current_01a        = sm->cfg.max_current_01a;
    snap.target_soc             = sm->cfg.target_soc;
    snap.last_fault_flags       = sm->last_fault_flags;
    snap.fault_source           = sm->fault_source;
    snap.fault_ctx_a            = sm->fault_ctx_a;
    snap.fault_ctx_b            = sm->fault_ctx_b;
    snap.stop_reason            = sm->last_stop_reason;
    snap.cp_state               = (uint8_t)sm->cp_state;
    snap.last_valid_req_current = sm->last_valid_req_current;

    // charge_complete_latched 同時扮演 auto_start 的重入防護，使用者手動停止時
    // 也會被設起來 —— 但那不算「充電完成」，LED 不應該亮綠燈。
    bool completed_ok = sm->charge_complete_latched &&
                        (sm->last_stop_reason == STOP_REASON_NORMAL  ||
                         sm->last_stop_reason == STOP_REASON_TIMER   ||
                         sm->last_stop_reason == STOP_REASON_VOLTAGE ||
                         sm->last_stop_reason == STOP_REASON_ENERGY);

    // 與 OLED 的故障畫面採同一個依據：fault_latched 在自動復歸時就被清掉，
    // 只看它會造成「畫面說 FAULT STOP、LED 卻已回到待機」的矛盾。
    // fault_source 要到使用者按 START、auto_start 觸發新一輪、或 Reset Fault
    // 才會清成 FAULT_SRC_NONE，兩者因此同進同出。
    bool fault_showing = sm->fault_latched || sm->fault_source != FAULT_SRC_NONE;

    if (fault_showing)                                   snap.led_state = LED_STATE_FAULT;
    else if (completed_ok)                               snap.led_state = LED_STATE_COMPLETE;
    else if (sm->state == TES_STATE_CHARGING)            snap.led_state = LED_STATE_CHARGING;
    else                                                  snap.led_state = LED_STATE_STANDBY;

    return snap;
}

void tes_sm_request_start       (tes_sm_t *sm) { sm->remote_start       = true; }
void tes_sm_request_stop        (tes_sm_t *sm) { sm->remote_stop        = true; }
void tes_sm_request_fault_clear (tes_sm_t *sm) { sm->remote_fault_clear = true; }

// ─── 私有函數實作 ─────────────────────────────────────────────────────────────

static cp_state_t update_cp_state(tes_sm_t *sm, float cp_v)
{
    cp_state_t detected;
    if      (cp_v >= CP_OFF_MIN_V && cp_v <= (CP_OFF_MAX_V - CP_HYSTERESIS)) detected = CP_STATE_OFF;
    else if (cp_v >= (CP_ON_MIN_V + CP_HYSTERESIS) && cp_v <= CP_ON_MAX_V) detected = CP_STATE_ON;
    else    detected = CP_STATE_ERROR;

    if (detected == CP_STATE_ERROR) {
        if (++sm->cp_error_count >= CP_ERROR_THRESHOLD) return CP_STATE_ERROR;
        return sm->cp_state;
    }
    sm->cp_error_count = 0;
    return detected;
}

static bool check_battery_compatibility(tes_sm_t *sm, const tes_sm_inputs_t *in)
{
    const tes_vehicle_status_t *vs = &in->vehicle_status;
    if (vs->charge_voltage_limit > in->max_voltage_01v) return false;
    if (vs->max_charge_voltage > 0 &&
        vs->charge_voltage_limit > vs->max_charge_voltage) return false;

    // If max_charge_voltage=0 (not yet received), fall back to our own max to avoid VLIM2=0
    // which would cause the vehicle to flag fault_flags=0x01 whenever output voltage > 0
    uint16_t limit = (vs->max_charge_voltage > 0 && vs->max_charge_voltage < in->max_voltage_01v)
                     ? vs->max_charge_voltage : in->max_voltage_01v;
    sm->status_508.fault_detect_voltage = limit;
    return true;
}

// 輸出電壓：PSU 回報了有效電壓就用它，否則用自己的 ADC（只量電流的量測節點、PSU 待機時都是 0）
// 反應慢的電源（藍牙，一秒一筆）改用自己的 ADC：2026-12-26 實車上，開充 1 秒時讀值還是空載的 100.7 V，
// 超過車輛的 100.0 V 就誤判「電壓達到」而停
static float output_voltage(const tes_sm_inputs_t *in)
{
    if (in->psu_slow_link && in->measured_voltage > 0.0f) return in->measured_voltage;
    return (in->psu_connected && in->psu_voltage > 0.0f) ? in->psu_voltage : in->measured_voltage;
}

// 實測電流換成 0.1 A 單位。負值夾成 0：PSU-Link 的量測節點可能回報負值（i_ca 是 int16_t，雙向感測器量到
// 電池倒灌、或零點偏移），直接轉 uint16_t 會變成 6 萬多 —— 0x509 報給車端一個離譜的電流，硬過電流保護
// 也會在 1 秒後誤觸發（2026-12-08 寫「量不到電流」的主機測試時發現）
static uint16_t measured_01a(const tes_sm_inputs_t *in)
{
    return in->measured_current > 0.0f ? (uint16_t)(in->measured_current * 10.0f + 0.5f) : 0u;
}

// 0x509 與即時顯示的電流。有實測值就用實測；PSU 有回報電壓時沿用它的電流；
// 都沒有就報最大電流設定 —— 報 0 A 車端可能以為沒在充電而中止
static uint16_t reported_current_01a(const tes_sm_t *sm, const tes_sm_inputs_t *in, bool output_on)
{
    if (in->current_measured) return measured_01a(in);
    if (in->psu_connected && in->psu_voltage > 0.0f) return (uint16_t)(in->psu_current * 10.0f);
    return output_on ? sm->cfg.max_current_01a : 0;
}

// 硬過電流：只在有實測值、而且電源不能被命令時判斷（旋鈕電源：BMS 降請求時照推，
// 只能停機）。實測超過車端請求不停 —— 由車端自己判斷。
// 最大電流已經被電源的額定收過（量測節點 15 A），所以上限就是 min(設定, 15 A) + 1.5 A。
// 回傳 true = 已進入 FAULT；fault_ctx_b 記車端當時的請求，只給顯示用
//
// 反應慢的可命令電源（psu_slow_link）例外：命令可能沒送到，別的手機也可能改它的設定，不能只靠
// 「我們設多少就是多少」。這裡要跟車端請求比，因為車子降請求時電源沒跟著降，正是要抓的情況
static bool check_over_current(tes_sm_t *sm, const tes_sm_inputs_t *in, tes_sm_outputs_t *out)
{
    if (in->psu_slow_link && in->psu_commandable && in->current_measured) {
        uint32_t t   = in->tick_ms;
        uint16_t lim = in->vehicle_status.charge_current_cmd;
        if (lim > sm->cfg.max_current_01a) lim = sm->cfg.max_current_01a;
        uint16_t i = measured_01a(in);
        if (i <= (uint32_t)lim + OC_SLOW_MARGIN_01A) {
            sm->oc_slow_since = 0;
        } else if (sm->oc_slow_since == 0) {
            sm->oc_slow_since  = t ? t : 1u;
            sm->oc_slow_min    = i;
            sm->oc_slow_min_ms = t;
        } else if (i + OC_SLOW_STEP_01A <= sm->oc_slow_min) {
            sm->oc_slow_min    = i;
            sm->oc_slow_min_ms = t;
        }
        if (sm->oc_slow_since && t - sm->oc_slow_since >= OC_SLOW_MS &&
            (t - sm->oc_slow_min_ms >= OC_SLOW_STALL_MS || t - sm->oc_slow_since >= OC_SLOW_MAX_MS)) {
            enter_fault(sm, out, t, FAULT_SRC_OVER_CURRENT, i, in->vehicle_status.charge_current_cmd);
            return true;
        }
    } else {
        sm->oc_slow_since = 0;
    }
    if (!in->current_measured || in->psu_commandable) {
        sm->oc_hard_since = 0;
        return false;
    }
    uint32_t now  = in->tick_ms;
    uint16_t meas = measured_01a(in);
    uint16_t hard = (uint16_t)(sm->cfg.max_current_01a + OC_HARD_MARGIN_01A);
    if (meas > hard) {
        if (sm->oc_hard_since == 0) sm->oc_hard_since = now ? now : 1u;
        if (now - sm->oc_hard_since >= OC_HARD_MS) {
            enter_fault(sm, out, now, FAULT_SRC_OVER_CURRENT, meas,
                        in->vehicle_status.charge_current_cmd);
            return true;
        }
    } else {
        sm->oc_hard_since = 0;
    }
    return false;
}

// 量不到電流 → FAULT_SRC_PSU_LOST（ctx_b = PSU_LOST_NO_OUTPUT | 車端請求）。
// 有實測電流就判斷：旋鈕電源＋電流量測節點，以及可命令的電源（聯明，2026-12-08 總協調要求：它的控制器
// 在插座斷電後可能還活著 —— 連線在、輸出 0 —— 連線斷的 PSU_LOST 就抓不到）。
// 沒有實測電流（沒裝節點）時不知道電流，這條不適用 —— 見 CLAUDE.md「Supply loss with a knob PSU」。
// 取代了 task_tes_sm 的 isense_check（同一個條件，以前是把讀值判成不可信、退回 ADC-only 繼續充）
// 為什麼停而不是只提示：電源沒有輸出時車子不會自己斷接觸器（電池反而倒灌回電源），能讓這一輪結束的
// 只有我們。電流感測線接反看起來一模一樣 —— 那樣過電流保護也是瞎的，每次 10 秒就停、逼使用者修好，
// 比照舊沒有保護地充下去好。電源旋鈕電壓開得比電池低（根本充不進去）也會停，同樣是對的
static bool check_no_current(tes_sm_t *sm, const tes_sm_inputs_t *in, tes_sm_outputs_t *out)
{
    uint16_t req = in->vehicle_status.charge_current_cmd;
    if (!in->current_measured || req < NO_CURRENT_REQ_01A ||
        in->measured_current >= NO_CURRENT_LOW_A) {
        sm->no_current_since = 0;
        return false;
    }
    uint32_t now = in->tick_ms;
    if (sm->no_current_since == 0) {
        sm->no_current_since = now ? now : 1u;
        return false;
    }
    if (now - sm->no_current_since >= NO_CURRENT_MS) {
        enter_fault(sm, out, now, FAULT_SRC_PSU_LOST, (uint16_t)sm->elapsed_seconds,
                    (uint16_t)(PSU_LOST_NO_OUTPUT | (req & 0x7FFFu)));
        return true;
    }
    return false;
}

static void prepare_periodic_tx(tes_sm_t *sm, const tes_sm_inputs_t *in, tes_sm_outputs_t *out)
{
    if (in->tick_ms - sm->last_periodic_ms < PERIODIC_SEND_MS) return;
    sm->last_periodic_ms = in->tick_ms;

    sm->params_509.actual_voltage = (uint16_t)(output_voltage(in) * 10.0f);
    sm->params_509.actual_current = reported_current_01a(sm, in, out->relay_on);

    uint32_t rem = (sm->total_seconds > sm->elapsed_seconds)
                   ? (sm->total_seconds - sm->elapsed_seconds) : 0;
    sm->params_509.remaining_time_min = sm->timer_running
                                        ? (uint16_t)((rem + 30u) / 60u)
                                        : 0xFFFF;

    out->tx_charger_status = true;
    out->tx_charger_params = true;
    out->status_508        = sm->status_508;
    out->params_509        = sm->params_509;
}

static void run_monitoring(tes_sm_t *sm, const tes_sm_inputs_t *in, tes_sm_outputs_t *out)
{
    const tes_vehicle_status_t *vs = &in->vehicle_status;

    // PSU 斷線：只有充電開始時已連線的情況才 FAULT（中途斷線）；
    // 開始時本就無 PSU 則維持 ADC-only 模式，不中斷充電
    if (sm->psu_session_connected && !in->psu_connected) {
        enter_fault(sm, out, in->tick_ms, FAULT_SRC_PSU_LOST, (uint16_t)sm->elapsed_seconds, 0);
        return;
    }

    if (!(vs->status_flags & V500_ST_CHARGE_PERMIT)) {
        enter_ending(sm, out, in->tick_ms, STOP_REASON_BMS);
        sm->permit_withdrawn = true;
        return;
    }
    if (vs->status_flags & V500_ST_NORMAL_STOP_REQ) {
        enter_ending(sm, out, in->tick_ms, STOP_REASON_NORMAL); return;
    }
    if (vs->status_flags & V500_ST_POSTURE_NG) {
        enter_ending(sm, out, in->tick_ms, STOP_REASON_BMS); return;
    }
    if (in->stop_requested || sm->remote_stop) {
        sm->remote_stop = false;
        enter_ending(sm, out, in->tick_ms, STOP_REASON_USER); return;
    }
    if (in->stop_mode == STOP_MODE_VOLTAGE) {
        float v_out = output_voltage(in);
        if (v_out >= (float)in->stop_voltage_01v / 10.0f) {
            enter_ending(sm, out, in->tick_ms, STOP_REASON_VOLTAGE); return;
        }
    } else if (in->stop_mode == STOP_MODE_TIMER) {
        if (sm->elapsed_seconds >= (uint32_t)in->charge_timer_min * 60u) {
            enter_ending(sm, out, in->tick_ms, STOP_REASON_TIMER); return;
        }
    } else if (in->stop_mode == STOP_MODE_ENERGY) {
        // 沒接 PSU 時電量用「最大電流」設定值估，BMS 降電流後估得偏高 → 可能提早停（不會過充）。
        // 目標 0 不採用：設定有範圍檢查，這裡只是防止壞掉的值讓一開始就停
        if (in->stop_energy_wh > 0 && in->session_energy_wh >= (float)in->stop_energy_wh) {
            enter_ending(sm, out, in->tick_ms, STOP_REASON_ENERGY); return;
        }
    } else {
        if (sm->soc >= (uint8_t)sm->cfg.target_soc) {
            enter_ending(sm, out, in->tick_ms, STOP_REASON_NORMAL); return;
        }
    }
    if (in->slow_pause) {
        enter_ending(sm, out, in->tick_ms, STOP_REASON_BMS); return;
    }
    if (in->tick_ms - sm->state_start_ms > VOLTAGE_CHECK_DELAY_MS) {
        float v_limit = (float)vs->charge_voltage_limit / 10.0f;
        // 以前是「PSU 連著就用 PSU 的電壓」：只量電流的節點回報 0 V，這個判斷就永遠不成立
        float v_out   = output_voltage(in);
        if (v_limit > 0.1f && v_out >= v_limit + VOLTAGE_CHECK_TOLERANCE) {
            enter_ending(sm, out, in->tick_ms, STOP_REASON_VOLTAGE); return;
        }
    }
    if (sm->timer_running && sm->total_seconds > 0 &&
        sm->elapsed_seconds >= sm->total_seconds) {
        enter_ending(sm, out, in->tick_ms, STOP_REASON_TIMER); return;
    }
    // 忽略充電開始後 2 秒內的車端故障旗標：
    // 車端 fault_flags=0x01 可能在充電初期因 IDLE 廣播期間殘留的協議狀態而短暫出現，
    // 待車端確認充電樁 status_flags=0x06（充電中+電磁鎖）後才穩定清除
    if (vs->fault_flags != 0 &&
        in->tick_ms - sm->state_start_ms > 2u * VOLTAGE_CHECK_DELAY_MS) {
        sm->last_fault_flags = vs->fault_flags;
        enter_fault(sm, out, in->tick_ms, FAULT_SRC_BMS_FAULT,
                    vs->fault_flags, vs->status_flags);
        return;
    }
    if (sm->cp_state != CP_STATE_ON) {
        if (in->auto_start_enabled) {
            // auto_start 模式：CP 斷開視為車端主動結束的正常停止
            enter_ending(sm, out, in->tick_ms, STOP_REASON_NORMAL);
        } else {
            enter_fault(sm, out, in->tick_ms, FAULT_SRC_CP_LOST,
                        (uint16_t)(in->cp_voltage * 10.0f), (uint16_t)sm->cp_state);
            sm->fault_timeout_ms = 1000u; // 手動模式：CP 斷開快速復歸（1 秒）
        }
        return;
    }
    if (check_over_current(sm, in, out)) return;
    if (check_no_current(sm, in, out)) return;
}

// 依故障來源選出要送給車端的 0x508 故障位元。
// 協定只給三個位元（供電系統 / 裝置本體 / 電池不適合），對不上的一律歸到
// bit0 供電系統異常 —— 它語意最廣、最不會誤導；絕不把車端的問題謊報成
// bit1「直流供電裝置異常」（那等於自認充電樁壞掉）。
static uint8_t c508_fault_bit(uint8_t src)
{
    switch ((fault_source_t)src) {
    case FAULT_SRC_VOLTAGE_INCOMPAT:
        // 車端要的電壓超出我們能給的範圍 → 對車端而言就是「電池不適合」
        return C508_FAULT_BATTERY_UNSUIT;
    case FAULT_SRC_PSU_LOST:
    case FAULT_SRC_EMERGENCY_BTN:
    case FAULT_SRC_OVER_CURRENT:
        // PSU 就是「直流供電裝置」；緊急停止也是本機主動切斷；過電流是電源輸出超過上限
        return C508_FAULT_DEVICE_ABNORMAL;
    default:
        return C508_FAULT_SUPPLY_SYSTEM;
    }
}

static void enter_fault(tes_sm_t *sm, tes_sm_outputs_t *out, uint32_t tick_ms,
                        uint8_t src, uint16_t ctx_a, uint16_t ctx_b)
{
    sm->fault_latched     = true;
    sm->timer_running     = false;
    sm->fault_timeout_ms  = 10000u;
    sm->state             = TES_STATE_FAULT;
    sm->state_start_ms    = tick_ms;   // 必須在此設定：FAULT 逾時以進入 FAULT 的時刻為基準
    sm->fault_source      = src;
    sm->fault_ctx_a       = ctx_a;
    sm->fault_ctx_b       = ctx_b;
    sm->last_stop_reason  = STOP_REASON_FAULT;
    out->relay_on         = false;
    out->coupler_lock     = false;
    sm->status_508.fault_flags |= c508_fault_bit(src);
    if (sm->last_fault_flags == 0) sm->last_fault_flags = sm->status_508.fault_flags;
    out->set_psu_current    = true;
    out->psu_current_target = 0.0f;
}

static void enter_ending(tes_sm_t *sm, tes_sm_outputs_t *out, uint32_t tick_ms, uint8_t reason)
{
    sm->charge_complete_latched = true;
    sm->timer_running           = false;
    sm->relay_open_delay_ms     = 0;
    sm->state                   = TES_STATE_ENDING;
    sm->state_start_ms          = tick_ms;  // ENDING 的 10s 逃生逾時以此為基準
    sm->permit_withdrawn        = false;
    sm->ending_relay_open       = false;    // 主繼電器等電流降下來才斷，見 ENDING
    sm->last_stop_reason        = reason;
    out->set_psu_current        = true;
    out->psu_current_target     = 0.0f;
}

static void enter_emergency(tes_sm_t *sm, tes_sm_outputs_t *out, uint32_t tick_ms,
                            uint8_t src, uint16_t ctx_a)
{
    sm->fault_latched  = true;
    sm->timer_running  = false;
    sm->state          = TES_STATE_EMERGENCY;
    sm->state_start_ms = tick_ms;   // 車端 0x5F0 的 5s 自動復歸以此為基準
    sm->fault_source   = src;
    sm->fault_ctx_a    = ctx_a;
    sm->fault_ctx_b    = 0;
    sm->last_stop_reason = STOP_REASON_EMERG;
    out->relay_on      = false;
    out->coupler_lock  = false;
    out->vp_relay      = false;
    out->set_psu_current    = true;
    out->psu_current_target = 0.0f;

    sm->status_508.fault_flags   |= c508_fault_bit(src);
    sm->last_fault_flags          = sm->status_508.fault_flags;
    sm->status_508.status_flags  |= C508_ST_STOP_CONTROL;
    out->tx_charger_status  = true;
    out->tx_emergency       = true;
    out->status_508         = sm->status_508;
    out->emergency_5f8.emergency_flags = 0x01;
    out->emergency_5f8.manufacturer_id = sm->cfg.manufacturer_code;
}

static void update_timer(tes_sm_t *sm, const tes_sm_inputs_t *in)
{
    if (sm->timer_running) {
        uint16_t bms_time = in->vehicle_params.max_charge_time_min;
        if (bms_time != 0xFFFF) {
            uint32_t new_total = (uint32_t)bms_time * 60u;
            if (sm->total_seconds != new_total) sm->total_seconds = new_total;
        }
        uint32_t delta_ms = in->tick_ms - sm->last_timer_ms;
        if (delta_ms >= 1000u) {
            sm->elapsed_seconds += delta_ms / 1000u;
            sm->last_timer_ms   += (delta_ms / 1000u) * 1000u;
        }
    } else {
        sm->elapsed_seconds = 0;
        sm->last_timer_ms   = in->tick_ms;
    }
}
