// 主機測試：gcc -std=c11 -Wall -Wextra -Werror -Icomponents/tes_sm/include -Icomponents/tes_protocol/include components/tes_sm/slow_retry.c components/tes_sm/tes_sm.c components/tes_protocol/tes_codec.c test/test_slow_retry.c -o t && ./t
// 電源降太慢被車子中止 → 用車子中止前要求的電流續充（2026-12-27）
#include "tes_protocol/slow_retry.h"
#include "tes_protocol/tes_sm.h"
#include "tes_protocol/tes_wire.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int n;
#define OK(x) do { n++; if (!(x)) { printf("FAIL line %d: %s (state %d cap %u count %u)\n", __LINE__, #x, i.state, r.cap_01a, r.count); exit(1); } } while (0)
static slow_retry_t r; static slow_retry_in_t i;

static int run(tes_state_t st, int ticks)      // 回傳送了幾次 START
{
    int s = 0; i.state = st;
    while (ticks-- > 0 && !s) { i.tick_ms += 10; s += slow_retry_tick(&r, &i); }     // 送出就停：之後該換狀態了
    return s;
}
static void fresh(void)
{
    memset(&r, 0, sizeof r); memset(&i, 0, sizeof i);
    i.tick_ms = 0xFFFFF000u;                   // 連計時溢位一起測
    i.slow_supply = i.supply_ready = true; run(TES_STATE_IDLE, 10);
}
static void charge_abort(uint16_t req, float amps, uint8_t flags)
{
    i.vehicle_fault = 0; i.req_01a = 543; i.current_a = 54; run(TES_STATE_PRE_CHARGE, 5); run(TES_STATE_CHARGING, 100);
    i.req_01a = req; i.current_a = amps; run(TES_STATE_CHARGING, 500);
    i.stop_reason = STOP_REASON_BMS; i.vehicle_fault = flags; i.req_01a = 0;
    run(TES_STATE_ENDING, 300); run(TES_STATE_FINALIZE, 1); i.vehicle_fault = 0;
}

// 接上真的狀態機：跟 task_tes_sm.c 一樣的順序，車子收到太大的電流 5 秒就中止
// own = false：不做「自己先停」，等車子中止（原本的行為）；own = true：車子一次降超過 15 A 就自己先停，車子不會記故障
static void with_sm(bool own)
{
    static tes_sm_t sm; static tes_sm_inputs_t in; static tes_sm_outputs_t out; tes_sm_config_t cfg = {0};
    memset(&in, 0, sizeof in); memset(&r, 0, sizeof r); tes_sm_init(&sm, &cfg);
    in.max_voltage_01v = 1010; in.target_soc = 100; in.measured_voltage = 90; in.psu_voltage = 90;
    in.psu_connected = in.psu_commandable = in.current_measured = in.psu_slow_link = true;
    float cur = 0, target = 0; int over = 0, sessions = 0, aborts = 0; tes_state_t prev = TES_STATE_IDLE; int soc = 7000, since = 0; bool active = false, retry = false; int records = 0, pauses = 0;
    for (int t = 1; t < 400000 && soc < 10000; t++) {
        in.tick_ms = (uint32_t)t * 10u; in.cp_sample_seq = (uint32_t)t / 10u;
        in.max_current_01a = 520; in.start_requested = t == 50 || retry;
        if (r.cap_01a && r.cap_01a < in.max_current_01a) in.max_current_01a = r.cap_01a;
        tes_sm_tick(&sm, &in, &out);
        slow_retry_in_t ri = { .tick_ms = in.tick_ms, .state = sm.state, .stop_reason = sm.last_stop_reason,
            .fault_source = sm.fault_source, .vehicle_fault = in.vehicle_status.fault_flags,
            .req_01a = in.vehicle_status.charge_current_cmd, .current_a = cur, .limit_01a = own ? in.max_current_01a : 0, .slow_supply = true, .supply_ready = true };
        bool was = r.pending; retry = slow_retry_tick(&r, &ri); in.slow_pause = r.pause;
        // 紀錄：整段算一筆，停充點另外記
        if (r.pending && !was) pauses++;
        if (sm.state == TES_STATE_CHARGING) active = true;
        if (active && !slow_retry_session_open(&r, sm.state)) { active = false; records++; }
        // 車子
        in.cp_voltage = out.vp_relay ? 9.0f : 0.0f;
        since = sm.state == TES_STATE_IDLE ? 0 : since + 1;
        if (since == 0) { memset(&in.vehicle_status, 0, sizeof in.vehicle_status); in.vehicle_status.status_flags = V500_ST_CONTACTOR_OPEN; over = 0; }
        in.vehicle_status.charge_voltage_limit = 1008; in.vehicle_params.soc = (uint8_t)(soc / 100);
        if (since == 50) in.vehicle_status.status_flags |= V500_ST_CHARGE_PERMIT;
        if (since == 100) in.vehicle_status.status_flags &= (uint8_t)~V500_ST_CONTACTOR_OPEN;
        if (sm.state == TES_STATE_CHARGING) {
            uint16_t want = soc >= 9000 ? 100 : soc >= 8000 ? 330 : 520;      // 80% 與 90% 各降一次
            in.vehicle_status.charge_current_cmd = want < in.max_current_01a ? want : in.max_current_01a;
            if (t % 20 == 0) soc++;
            over = cur > in.vehicle_status.charge_current_cmd / 10.0f + 10.0f ? over + 1 : 0;
            if (over > 500) { in.vehicle_status.fault_flags = 0x09; in.vehicle_status.status_flags = V500_ST_CONTACTOR_OPEN; aborts++; over = 0; }
        }
        if (sm.state == TES_STATE_CHARGING && prev != TES_STATE_CHARGING) sessions++;
        prev = sm.state;
        // 電源：每秒降 1.5 A、升 2 A
        if (out.set_psu_current) target = out.psu_current_target;
        if (!out.relay_on) cur = 0; else if (cur > target) cur -= 0.015f; else if (cur < target) cur += 0.02f;
        in.measured_current = in.psu_current = cur;
    }
    OK(soc >= 9999); OK(aborts == (own ? 0 : 2) && sessions == 3 && pauses == 2 && records + active == 1); OK(sm.fault_source == 0 || sm.state != TES_STATE_FAULT);
}

int main(void)
{
    // 實機那一次：要求 33 A、實際 51.4 A、故障 0x09 → 10 秒後以 33 A 續充，只送一次 START
    fresh(); charge_abort(330, 51.4f, 0x09);
    OK(r.cap_01a == 330 && r.count == 1);
    OK(run(TES_STATE_IDLE, 990) == 0 && slow_retry_wait_s(&r, i.tick_ms) == 1);
    OK(run(TES_STATE_IDLE, 20) == 1 && r.cap_01a == 330 && slow_retry_wait_s(&r, i.tick_ms) == 0);
    // 續充中正常結束 → 清掉，下一次充電不受限
    OK(slow_retry_session_open(&r, TES_STATE_IDLE)); run(TES_STATE_PRE_CHARGE, 50); OK(r.cap_01a == 330); i.req_01a = 330; i.current_a = 33; run(TES_STATE_CHARGING, 500); OK(r.cap_01a == 330);
    i.stop_reason = STOP_REASON_NORMAL; run(TES_STATE_ENDING, 100); run(TES_STATE_FINALIZE, 1); OK(run(TES_STATE_IDLE, 3000) == 0 && r.cap_01a == 0 && r.count == 0);
    // START 沒被接受（狀態機留在待機）→ 放棄，上限不留到下一次
    fresh(); charge_abort(330, 51, 0x09); OK(slow_retry_session_open(&r, TES_STATE_IDLE) && run(TES_STATE_IDLE, 1100) == 1);
    OK(run(TES_STATE_IDLE, 1) == 0 && !r.cap_01a && !slow_retry_session_open(&r, TES_STATE_IDLE) && run(TES_STATE_IDLE, 3000) == 0);
    // 握手失敗 → 不再試
    fresh(); charge_abort(330, 51, 0x09); OK(run(TES_STATE_IDLE, 1100) == 1); run(TES_STATE_PARAM_EXCHANGE, 1500);
    i.fault_source = FAULT_SRC_VEHICLE_TIMEOUT; run(TES_STATE_FAULT, 500); OK(run(TES_STATE_IDLE, 5000) == 0 && r.cap_01a == 0);
    // 不該續充的：電流有跟上、其他故障、低於 3 A、一般電源、使用者停止、正常結束、急停
    fresh(); charge_abort(330, 34, 0x09);   OK(run(TES_STATE_IDLE, 3000) == 0 && !r.cap_01a);
    for (int f = 0; f < 64; f++) if (f & ~0x09) { fresh(); charge_abort(330, 51, (uint8_t)f); OK(run(TES_STATE_IDLE, 3000) == 0 && !r.cap_01a); }
    fresh(); charge_abort(29, 20, 0x09);    OK(run(TES_STATE_IDLE, 3000) == 0);
    fresh(); i.slow_supply = false; charge_abort(330, 51, 0x09); OK(run(TES_STATE_IDLE, 3000) == 0);
    for (int why = 0; why <= 7; why++) if (why != STOP_REASON_BMS) {
        fresh(); i.req_01a = 330; i.current_a = 51; run(TES_STATE_CHARGING, 100); i.stop_reason = (uint8_t)why;
        run(TES_STATE_ENDING, 100); OK(run(TES_STATE_IDLE, 3000) == 0);
    }
    fresh(); i.req_01a = 330; i.current_a = 51; run(TES_STATE_CHARGING, 100); run(TES_STATE_EMERGENCY, 100); OK(run(TES_STATE_IDLE, 3000) == 0);
    // 車子先送故障、許可還在：狀態機走 FAULT，一樣續充；別的故障來源不行
    fresh(); i.req_01a = 330; i.current_a = 51; run(TES_STATE_CHARGING, 100); i.fault_source = FAULT_SRC_BMS_FAULT; i.vehicle_fault = 8;
    run(TES_STATE_FAULT, 500); i.vehicle_fault = 0; OK(run(TES_STATE_IDLE, 1100) == 1);
    fresh(); i.req_01a = 330; i.current_a = 51; run(TES_STATE_CHARGING, 100); i.fault_source = FAULT_SRC_OVER_CURRENT;
    run(TES_STATE_FAULT, 500); OK(run(TES_STATE_IDLE, 3000) == 0);
    // 等待中按 STOP 取消；結束流程中按也算
    fresh(); charge_abort(330, 51, 0x09); run(TES_STATE_IDLE, 300); i.cancel = true; run(TES_STATE_IDLE, 1); i.cancel = false; OK(run(TES_STATE_IDLE, 3000) == 0 && !r.cap_01a);
    fresh(); i.req_01a = 330; i.current_a = 51; run(TES_STATE_CHARGING, 100); i.stop_reason = STOP_REASON_BMS; run(TES_STATE_ENDING, 10);
    i.cancel = true; run(TES_STATE_ENDING, 1); i.cancel = false; run(TES_STATE_ENDING, 10); OK(run(TES_STATE_IDLE, 3000) == 0);
    // 等待中按 START：馬上續充；電源沒就緒就等，一分鐘放棄
    fresh(); charge_abort(330, 51, 0x09); run(TES_STATE_IDLE, 100); i.user_start = true; OK(run(TES_STATE_IDLE, 1) == 1 && r.cap_01a == 330); i.user_start = false;
    fresh(); charge_abort(330, 51, 0x09); i.supply_ready = false; OK(run(TES_STATE_IDLE, 3000) == 0 && r.cap_01a); i.supply_ready = true; OK(run(TES_STATE_IDLE, 5) == 1);
    fresh(); charge_abort(330, 51, 0x09); i.supply_ready = false; OK(run(TES_STATE_IDLE, 6100) == 0 && !r.cap_01a); i.supply_ready = true; OK(run(TES_STATE_IDLE, 3000) == 0);
    fresh(); charge_abort(330, 51, 0x09); i.supply_ready = false; run(TES_STATE_IDLE, 100); run(TES_STATE_PARAM_EXCHANGE, 100); OK(r.cap_01a == 330);
    i.supply_ready = true; run(TES_STATE_FAULT, 100); OK(run(TES_STATE_IDLE, 3000) == 0);
    // 再被中止：上限要越來越低，最多 5 次；一樣的電流不再試
    fresh(); int c = 0;
    for (int q = 450; q >= 50; q -= 50) { charge_abort((uint16_t)q, q / 10.0f + 8, 0x09); if (!run(TES_STATE_IDLE, 1100)) break; c++; OK(r.cap_01a == q); }
    OK(c == 5);
    fresh(); charge_abort(330, 51, 0x09); OK(run(TES_STATE_IDLE, 1100) == 1);
    i.req_01a = 330; run(TES_STATE_CHARGING, 50); run(TES_STATE_ENDING, 100); OK(run(TES_STATE_IDLE, 3000) == 0);
    // 自己先停：一次降超過 15 A、維持 0.3 秒、實際電流還高、而且不是我們的上限造成的
#define STEP(from, to, lim, amps, ms) (fresh(), i.limit_01a = (lim), i.req_01a = (from), i.current_a = (amps), run(TES_STATE_CHARGING, 300), \
        i.req_01a = (to), run(TES_STATE_CHARGING, (ms) / 10), r.pause)
    OK(!STEP(543, 330, 580, 54, 290)); OK(STEP(543, 330, 580, 54, 320) && r.own);
    i.stop_reason = STOP_REASON_BMS; run(TES_STATE_ENDING, 1); OK(!r.pause && r.pending && r.own && r.cap_01a == 330);
    i.req_01a = 0; run(TES_STATE_ENDING, 400); run(TES_STATE_FINALIZE, 1); OK(run(TES_STATE_IDLE, 990) == 0 && run(TES_STATE_IDLE, 20) == 1);
    run(TES_STATE_PRE_CHARGE, 100); i.limit_01a = 330; i.req_01a = 330; i.current_a = 33; run(TES_STATE_CHARGING, 500); OK(!r.pause && !r.own && r.cap_01a == 330);
    OK(!STEP(543, 393, 580, 54, 3000)); OK(STEP(543, 392, 580, 54, 320));      // 剛好 15 A 不算，超過才算
    OK(!STEP(543, 330, 330, 54, 3000)); OK(!STEP(543, 330, 339, 54, 3000));    // 使用者把上限調低，車子跟著降
    OK(!STEP(543, 330, 580, 34, 3000)); OK(!STEP(543, 20, 580, 54, 3000)); OK(!STEP(543, 0, 580, 54, 3000));
    fresh(); i.limit_01a = 580; i.current_a = 54;                               // 慢慢降不算；單一幀錯值不算
    for (int q = 543; q > 300; q -= 5) { i.req_01a = (uint16_t)q; run(TES_STATE_CHARGING, 10); OK(!r.pause); }
    fresh(); i.limit_01a = 580; i.current_a = 54; i.req_01a = 543; run(TES_STATE_CHARGING, 300);
    i.req_01a = 330; run(TES_STATE_CHARGING, 10); i.req_01a = 543; run(TES_STATE_CHARGING, 300); OK(!r.pause);
    fresh(); i.limit_01a = 580; i.slow_supply = false; i.current_a = 54; i.req_01a = 543; run(TES_STATE_CHARGING, 300);   // 一般電源不受影響
    i.req_01a = 330; run(TES_STATE_CHARGING, 300); OK(!r.pause && !r.own);
    // 畫面的 SOC：等續充、重新握手都沿用停充前的值，取消或充完才歸零
#define SOC(now) slow_retry_show_soc(&r, (now), 80)
    fresh(); OK(SOC(0) == 0); charge_abort(330, 51, 0x09); OK(SOC(0) == 80);
    run(TES_STATE_IDLE, 300); OK(SOC(0) == 80 && SOC(81) == 81);
    OK(run(TES_STATE_IDLE, 1100) == 1 && SOC(0) == 80); run(TES_STATE_PARAM_EXCHANGE, 50); OK(SOC(0) == 80);
    run(TES_STATE_PRE_CHARGE, 50); i.current_a = 33; run(TES_STATE_CHARGING, 50); OK(SOC(0) == 80);
    i.stop_reason = STOP_REASON_USER; run(TES_STATE_ENDING, 10); run(TES_STATE_IDLE, 1); OK(SOC(0) == 0);
    fresh(); charge_abort(330, 51, 0x09); run(TES_STATE_IDLE, 100); i.cancel = true; run(TES_STATE_IDLE, 1); i.cancel = false; OK(SOC(0) == 0);
    fresh(); charge_abort(330, 51, 0x09); run(TES_STATE_EMERGENCY, 1); OK(SOC(0) == 0);
    with_sm(false); with_sm(true);
    printf("slow_retry: %d checks passed\n", n);
    return 0;
}
