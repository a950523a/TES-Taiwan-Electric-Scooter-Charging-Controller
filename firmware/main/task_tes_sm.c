#include "globals.h"
#include "tes_protocol/tes_sm.h"
#include "tes_protocol/slow_retry.h"
#include "tes_protocol/tes_codec.h"
#include "tes_protocol/tes_types.h"
#include "drivers/can_driver.h"
#include "drivers/psu_driver.h"
#include "drivers/led_driver.h"
#include "drivers/adc_driver.h"
#include "hal/hal_gpio.h"
#include "services/hwtest_svc.h"
#include "services/config_svc.h"
#include "services/fault_code.h"
#include "services/event_bus.h"
#include "services/trace_svc.h"
#include "services/vehicle_ext.h"
#include "services/log_svc.h"
#include "services/battery_log.h"
#include "services/auto_volt.h"
#include "services/ota_svc.h"
#include "psu_link/psu_link.h"
#include "platform/platform.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "task_tes_sm";

#define TICK_MS 10

static tes_sm_t  s_sm;
// 給 /status：續充上限 0.1 A（bit 0-15）、第幾次（16-23）、還有幾秒開始（24-31）；0 = 沒有續充
_Atomic uint32_t g_slow_retry = 0;

// Session energy tracking
static bool     s_session_active        = false;
static float    s_session_energy_wh     = 0.0f;
static float    s_session_ah            = 0.0f;   // 本次充入 Ah（2026-10-22），同 energy_wh 的算法
static uint8_t  s_soc_start             = 0;
static uint32_t s_session_end_sec       = 0;    // 已經結束的各段加起來的充電秒數
static float    s_session_end_v         = 0.0f; // output voltage the tick we left CHARGING
static uint32_t s_session_start_epoch   = 0;    // 進入 CHARGING 的 Unix 秒；0 = 當時還沒對時
static uint32_t s_session_start_up_ms   = 0;    // 同一刻的開機毫秒，之後對到時用來回推
// 自動續充（slow_retry.h）：整段算一次充電，停充點記在 s_pause
static slow_retry_t   s_retry;
static charge_pause_t s_pause[PAUSE_MAX];
_Static_assert(PAUSE_MAX == SLOW_RETRY_MAX, "one pause per resume");
static uint8_t        s_pause_n;
static uint32_t       s_pause_ms;               // 最近一次停充的時間
static uint8_t        s_last_soc;               // 等續充時車端資料已清掉，紀錄與曲線用最後看到的
static struct { bool set; uint8_t reason, fault_source; uint16_t fault_ctx_a; uint8_t fault_sub; } s_end;   // 這一段怎麼結束的
static bool     s_session_psu_seen      = false; // PSU connected at any tick during session
static bool     s_session_approx        = false; // 有一段的電流來自讀值不準的電源（藍牙控制板）
#define ENERGY_Q_APPROX 2   // charge_session_t.energy_estimated：0 量到、1 用設定值估、2 量到但只是約略
// /status 的 isense_suspect。2026-12-08 起一律 false：isense_check（量不到電流就把讀值判成不可信、
// 退回 ADC-only 繼續充）拿掉了，同一個條件改成 tes_sm.c check_no_current() 停機。欄位留著給舊 App
volatile bool g_isense_suspect = false;

// 本次充入 Ah（充電中有效，其他狀態 0）。tes_snapshot_t 在 TES-Protocol 子模組裡、三個 repo 共用，
// 所以不加欄位，/status、MQTT 直接讀這個（float 32 位元寫入是原子的）
volatile float g_session_ah = 0.0f;

// 故障碼（fault_code.h）：低 16 位元＝碼，bit 16–23＝連續幾次。0＝沒有故障。/status 與 OLED 讀
_Atomic uint32_t g_fault_code = 0;
static fault_repeat_t s_fault_repeat;

// CAN diag: last received RX raw values + last sent TX frames
static tes_vehicle_emergency_t s_last_5f0    = {0};
static tes_charger_status_t s_last_508       = {0};
static tes_charger_params_t s_last_509       = {0};
static tes_charger_emergency_t s_last_5f8    = {0};

// 收發活性統計。沒有這些數字就分不出「車端沒送」與「送了但值是 0」。
static uint32_t s_rx_500, s_rx_501, s_rx_5f0;
static uint32_t s_rx_500_ms, s_rx_501_ms, s_rx_5f0_ms;   // 最後一次收到的 tick_ms
static bool     s_rx_500_seen, s_rx_501_seen, s_rx_5f0_seen;
static uint32_t s_tx_508, s_tx_509, s_tx_5f8, s_tx_fail;

// 規範 12.5 的 CAN 看門狗（2026-11-09）：本次 session 收過車端任一訊框（0x500/0x501/0x5F0）後，
// 超過 VEH_CAN_LOST_MS 沒再收到 → inputs.vehicle_can_lost。session 從 IDLE→PARAM_EXCHANGE 起算，
// 在第一幀之前不算異常（規範：首次收到之後才計）。上面的 s_rx_*_seen 是開機以來的，不能拿來用。
#define VEH_CAN_LOST_MS 1000u
static bool     s_veh_rx_seen;      // 本次 session 收過車端訊框
static uint32_t s_veh_rx_ms;        // 最後一次收到的時間

#define AGE_NEVER 0xFFFFFFFFu
static uint32_t age_of(bool seen, uint32_t last_ms, uint32_t now_ms)
{
    return seen ? (now_ms - last_ms) : AGE_NEVER;
}

// ── Trace（曲線取樣 + 數值變動 Log）─────────────────────────────────────────────
//
// 變動偵測放在這裡而不是 tes_sm.c —— tes_protocol/tes_sm 必須維持零平台依賴，
// 不能碰 PSRAM、FreeRTOS 或字串格式化。

#define TRACE_SAMPLE_PERIOD_MS  5000u   // 充電中的曲線取樣間隔
#define TRACE_DV_01V            5u      // 輸出電壓變動 ≥0.5V 才記
#define TRACE_DI_01A            5u      // 輸出電流變動 ≥0.5A 才記
#define TRACE_DREQ_01A          5u      // BMS 請求電流變動 ≥0.5A 才記

static uint32_t s_trace_session      = 0;   // 目前 session id（0 = 不在充電流程中）
static uint32_t s_trace_session_t0   = 0;   // session 起點的 tick_ms
static uint32_t s_trace_last_sample  = 0;
static bool     s_trace_prev_valid   = false;

// 上一次已記錄的數值快照
static struct {
    uint8_t  state;
    uint8_t  cp_state;
    uint8_t  fault_source;
    bool     relay, lock, vp;
    bool     psu_connected;
    uint8_t  v500_status, v500_fault;
    uint16_t v500_req_current_01a;
    uint16_t v500_req_voltage_01v;
    uint8_t  c508_status, c508_fault;
    uint8_t  soc;
    uint16_t out_v_01v, out_i_01a;
    float    psu_set_v, psu_set_i;
} s_prev;

static const char *tr_state(uint8_t s)
{
    static const char *n[] = { "IDLE","PARAM_EXCHANGE","PRE_CHARGE","CHARGING",
                              "ENDING","FAULT","EMERGENCY","FINALIZE" };
    return (s < 8) ? n[s] : "?";
}

static const char *tr_cp(uint8_t s)
{
    static const char *n[] = { "UNKNOWN","OFF","ON","ERROR" };
    return (s < 4) ? n[s] : "?";
}

// 只在數值真的變動時寫入 Log。第一次呼叫會輸出一整批基準值。
static void trace_track(const tes_snapshot_t *snap, const tes_sm_outputs_t *out,
                        const tes_sm_inputs_t *in)
{
    const uint32_t sid = s_trace_session;
    uint16_t out_v = (uint16_t)(snap->output_voltage * 10.0f + 0.5f);
    uint16_t out_i = (uint16_t)(snap->output_current * 10.0f + 0.5f);
    uint16_t req_i = in->vehicle_status.charge_current_cmd;
    uint16_t req_v = in->vehicle_status.charge_voltage_limit;

    if (!s_trace_prev_valid) {
        s_trace_prev_valid = true;
        trace_svc_logf(sid, "--- baseline state=%s cp=%s soc=%u%%",
                       tr_state(snap->state), tr_cp(snap->cp_state), (unsigned)snap->soc);
        goto store;
    }

    if (snap->state != s_prev.state)
        trace_svc_logf(sid, "STATE %s -> %s", tr_state(s_prev.state), tr_state(snap->state));

    if (snap->cp_state != s_prev.cp_state)
        trace_svc_logf(sid, "CP %s -> %s (%.2fV)",
                       tr_cp(s_prev.cp_state), tr_cp(snap->cp_state), in->cp_voltage);

    if (out->relay_on != s_prev.relay)
        trace_svc_logf(sid, "RELAY %s", out->relay_on ? "CLOSED" : "OPEN");
    if (out->coupler_lock != s_prev.lock)
        trace_svc_logf(sid, "COUPLER LOCK %s", out->coupler_lock ? "ON" : "OFF");
    if (out->vp_relay != s_prev.vp)
        trace_svc_logf(sid, "VP RELAY %s", out->vp_relay ? "ON" : "OFF");

    if (snap->psu_connected != s_prev.psu_connected)
        trace_svc_logf(sid, "PSU %s", snap->psu_connected ? "CONNECTED" : "DISCONNECTED");

    if (snap->can.v500_status != s_prev.v500_status)
        trace_svc_logf(sid, "0x500 status 0x%02X -> 0x%02X",
                       s_prev.v500_status, snap->can.v500_status);
    if (snap->can.v500_fault != s_prev.v500_fault)
        trace_svc_logf(sid, "0x500 FAULT 0x%02X -> 0x%02X",
                       s_prev.v500_fault, snap->can.v500_fault);

    if (snap->can.c508_status != s_prev.c508_status)
        trace_svc_logf(sid, "0x508 status 0x%02X -> 0x%02X",
                       s_prev.c508_status, snap->can.c508_status);
    if (snap->can.c508_fault != s_prev.c508_fault)
        trace_svc_logf(sid, "0x508 FAULT 0x%02X -> 0x%02X",
                       s_prev.c508_fault, snap->can.c508_fault);

    if (req_v != s_prev.v500_req_voltage_01v)
        trace_svc_logf(sid, "BMS Vlimit %.1fV -> %.1fV",
                       s_prev.v500_req_voltage_01v / 10.0f, req_v / 10.0f);

    if ((uint16_t)abs((int)req_i - (int)s_prev.v500_req_current_01a) >= TRACE_DREQ_01A)
        trace_svc_logf(sid, "BMS Ireq %.1fA -> %.1fA",
                       s_prev.v500_req_current_01a / 10.0f, req_i / 10.0f);

    if (snap->soc != s_prev.soc)
        trace_svc_logf(sid, "SOC %u%% -> %u%%", (unsigned)s_prev.soc, (unsigned)snap->soc);

    if ((uint16_t)abs((int)out_v - (int)s_prev.out_v_01v) >= TRACE_DV_01V)
        trace_svc_logf(sid, "Vout %.1fV -> %.1fV", s_prev.out_v_01v / 10.0f, out_v / 10.0f);

    if ((uint16_t)abs((int)out_i - (int)s_prev.out_i_01a) >= TRACE_DI_01A)
        trace_svc_logf(sid, "Iout %.1fA -> %.1fA", s_prev.out_i_01a / 10.0f, out_i / 10.0f);

    if (out->set_psu_voltage && out->psu_voltage_target != s_prev.psu_set_v)
        trace_svc_logf(sid, "PSU SET V=%.1f", out->psu_voltage_target);
    if (out->set_psu_current && out->psu_current_target != s_prev.psu_set_i)
        trace_svc_logf(sid, "PSU SET I=%.1f", out->psu_current_target);

    if (snap->fault_source != s_prev.fault_source && snap->fault_source != 0)
        trace_svc_logf(sid, "FAULT SOURCE=%u flags=0x%02X",
                       (unsigned)snap->fault_source, snap->last_fault_flags);

store:
    s_prev.state                = snap->state;
    s_prev.cp_state             = snap->cp_state;
    s_prev.fault_source         = snap->fault_source;
    s_prev.relay                = out->relay_on;
    s_prev.lock                 = out->coupler_lock;
    s_prev.vp                   = out->vp_relay;
    s_prev.psu_connected        = snap->psu_connected;
    s_prev.v500_status          = snap->can.v500_status;
    s_prev.v500_fault           = snap->can.v500_fault;
    s_prev.c508_status          = snap->can.c508_status;
    s_prev.c508_fault           = snap->can.c508_fault;
    s_prev.v500_req_voltage_01v = req_v;
    s_prev.soc                  = snap->soc;
    // 只在真的記錄過才更新門檻類數值，否則緩慢漂移會永遠達不到門檻
    if ((uint16_t)abs((int)req_i - (int)s_prev.v500_req_current_01a) >= TRACE_DREQ_01A)
        s_prev.v500_req_current_01a = req_i;
    if ((uint16_t)abs((int)out_v - (int)s_prev.out_v_01v) >= TRACE_DV_01V)
        s_prev.out_v_01v = out_v;
    if ((uint16_t)abs((int)out_i - (int)s_prev.out_i_01a) >= TRACE_DI_01A)
        s_prev.out_i_01a = out_i;
    if (out->set_psu_voltage) s_prev.psu_set_v = out->psu_voltage_target;
    if (out->set_psu_current) s_prev.psu_set_i = out->psu_current_target;
}

static void trace_sample_now(const tes_snapshot_t *snap, const tes_sm_inputs_t *in)
{
    trace_sample_t s = {
        .session_id      = s_trace_session,
        .t_ms            = in->tick_ms - s_trace_session_t0,
        .voltage_01v     = (uint16_t)(snap->output_voltage * 10.0f + 0.5f),
        .current_01a     = (uint16_t)(snap->output_current * 10.0f + 0.5f),
        .req_current_01a = in->vehicle_status.charge_current_cmd,
        .soc             = snap->soc ? snap->soc : s_last_soc,
        .state           = (uint8_t)snap->state,
    };
    trace_svc_add_sample(&s);
    s_trace_last_sample = in->tick_ms;
}

// 規範沒定義的內容（保留 ID、預備／備用位元）：只記錄給車輛辨識用，不進狀態機
static void note_vehicle_ext(const can_frame_t *f, uint32_t now_ms)
{
    vehicle_ext_event_t e = vehicle_ext_note(f->id, f->data, f->dlc, now_ms);
    if (e == VEHICLE_EXT_NONE || s_trace_session == 0) return;
    const uint8_t *d = f->data;     // can_frame_t 收進來時沒填滿的 byte 不一定是 0，只印 dlc 個
    char hex[8 * 3 + 1] = "";
    for (int i = 0; i < f->dlc && i < 8; i++) snprintf(hex + i * 3, 4, "%02X ", d[i]);
    trace_svc_logf(s_trace_session, "EXT 0x%03lX %s[%u] %s", (unsigned long)f->id,
                   e == VEHICLE_EXT_NEW ? "new " : "", (unsigned)f->dlc, hex);
}

static void log_vehicle_signature(void)
{
    static vehicle_ext_t t;         // 只有這個 task 用；放 stack 太大
    char sig[VEHICLE_EXT_SIG_LEN];
    vehicle_ext_get(&t);
    vehicle_ext_signature(&t, sig, sizeof sig);
    trace_svc_logf(s_trace_session, "SIG %s", sig);
}

static void drain_can_rx_queue(tes_sm_inputs_t *in, uint32_t now_ms)
{
    can_frame_t frame;
    while (xQueueReceive(g_can_rx_queue, &frame, 0) == pdTRUE) {
        note_vehicle_ext(&frame, now_ms);
        switch (frame.id) {
        case 0x500:
            tes_codec_decode_vehicle_status(frame.data, frame.dlc, &in->vehicle_status);
            s_rx_500++; s_rx_500_ms = now_ms; s_rx_500_seen = true;
            break;
        case 0x501:
            tes_codec_decode_vehicle_params(frame.data, frame.dlc, &in->vehicle_params);
            s_rx_501++; s_rx_501_ms = now_ms; s_rx_501_seen = true;
            break;
        case 0x5F0:
            tes_codec_decode_vehicle_emergency(frame.data, frame.dlc, &s_last_5f0);
            in->vehicle_emergency = (s_last_5f0.error_request_flags & 0x01) != 0;
            s_rx_5f0++; s_rx_5f0_ms = now_ms; s_rx_5f0_seen = true;
            break;
        default: continue;
        }
        s_veh_rx_seen = true;           // 只有上面三個車端 ID 會走到這裡
        s_veh_rx_ms   = now_ms;
    }
    in->vehicle_can_lost = s_veh_rx_seen && s_sm.state != TES_STATE_IDLE &&
                           (uint32_t)(now_ms - s_veh_rx_ms) > VEH_CAN_LOST_MS;
}

// CAN 送出失敗（TX queue 滿、bus-off）以前是完全靜默的。
// 這裡改為節流記錄，避免在無車端連線時每 100ms 洗版。
static void can_send_checked(const can_frame_t *f, uint32_t *ok_counter)
{
    static uint32_t fail_streak = 0;
    if (can_driver_send(f, 0) == ESP_OK) {
        if (ok_counter) (*ok_counter)++;
        if (fail_streak) {
            ESP_LOGI(TAG, "CAN TX recovered after %lu failures",
                     (unsigned long)fail_streak);
            fail_streak = 0;
        }
        return;
    }
    s_tx_fail++;
    if ((++fail_streak % 100u) == 1u) {
        ESP_LOGW(TAG, "CAN TX 0x%03lX failed (%lu consecutive)",
                 (unsigned long)f->id, (unsigned long)fail_streak);
    }
}

// ── 工作台測試模式（/hw 頁面手動切輸出）──────────────────────────────────────
// 條件寫在這裡、不寫在 hwtest_svc：它們讀的就是狀態機本 tick 的輸入與結果。
// 每 tick 都重新判斷，任何一條不成立，hwtest_svc_tick() 就在同一個 tick 結束
// 接管，下面 execute_outputs() 寫到腳位的就是狀態機自己的輸出。
//
// 只在「確定沒有車」時允許：狀態機在 IDLE、沒有緊急停止鎖存、CP 在 OFF 範圍
// 以下、最近 3 秒沒收到 0x500。之後有人按 START、插上車、按緊急停止，接管
// 都會立刻結束。PSU 設定值與 CAN 發送不受測試模式影響。
#define BENCH_CP_MAX_V       1.9f    // 與 CP_STATE_OFF 的上限相同
#define BENCH_CAN_QUIET_MS   3000u

static void bench_test_override(const tes_sm_inputs_t *in, tes_sm_outputs_t *out)
{
    hwtest_block_t block = HWTEST_OK;
    if (s_sm.state != TES_STATE_IDLE)            block = HWTEST_BLOCK_NOT_IDLE;
    else if (in->emergency_requested)            block = HWTEST_BLOCK_EMERGENCY;
    else if (in->cp_voltage >= BENCH_CP_MAX_V)   block = HWTEST_BLOCK_CP_PRESENT;
    else if (s_rx_500_seen &&
             in->tick_ms - s_rx_500_ms < BENCH_CAN_QUIET_MS)
                                                 block = HWTEST_BLOCK_VEHICLE_CAN;

    uint8_t m;
    bool active = hwtest_svc_tick(block, in->tick_ms, &m);
    if (active) {
        out->relay_on     = (m & HWTEST_OUT_RELAY) != 0;
        out->coupler_lock = (m & HWTEST_OUT_LOCK)  != 0;
        out->vp_relay     = (m & HWTEST_OUT_VP)    != 0;
    }
    led_driver_set_test(active,
        ((m & HWTEST_OUT_LED_STANDBY)  ? LED_TEST_STANDBY  : 0) |
        ((m & HWTEST_OUT_LED_CHARGING) ? LED_TEST_CHARGING : 0) |
        ((m & HWTEST_OUT_LED_ERROR)    ? LED_TEST_ERROR    : 0));
}

static void execute_outputs(const tes_sm_outputs_t *out)
{
    hal_gpio_relay_set(out->relay_on);
    hal_gpio_coupler_lock_set(out->coupler_lock);
    hal_gpio_vp_relay_set(out->vp_relay);

    if (out->set_psu_voltage) psu_driver_set_voltage(out->psu_voltage_target);
    if (out->set_psu_current) psu_driver_set_current(out->psu_current_target);

    if (out->tx_charger_status) {
        can_frame_t f = { .id = 0x508, .dlc = 8 };
        tes_codec_encode_charger_status(&out->status_508, f.data);
        can_send_checked(&f, &s_tx_508);
    }
    if (out->tx_charger_params) {
        can_frame_t f = { .id = 0x509, .dlc = 8 };
        tes_codec_encode_charger_params(&out->params_509, f.data);
        can_send_checked(&f, &s_tx_509);
    }
    if (out->tx_emergency) {
        can_frame_t f = { .id = 0x5F8, .dlc = 8 };
        tes_codec_encode_charger_emergency(&out->emergency_5f8, f.data);
        can_send_checked(&f, &s_tx_5f8);
    }
}

// 電源節點能給的電流上限（額定電流、可用功率 ÷ 輸出電壓，psu_driver_current_cap_01a）跟
// 最大電流設定取小的（2026-10-17）。輸出電壓會跟著電池慢慢爬，上限每 tick 都可能差一點：
// 差 0.5 A 以上才更新，0x508 的可用電流不會一直抖。節點那邊也會照它量到的電壓再收一次。
// 沒有 PSU、或節點沒給上限：照舊用設定值 —— 現場所有機器都是這樣
static uint16_t power_capped_current(uint16_t max_01a, uint16_t max_v_01v, const psu_status_t *psu)
{
    static uint16_t s_cap;
    uint16_t cap = psu_driver_current_cap_01a(psu, max_v_01v);
    if (cap == 0 || s_cap == 0 || cap + 5 <= s_cap || cap >= s_cap + 5) s_cap = cap;
    return s_cap && s_cap < max_01a ? s_cap : max_01a;
}

void task_tes_sm(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "started");

    // static：charger_config_t 約 500 bytes，放堆疊上等於每 tick 佔掉
    // task_tes_sm 八分之一的空間。這個任務只有一個實例，static 沒有重入問題。
    static charger_config_t cfg;
    config_svc_get_copy(&cfg);
    tes_sm_config_t sm_cfg = {
        .max_voltage_01v   = cfg.max_voltage_01v,
        .max_current_01a   = cfg.max_current_01a,
        .target_soc        = cfg.target_soc,
        .manufacturer_code = 0x0001,
    };
    tes_sm_init(&s_sm, &sm_cfg);

    tes_sm_inputs_t  inputs;
    tes_sm_outputs_t outputs;
    memset(&inputs, 0, sizeof(inputs));

    // Auto Volt 的待機追蹤：開機時已在 main.c 量過一次，這裡在 IDLE（沒有負載）時
    // 繼續取樣，電源爬得慢或之後才到穩態，Max Voltage 會跟著往上（只往上）。
    static auto_volt_t s_auto_volt;
    auto_volt_init(&s_auto_volt, AUTO_VOLT_MIN_01V, adc_driver_board()->max_volt_01v,
                   platform_tick_ms());

    TickType_t last_wake = xTaskGetTickCount();

    while (1) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(TICK_MS));

        inputs.tick_ms = platform_tick_ms();

        uint8_t btn_evt;
        while (xQueueReceive(g_btn_event_queue, &btn_evt, 0) == pdTRUE) {
            if (btn_evt == EVT_BUTTON_START) {
                inputs.start_requested = true;
                ESP_LOGI(TAG, "START button received");
            } else if (btn_evt == EVT_BUTTON_STOP) {
                inputs.stop_requested = true;
                ESP_LOGI(TAG, "STOP button received");
            } else if (btn_evt == EVT_FAULT_CLEAR) {
                inputs.fault_clear_requested = true;
                atomic_store(&g_emergency_stop, false); // 解除硬體緊急鎖存
                ESP_LOGI(TAG, "FAULT_CLEAR received");
            }
        }

        // 必須在 drain queue 之後才讀取：EVT_FAULT_CLEAR 會清除 g_emergency_stop，
        // 若先讀取則本 tick 仍會看到舊的 true，復歸就得多等一個 tick 才生效。
        inputs.emergency_requested = atomic_load(&g_emergency_stop);

        drain_can_rx_queue(&inputs, inputs.tick_ms);

        inputs.cp_voltage       = g_adc_cp_voltage;
        inputs.cp_sample_seq    = g_adc_cp_seq;
        inputs.measured_voltage = g_adc_output_voltage;

        psu_status_t psu = psu_driver_get_status();
        inputs.psu_connected = psu.connected && !psu.monitor_only;   // 只看不控制：斷線不停充
        inputs.psu_slow_link = psu.slow_link;
        inputs.psu_not_ready = psu.not_ready;
        inputs.psu_voltage   = psu.voltage;
        inputs.psu_current   = psu.current;

        // 實測電流（2026-10-17）：節點宣告會報電流（CAP REPORT_I）而且這一筆有效。
        // LianMing 與只量電流的量測節點都算
        bool i_reported = psu.connected && psu.caps_known && (psu.caps & PSU_CAP_REPORT_I);
        bool i_valid    = i_reported && (psu.flags & PSU_ST_I_VALID);
        // 可命令 = 節點接受 SET 電流（LianMing）。量測節點不行：硬過電流只對它做
        bool i_commandable = psu.connected && psu.caps_known && (psu.caps & PSU_CAP_SET_I);
        // 「要求電流卻量不到」不再把讀值判成不可信（舊的 isense_check，2026-12-08 拿掉）：那會退回 ADC-only
        // 繼續充 —— 正是「插座斷電、電池倒灌、充電停不下來」的情況。改由狀態機停機（tes_sm.c check_no_current）
        inputs.current_measured = i_valid;
        inputs.measured_current = psu.current;
        inputs.psu_commandable  = i_commandable;

        // 一致性快照：這些值會直接進入 0x508/0x509 廣播給 BMS，
        // 不能出現「新電壓 + 舊電流」這種被 setter 寫到一半的組合。
        config_svc_get_copy(&cfg);
        inputs.max_voltage_01v    = cfg.max_voltage_01v;
        inputs.max_current_01a    = power_capped_current(cfg.max_current_01a, cfg.max_voltage_01v, &psu);
        inputs.target_soc         = cfg.target_soc;
        inputs.stop_mode          = cfg.stop_mode;
        inputs.stop_voltage_01v   = cfg.stop_voltage_01v;
        inputs.charge_timer_min   = cfg.charge_timer_min;
        inputs.stop_energy_wh     = cfg.stop_energy_wh;
        inputs.session_energy_wh  = s_session_active ? s_session_energy_wh : 0.0f;
        inputs.auto_start_enabled = cfg.auto_start;
        // 自動續充的上限與「依時間停止」：前幾段已經充的時間要算進去（電量本來就是整段累計）
        if (s_retry.cap_01a && s_retry.cap_01a < inputs.max_current_01a) {
            // 上限壓低不能讓自動開始從「超過 15 A 停用」變成啟用
            if (inputs.max_current_01a > 150u) inputs.auto_start_enabled = false;
            inputs.max_current_01a = s_retry.cap_01a;
        }
        if (s_session_active) {
            uint32_t base_min = s_session_end_sec / 60u;
            inputs.charge_timer_min = base_min < inputs.charge_timer_min ? (uint16_t)(inputs.charge_timer_min - base_min) : 0;
        }
        // 韌體更新中（線上或上傳，2026-10-27）不開始充電：更新一完成就重開機，會把剛開始的充電硬切掉。
        // 按鍵、網頁、App、MQTT、排程都是 start_requested，自動開始看 auto_start_enabled，一起擋
        if (ota_svc_busy()) {
            if (inputs.start_requested) ESP_LOGW(TAG, "START ignored: firmware update in progress");
            inputs.start_requested    = false;
            inputs.auto_start_enabled = false;
        }

        tes_sm_tick(&s_sm, &inputs, &outputs);

        // 藍牙電源降太慢被車子中止 → 用車子中止前要求的電流自動續充（slow_retry.h）
        slow_retry_in_t ri = {
            .tick_ms = inputs.tick_ms, .state = s_sm.state,
            .stop_reason = s_sm.last_stop_reason, .fault_source = s_sm.fault_source,
            .vehicle_fault = inputs.vehicle_status.fault_flags,
            .req_01a = inputs.vehicle_status.charge_current_cmd, .current_a = psu.current,
            .limit_01a = inputs.max_current_01a,
            .slow_supply = psu.slow_link && i_commandable && i_valid,
            .supply_ready = inputs.psu_connected && !psu.not_ready,
            .user_start = inputs.start_requested,
            .cancel = inputs.stop_requested || inputs.emergency_requested || ota_svc_busy(),
        };
        bool was_pending = s_retry.pending;
        bool resume_now  = slow_retry_tick(&s_retry, &ri);
        bool user_cancel = was_pending && !s_retry.pending && !resume_now && inputs.stop_requested;
        if (resume_now)
            ESP_LOGW(TAG, "resume #%u at %u.%u A: supply could not follow the vehicle",
                     s_retry.count, s_retry.cap_01a / 10u, s_retry.cap_01a % 10u);
        atomic_store(&g_slow_retry, (uint32_t)s_retry.cap_01a | (uint32_t)s_retry.count << 16 |
                                    (uint32_t)slow_retry_wait_s(&s_retry, inputs.tick_ms) << 24);
        bench_test_override(&inputs, &outputs);
        execute_outputs(&outputs);

        // Auto Volt 只能在充電流程外改 Max Voltage。要放在 tick 之後、用 tick 之後的狀態：
        // 新值下一個 tick 的 get_copy 才拿到，放在 tick 之前的話，按下 START 的那一拍
        // 算出的新值會在 PARAM_EXCHANGE 的第一拍才生效 —— VLIM2 在握手中途改變
        if (cfg.auto_voltage) {
            uint16_t up = auto_volt_idle_step(&s_auto_volt,
                                              (uint16_t)(g_adc_output_voltage * 10.0f + 0.5f),
                                              inputs.tick_ms, s_sm.state == TES_STATE_IDLE,
                                              cfg.max_voltage_01v);
            // 可以設定的藍牙電源：電壓是我們寫進去的，再拿 ADC 量回來當設定值，每次開機都會少
            // 0.3 V 左右（實測 101 → 100.7 → 100.3）。改跟電源自己的設定值，才會停在同一個數字
            if (psu.set_v_01v) {
                uint16_t v = psu.set_v_01v;
                up = (s_sm.state == TES_STATE_IDLE && v != cfg.max_voltage_01v && v >= AUTO_VOLT_MIN_01V &&
                      v <= adc_driver_board()->max_volt_01v) ? v : 0;
            }
            if (up) {
                config_svc_override_voltage(up);   // 下一個 tick 的 get_copy 就會拿到
            }
            if (s_auto_volt.over_01v != config_svc_volt_over())
                config_svc_set_volt_over(s_auto_volt.over_01v);
        } else if (config_svc_volt_over()) {
            config_svc_set_volt_over(0);            // 關掉 Auto Volt 就不再警告
        }

        // Cache last sent TX frames for CAN diag
        if (outputs.tx_charger_status) s_last_508       = outputs.status_508;
        if (outputs.tx_charger_params)  s_last_509       = outputs.params_509;
        if (outputs.tx_emergency)       s_last_5f8       = outputs.emergency_5f8;

        inputs.start_requested       = resume_now;   // 續充：下一拍走一般的 START
        inputs.slow_pause            = s_retry.pause; // 車子一次降太多：下一拍自己先停
        inputs.stop_requested        = false;
        inputs.fault_clear_requested = false;
        inputs.vehicle_emergency     = false; // 每 tick 重置：只反映本 tick 收到的 0x5F0 幀

        tes_snapshot_t snap = tes_sm_get_snapshot(&s_sm);
        const uint32_t seg_s = snap.elapsed_seconds;     // 這一段的秒數
        if (s_session_active && snap.state == TES_STATE_CHARGING) snap.elapsed_seconds += s_session_end_sec;
        if (snap.soc) s_last_soc = snap.soc;
        snap.soc = slow_retry_show_soc(&s_retry, snap.soc, s_last_soc);   // 等續充時不要顯示 0%
        snap.energy_wh     = s_session_active ? s_session_energy_wh : 0.0f;
        g_session_ah       = s_session_active ? s_session_ah : 0.0f;
        snap.psu_connected = psu.connected;
        if (snap.fault_source == FAULT_SRC_NONE) atomic_store(&g_fault_code, 0);
        // CAN diag — RX side
        snap.can.v500_fault        = inputs.vehicle_status.fault_flags;
        snap.can.v500_status       = inputs.vehicle_status.status_flags;
        snap.can.v500_req_current  = inputs.vehicle_status.charge_current_cmd / 10.0f;
        snap.can.v500_req_voltage  = inputs.vehicle_status.charge_voltage_limit / 10.0f;
        snap.can.v500_max_voltage  = inputs.vehicle_status.max_charge_voltage / 10.0f;
        snap.can.v501_seq          = inputs.vehicle_params.seq_num;
        snap.can.v501_soc          = inputs.vehicle_params.soc;
        snap.can.v501_max_time     = inputs.vehicle_params.max_charge_time_min;
        snap.can.v501_eta          = inputs.vehicle_params.est_end_time_min;
        snap.can.v5f0_flags        = s_last_5f0.error_request_flags;
        snap.can.v5f0_max_current  = s_last_5f0.max_charge_current_01a / 10.0f;
        snap.can.v5f0_maker        = s_last_5f0.manufacturer_id;
        // CAN diag — TX side
        snap.can.c508_fault        = s_last_508.fault_flags;
        snap.can.c508_status       = s_last_508.status_flags;
        snap.can.c508_avail_voltage= s_last_508.available_voltage / 10.0f;
        snap.can.c508_avail_current= s_last_508.available_current / 10.0f;
        snap.can.c508_fault_voltage= s_last_508.fault_detect_voltage / 10.0f;
        snap.can.c509_seq          = s_last_509.seq_num;
        snap.can.c509_rated_kw     = s_last_509.rated_power_50w;
        snap.can.c509_voltage      = s_last_509.actual_voltage / 10.0f;
        snap.can.c509_current      = s_last_509.actual_current / 10.0f;
        snap.can.c509_remaining    = s_last_509.remaining_time_min;
        snap.can.c5f8_flags        = s_last_5f8.emergency_flags;
        snap.can.c5f8_maker        = s_last_5f8.manufacturer_id;
        // CAN diag — 收發活性與匯流排健康度
        snap.can.rx_500_count = s_rx_500;
        snap.can.rx_501_count = s_rx_501;
        snap.can.rx_5f0_count = s_rx_5f0;
        snap.can.rx_500_age_ms = age_of(s_rx_500_seen, s_rx_500_ms, inputs.tick_ms);
        snap.can.rx_501_age_ms = age_of(s_rx_501_seen, s_rx_501_ms, inputs.tick_ms);
        snap.can.rx_5f0_age_ms = age_of(s_rx_5f0_seen, s_rx_5f0_ms, inputs.tick_ms);
        snap.can.tx_508_count = s_tx_508;
        snap.can.tx_509_count = s_tx_509;
        snap.can.tx_5f8_count = s_tx_5f8;
        snap.can.tx_fail_count = s_tx_fail;
        {
            can_health_t h;
            can_driver_get_health(&h);
            snap.can.bus_state     = h.state;
            snap.can.bus_tx_err    = h.tx_err;
            snap.can.bus_rx_err    = h.rx_err;
            snap.can.bus_arb_lost  = h.arb_lost;
            snap.can.bus_err_count = h.bus_err;
            snap.can.bus_rx_missed = h.rx_missed;
        }
        if (xSemaphoreTake(g_snapshot_mutex, 0) == pdTRUE) {
            g_snapshot = snap;
            xSemaphoreGive(g_snapshot_mutex);
        }

        // Energy accumulation during CHARGING
        if (snap.state == TES_STATE_CHARGING && s_session_active &&
            snap.output_voltage > 0.0f && snap.output_current > 0.0f) {
            s_session_energy_wh += snap.output_voltage * snap.output_current / 360000.0f;
            s_session_ah        += snap.output_current / 360000.0f;   // A × 10 ms ÷ 3600 s
            if (psu.connected) s_session_psu_seen = true;
            if (psu.approx)    s_session_approx   = true;
        }

        // Trace：數值變動 Log（每 tick 比對，只有真的變了才寫）
        // + 充電中每 5s 取一次曲線樣本
        if (s_trace_session != 0) {
            trace_track(&snap, &outputs, &inputs);
            if (snap.state == TES_STATE_CHARGING &&
                (uint32_t)(inputs.tick_ms - s_trace_last_sample) >= TRACE_SAMPLE_PERIOD_MS) {
                trace_sample_now(&snap, &inputs);
            }
        }

        // 電池紀錄：每秒一次（只顯示用）
        static uint32_t s_batt_ms;
        if (s_trace_session != 0 && (uint32_t)(inputs.tick_ms - s_batt_ms) >= 1000u) {
            s_batt_ms = inputs.tick_ms;
            battery_log_tick(inputs.tick_ms, snap.state == TES_STATE_CHARGING, snap.soc, snap.output_voltage,
                             snap.output_current, s_session_ah, inputs.current_measured);
        }

        static tes_state_t s_last_state = TES_STATE_IDLE;
        const bool state_changed = snap.state != s_last_state;
        if (state_changed) {
            tes_state_t prev  = s_last_state;
            tes_state_t curr  = snap.state;
            // 順序必須與 tes_state_t 完全一致（tes_types.h）：
            // IDLE, PARAM_EXCHANGE, PRE_CHARGE, CHARGING, ENDING, FAULT, EMERGENCY, FINALIZE
            static const char *state_names[] = {
                "IDLE","PARAM_EXCHANGE","PRE_CHARGE","CHARGING",
                "ENDING","FAULT","EMERGENCY","FINALIZE"
            };
            const int n_states = (int)(sizeof(state_names) / sizeof(state_names[0]));
            const char *name      = ((int)curr < n_states) ? state_names[curr] : "?";
            const char *prev_name = ((int)prev < n_states) ? state_names[prev] : "?";
            ESP_LOGI(TAG, "state: %s -> %s  psu_conn=%d cp_v=%.2f fault_src=%u",
                     prev_name, name,
                     inputs.psu_connected, inputs.cp_voltage,
                     (unsigned)snap.fault_source);
            s_last_state = curr;

            // Session 結束回到 IDLE 也清掉車端資料（2026-11-09，模擬器抓到）：IDLE 的 auto_start
            // 拿 0x500 bit0 的 0→1 邊緣當「車子要充電」，留著上一輪最後那幀（許可=1）的話，
            // 待機鎖一解除就被當成新的邊緣 —— 按 STOP 或拔槍後 10 ms 就自己重新開始，槍沒插也一樣。
            // 清掉之後，只有車子真的再送一幀許可=1 才算
            if (curr == TES_STATE_IDLE && prev != TES_STATE_IDLE) {
                memset(&inputs.vehicle_status, 0, sizeof(inputs.vehicle_status));
                memset(&inputs.vehicle_params, 0, sizeof(inputs.vehicle_params));
            }

            // Clear stale CAN data from IDLE auto-start broadcast period on session start
            if (curr == TES_STATE_PARAM_EXCHANGE && prev == TES_STATE_IDLE) {
                memset(&inputs.vehicle_status, 0, sizeof(inputs.vehicle_status));
                memset(&inputs.vehicle_params, 0, sizeof(inputs.vehicle_params));
                s_veh_rx_seen = false;   // CAN 看門狗從這一輪的第一幀起算
                s_end.set     = false;
            }
            // 自動續充接著用同一個 session：曲線、Log、電池紀錄都不重新起算
            if (curr == TES_STATE_PARAM_EXCHANGE && prev == TES_STATE_IDLE && !s_session_active) {
                vehicle_ext_session_start();
                battery_log_session_start();
                s_last_soc = 0;

                // Trace session 從 PARAM_EXCHANGE 起算（不是 CHARGING）——
                // 握手階段正是故障最常發生的地方，Log 必須涵蓋它。
                s_trace_session     = trace_svc_session_begin();
                s_trace_session_t0  = inputs.tick_ms;
                s_trace_last_sample = inputs.tick_ms;
                s_trace_prev_valid  = false;
                memset(&s_prev, 0, sizeof(s_prev));
            }

            // 每次狀態轉換都補一個樣本，讓曲線保有轉折點
            if (s_trace_session != 0) {
                trace_sample_now(&snap, &inputs);
            }

            // Session start
            if (curr == TES_STATE_CHARGING && !s_session_active) {
                s_session_active    = true;
                s_session_energy_wh = 0.0f;
                s_session_ah        = 0.0f;
                s_session_end_sec   = 0;
                s_pause_n           = 0;
                s_soc_start         = snap.soc;
                s_session_psu_seen  = false;
                s_session_approx    = false;
                time_t now = time(NULL);
                s_session_start_epoch = (now > 1600000000) ? (uint32_t)now : 0u;
                s_session_start_up_ms = inputs.tick_ms;
            } else if (curr == TES_STATE_CHARGING && s_pause_n && s_pause[s_pause_n - 1].gap_s == 0) {
                uint32_t gap = (inputs.tick_ms - s_pause_ms + 500u) / 1000u;
                s_pause[s_pause_n - 1].gap_s = gap > 0xFFFFu ? 0xFFFFu : gap ? (uint16_t)gap : 1u;
                trace_svc_logf(s_trace_session, "RESUME #%u after %lu s, limit %.1fA", (unsigned)s_pause_n,
                               (unsigned long)gap, s_retry.cap_01a / 10.0f);
            }
            // Capture duration + output voltage the tick we leave CHARGING —
            // by the time we reach IDLE the relay is open and both read ~0.
            if (prev == TES_STATE_CHARGING) {
                s_session_end_sec += seg_s;
                s_session_end_v   = snap.output_voltage;
            }
            if (curr == TES_STATE_FAULT || curr == TES_STATE_EMERGENCY) {
                const fault_facts_t ff = {
                    .source = snap.fault_source, .ctx_a = snap.fault_ctx_a, .ctx_b = snap.fault_ctx_b,
                    .can_seen = s_veh_rx_seen, .cp_on = snap.cp_state == CP_STATE_ON,
                    .was_active = prev == TES_STATE_PARAM_EXCHANGE || prev == TES_STATE_PRE_CHARGE || prev == TES_STATE_CHARGING,
                };
                uint16_t code = fault_code_make(&ff);
                uint8_t  rep  = fault_repeat_add(&s_fault_repeat, code, s_session_active ? s_session_end_sec : 0);
                atomic_store(&g_fault_code, code | ((uint32_t)rep << 16));
                trace_svc_logf(s_trace_session, "FAULT CODE E%03u x%u", (unsigned)code, (unsigned)rep);
            }
            // 這一段怎麼結束的，在第一個終止狀態就記下來：等續充的期間故障會被清掉。急停一律以急停為準
            if (s_session_active && ((!s_end.set && (curr == TES_STATE_IDLE || curr == TES_STATE_FAULT)) ||
                                     curr == TES_STATE_EMERGENCY)) {
                s_end.set          = true;
                s_end.reason       = snap.stop_reason;
                s_end.fault_source = snap.fault_source;
                s_end.fault_ctx_a  = snap.fault_ctx_a;
                s_end.fault_sub    = snap.fault_source ? (uint8_t)((uint16_t)atomic_load(&g_fault_code) % 10u) : 0;
            }
        }

        // 停充點：slow_retry 決定要續充的那一拍記下來
        if (s_session_active && s_retry.pending && !was_pending && s_pause_n < PAUSE_MAX) {
            s_pause_ms = inputs.tick_ms;
            s_pause[s_pause_n++] = (charge_pause_t){
                .session_id = s_trace_session,
                .t_s        = (inputs.tick_ms - s_session_start_up_ms) / 1000u,
                .req_01a    = s_retry.cap_01a,
                .cur_01a    = (uint16_t)(psu.current * 10.0f + 0.5f),
                .soc        = s_last_soc,
            };
            trace_svc_logf(s_trace_session, "PAUSE #%u (%s) SOC %u%%: supply too slow, vehicle asked %.1fA, output %.1fA",
                           (unsigned)s_pause_n, s_retry.own ? "charger" : "vehicle", (unsigned)s_last_soc, s_retry.cap_01a / 10.0f, psu.current);
        }
        if (s_retry.pending && s_pause_n) s_pause[s_pause_n - 1].fault = s_retry.flags | (s_retry.own ? PAUSE_OWN_STOP : 0u);
        if (user_cancel) { s_end.set = true; s_end.reason = STOP_REASON_USER; s_end.fault_source = FAULT_SRC_NONE; s_end.fault_ctx_a = 0; s_end.fault_sub = 0; }

        // 整次充電結束才結算成一筆：等續充時不算結束；取消、放棄、續充失敗時在那一拍結算
        const bool session_open = slow_retry_session_open(&s_retry, snap.state);
        const bool closed_late  = s_session_active && !session_open && !state_changed;
        if (s_session_active && !session_open) {
            // 停止原因由狀態機在 enter_ending()/enter_fault()/enter_emergency()
            // 直接記錄，這裡不再從 stop_mode 反推（舊做法會把使用者手動停止
            // 誤記成 NORMAL/TIMER/VOLTAGE，且 STOP_REASON_USER/BMS 永遠不會出現）。
            uint8_t reason = s_end.reason;
            float   stop_v = (reason == STOP_REASON_VOLTAGE) ? s_session_end_v : 0.0f;

            // 開始時還沒對時、現在對到了：用經過的時間回推（同一次開機，同一個時基）
            uint32_t start_epoch = s_session_start_epoch;
            if (!start_epoch) {
                time_t now = time(NULL);
                if (now > 1600000000)
                    start_epoch = (uint32_t)now - (inputs.tick_ms - s_session_start_up_ms) / 1000u;
            }
            charge_session_t sess = {
                .duration_s       = s_session_end_sec,
                .energy_wh        = s_session_energy_wh,
                .stop_voltage_v   = stop_v,
                .session_id       = s_trace_session,   // 連結到 trace 的曲線／Log
                .soc_start        = s_soc_start,
                .soc_end          = s_last_soc,
                .stop_reason      = reason,
                .energy_estimated = !s_session_psu_seen ? 1 : s_session_approx ? ENERGY_Q_APPROX : 0,
                // 故障診斷一併存進紀錄，讓歷史頁面能直接說明停止原因
                .fault_source     = s_end.fault_source,
                ._pad             = s_end.fault_sub,   // 故障碼的尾數；子模組的結構不改名，舊紀錄是 0
                .fault_ctx_a      = s_end.fault_ctx_a,
            };
            charger_event_t sess_evt = { .type = EVT_SESSION_COMPLETE,
                                         .timestamp_ms = inputs.tick_ms };
            session_event_t sev = {
                .rec = { .s = sess, .start_epoch = start_epoch, .ah = s_session_ah },
                .start_uptime_ms = s_session_start_up_ms,
            };
            // 再加欄位的話這個 memcpy 會靜默寫過頭，因此在編譯期就擋下來
            _Static_assert(sizeof(session_event_t) <= sizeof(sess_evt.payload),
                           "session_event_t exceeds charger_event_t.payload");
            memcpy(sess_evt.payload, &sev, sizeof sev);
            battery_log_session_end(s_trace_session, s_session_approx);   // 要在 publish 之前：task_log 收到就存
            log_svc_set_pauses(s_pause, s_pause_n);
            event_bus_publish(&sess_evt);
            s_session_active = false;
        }
        if (state_changed || closed_late) {
            charger_event_t evt = { .type = EVT_TES_STATE_CHANGED,
                                    .timestamp_ms = inputs.tick_ms };
            // 等續充時才結束的，狀態早就回到 IDLE：原本是故障停的就補送故障，不然使用者不會收到通知
            evt.payload[0] = (uint8_t)(closed_late && s_end.fault_source != FAULT_SRC_NONE ? TES_STATE_FAULT : snap.state);
            // 這一拍的 SOC（2026-12-10）：快照是在上面清掉車端資料之前算的，回到 IDLE 這一拍仍是最後的 SOC。
            // 訂閱者等收到事件再讀 g_snapshot 已經是下一拍、SOC 0 —— 充電完成通知因此一律「SOC 0%」
            evt.payload[1] = snap.soc;
            // 自動續充的中斷：通知端不當成充電結束（2026-12-27）。等待中被取消的話，那一拍（closed_late）再發一次讓它收尾
            evt.payload[2] = s_session_active && (snap.state == TES_STATE_IDLE || snap.state == TES_STATE_FAULT);
            event_bus_publish(&evt);

            // Trace session 結束：回到 IDLE 代表整個流程（含失敗的握手）已收尾。
            // 必須放在 EVT_SESSION_COMPLETE 發佈之後，那裡還要用 s_trace_session。
            if (snap.state == TES_STATE_IDLE && s_trace_session != 0 && !s_session_active) {
                log_vehicle_signature();     // 「EXT」「SIG」兩種 Log 行是車輛辨識的原始資料
                trace_svc_session_end(s_trace_session);
                s_trace_session = 0;
            }
        }
    }
}
