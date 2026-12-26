// 主機測試：gcc -std=c11 -Wall -Wextra -Werror -Icomponents/tes_sm/include -Icomponents/tes_protocol/include components/tes_sm/tes_sm.c components/tes_protocol/tes_codec.c test/test_slow_psu.c -o t && ./t
// 反應慢的可命令電源（藍牙控制板，2026-12-26）：psu_not_ready、psu_slow_link，以及其他電源的行為不變
#include "tes_protocol/tes_sm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int n;
#define OK(x) do { n++; if (!(x)) { printf("FAIL line %d: %s (state %d fault %d t %d)\n", __LINE__, #x, sm.state, sm.fault_source, tick); exit(1); } } while (0)

static tes_sm_t sm; static tes_sm_inputs_t in; static tes_sm_outputs_t out; static int tick;

static void step(int k)
{
    while (k-- > 0) {
        tick++;
        in.tick_ms = 1000u + (uint32_t)tick * 10u; in.cp_sample_seq = (uint32_t)tick / 10u;
        tes_sm_tick(&sm, &in, &out);
        in.start_requested = in.stop_requested = false;
    }
}

static void setup(bool slow)
{
    tes_sm_config_t cfg = {0};
    memset(&in, 0, sizeof in); tick = 0;
    tes_sm_init(&sm, &cfg);
    in.max_voltage_01v = 1010; in.max_current_01a = 100; in.target_soc = 100; in.cp_voltage = 9.0f; in.measured_voltage = 90;
    in.vehicle_status.charge_voltage_limit = 1008;
    in.vehicle_status.status_flags = V500_ST_CONTACTOR_OPEN;
    in.psu_connected = in.psu_commandable = in.current_measured = true;
    in.psu_voltage = 90; in.psu_slow_link = slow;
    step(30); in.start_requested = true; step(5);
    in.vehicle_status.status_flags |= V500_ST_CHARGE_PERMIT;
}

static void current(float a) { in.measured_current = in.psu_current = a; }

static void charging(bool slow)
{
    setup(slow); step(20);
    in.vehicle_status.status_flags &= (uint8_t)~V500_ST_CONTACTOR_OPEN; step(60);
    OK(sm.state == TES_STATE_CHARGING && out.relay_on);
    in.vehicle_status.charge_current_cmd = 80; current(8.0f); step(200);
    OK(sm.state == TES_STATE_CHARGING);
}

int main(void)
{
    // 電源沒就緒：不鎖槍、不閉合，10 秒後故障並標明原因
    setup(true); in.psu_not_ready = true; step(900);
    OK(sm.state == TES_STATE_PRE_CHARGE && !out.relay_on && !out.coupler_lock);
    step(200); OK(sm.state == TES_STATE_FAULT && sm.fault_source == FAULT_SRC_PSU_LOST && sm.fault_ctx_b == 0x4000 && !out.relay_on);

    // 握手時先設的電流：最多 5 A，也不超過使用者的上限
    for (int lim = 20; lim <= 150; lim += 10) {
        setup(true); in.stop_requested = true; step(5); OK(sm.state != TES_STATE_CHARGING);
        tes_sm_config_t cfg = {0}; tes_sm_init(&sm, &cfg);
        in.vehicle_status.status_flags = V500_ST_CONTACTOR_OPEN; in.max_current_01a = (uint16_t)lim; step(30);
        in.start_requested = true; step(1);
        OK(out.set_psu_current && out.psu_current_target == (lim < 50 ? (float)lim / 10.0f : 5.0f));
    }

    // 中途才就緒：照常開始
    setup(true); in.psu_not_ready = true; step(300); in.psu_not_ready = false; step(20);
    in.vehicle_status.status_flags &= (uint8_t)~V500_ST_CONTACTOR_OPEN; step(60);
    OK(sm.state == TES_STATE_CHARGING && out.relay_on);

    // 車端接觸器閉合之後才變成沒就緒：主繼電器不閉合，恢復後才閉合；等不到就故障
    setup(true); step(20); in.psu_not_ready = true;
    in.vehicle_status.status_flags &= (uint8_t)~V500_ST_CONTACTOR_OPEN; step(500);
    OK(sm.state == TES_STATE_PRE_CHARGE && !out.relay_on);
    in.psu_not_ready = false; step(5); OK(out.relay_on);
    setup(true); step(20); in.psu_not_ready = true;
    in.vehicle_status.status_flags &= (uint8_t)~V500_ST_CONTACTOR_OPEN; step(1100);
    OK(sm.state == TES_STATE_FAULT && sm.fault_ctx_b == 0x4000 && !out.relay_on);

    // 等就緒時按 STOP 要能停
    setup(true); in.psu_not_ready = true; step(100); in.stop_requested = true; step(2); OK(sm.state == TES_STATE_ENDING && !out.relay_on);

    // 開充時藍牙讀值還是空載電壓（高於車輛上限 100.8）、自己的 ADC 已經是電池電壓：不能誤停
    setup(true); step(20); in.psu_voltage = 101.0f; in.measured_voltage = 98.5f;
    in.vehicle_status.status_flags &= (uint8_t)~V500_ST_CONTACTOR_OPEN; step(400);
    OK(sm.state == TES_STATE_CHARGING && out.relay_on);
    in.psu_voltage = 98.5f; in.measured_voltage = 100.9f; step(2);          // 真的超過：看 ADC，馬上停
    OK(sm.state == TES_STATE_ENDING && sm.last_stop_reason == STOP_REASON_VOLTAGE);

    // 停止：讀值還是 8 A 時多等，降到 1.0 A（控制板停機時的最低電流）就斷
    charging(true); in.stop_requested = true; step(200);
    OK(sm.state == TES_STATE_ENDING && out.relay_on && out.set_psu_current && out.psu_current_target == 0.0f);
    current(1.02f); step(2); OK(!out.relay_on);
    current(8.0f); step(2); OK(!out.relay_on);                              // 斷了就不再閉合
    // 讀值一直不降：最多 4 秒
    charging(true); in.stop_requested = true; step(390); OK(out.relay_on); step(20); OK(!out.relay_on);
    // 車端接觸器先斷：馬上斷
    charging(true); in.stop_requested = true; step(50); OK(out.relay_on);
    in.vehicle_status.status_flags |= V500_ST_CONTACTOR_OPEN; step(1); OK(!out.relay_on);

    // 藍牙斷線：下一拍就開主繼電器
    charging(true); in.psu_connected = in.psu_commandable = in.current_measured = false; in.psu_voltage = 0; step(1);
    OK(sm.state == TES_STATE_FAULT && sm.fault_source == FAULT_SRC_PSU_LOST && sm.fault_ctx_b == 0 && !out.relay_on);

    // 車子降請求、電源沒跟：6 秒後停；來得及跟上就不停
    charging(true); in.vehicle_status.charge_current_cmd = 30; step(550); OK(sm.state == TES_STATE_CHARGING);
    current(3.0f); step(1000); OK(sm.state == TES_STATE_CHARGING);
    in.vehicle_status.charge_current_cmd = 0; current(1.0f); step(1000); OK(sm.state == TES_STATE_CHARGING);
    current(8.0f); step(620); OK(sm.state == TES_STATE_FAULT && sm.fault_source == FAULT_SRC_OVER_CURRENT);
    // 大幅降電流、電源慢慢跟（每秒一筆、降 0.9 A）：不停
    charging(true); in.vehicle_status.charge_current_cmd = 150; in.max_current_01a = 150; current(15.0f); step(100);
    in.vehicle_status.charge_current_cmd = 20; step(250);
    for (float a = 15.0f; a > 2.0f; a -= 0.9f) { current(a); step(100); OK(sm.state == TES_STATE_CHARGING); }
    current(2.0f); step(1000); OK(sm.state == TES_STATE_CHARGING);
    // 降到一半停住：停住後很快就停
    charging(true); in.vehicle_status.charge_current_cmd = 20; step(200);
    current(7.0f); step(100); current(6.0f); step(100); current(5.0f); step(220); OK(sm.state == TES_STATE_CHARGING);
    step(60); OK(sm.state == TES_STATE_FAULT && sm.fault_source == FAULT_SRC_OVER_CURRENT);
    // 降得太慢：最久 20 秒
    in.max_current_01a = 150; charging(true); in.max_current_01a = 150; in.vehicle_status.charge_current_cmd = 150; current(15.0f); step(100);
    in.vehicle_status.charge_current_cmd = 20;
    { int k = 0; float a = 15.0f; while (sm.state == TES_STATE_CHARGING && k < 30) { current(a); step(100); a -= 0.4f; k++; }
      OK(sm.state == TES_STATE_FAULT && sm.fault_source == FAULT_SRC_OVER_CURRENT && k >= 20 && k <= 21); }
    // 超過使用者的最大電流也一樣
    charging(true); in.vehicle_status.charge_current_cmd = 300; current(13.0f); step(620); OK(sm.state == TES_STATE_FAULT && sm.fault_source == FAULT_SRC_OVER_CURRENT);

    // 原有的可命令電源（有線／ESP-NOW）：0.5 秒就斷、不做過電流判斷、門檻仍是 1.0 A
    charging(false); in.stop_requested = true; step(45); OK(out.relay_on); step(10); OK(!out.relay_on);
    // 控制板最低 2 A：降到 2 A 就斷開，不用等滿 4 秒；還在 3 A 就繼續等
    charging(true); in.stop_requested = true; current(3.0f); step(20); OK(out.relay_on); current(2.0f); step(20); OK(!out.relay_on);
    charging(false); in.stop_requested = true; current(1.2f); step(20); OK(out.relay_on);
    charging(false); in.vehicle_status.charge_current_cmd = 30; step(1000); OK(sm.state == TES_STATE_CHARGING);

    // 只看不控制（旋鈕電源＋藍牙讀值）：電流用實測，讀值斷了照舊充，過電流 1 秒就停
    setup(false); in.psu_connected = in.psu_commandable = false; step(20);
    in.vehicle_status.status_flags &= (uint8_t)~V500_ST_CONTACTOR_OPEN; step(60);
    in.vehicle_status.charge_current_cmd = 80; current(7.0f); step(300);
    OK(sm.state == TES_STATE_CHARGING && tes_sm_get_snapshot(&sm).output_current == 7.0f);
    in.current_measured = false; current(0); step(2000); OK(sm.state == TES_STATE_CHARGING && tes_sm_get_snapshot(&sm).output_current == 10.0f);
    in.current_measured = true; current(12.0f); step(120); OK(sm.state == TES_STATE_FAULT && sm.fault_source == FAULT_SRC_OVER_CURRENT);

    printf("slow psu: %d checks passed\n", n);
    return 0;
}
