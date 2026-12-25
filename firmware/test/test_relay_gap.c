// 主機測試：gcc -std=c11 -Wall -Wextra -Icomponents/tes_sm/include -Icomponents/tes_protocol/include components/tes_sm/tes_sm.c components/tes_protocol/tes_codec.c test/test_relay_gap.c -o t && ./t
// 主繼電器從第一次閉合到結束充電，中間不能斷開（2026-12-25 之前 PRE_CHARGE → CHARGING 那一拍會斷 10 ms）
#include "tes_protocol/tes_sm.h"
#include <stdio.h>
#include <string.h>

int main(void)
{
    static tes_sm_t sm; tes_sm_inputs_t in = {0}; tes_sm_outputs_t out; tes_sm_config_t cfg = {0};
    tes_sm_init(&sm, &cfg);
    in.max_voltage_01v = 1200; in.max_current_01a = 100; in.target_soc = 95; in.cp_voltage = 9.0f; in.measured_voltage = 100;
    in.vehicle_status.charge_voltage_limit = 1008;
    in.vehicle_status.status_flags = V500_ST_CONTACTOR_OPEN;
    int closed_at = -1, opened = 0, charging = 0;
    for (int t = 0; t < 600; t++) {                          // 6 秒，每拍 10 ms
        in.tick_ms = 1000u + (uint32_t)t * 10u; in.cp_sample_seq = (uint32_t)t / 10u;
        in.start_requested = t == 20;
        if (t == 60) in.vehicle_status.status_flags |= V500_ST_CHARGE_PERMIT;
        if (t == 120) in.vehicle_status.status_flags &= (uint8_t)~V500_ST_CONTACTOR_OPEN;
        in.vehicle_status.charge_current_cmd = t > 200 ? 100 : 0;
        memset(&out, 0, sizeof out);
        tes_sm_tick(&sm, &in, &out);
        if (out.relay_on && closed_at < 0) closed_at = t;
        if (closed_at >= 0 && !out.relay_on) opened++;
        if (sm.state == TES_STATE_CHARGING) charging++;
    }
    printf("closed at tick %d, open ticks after closing %d, charging ticks %d, fault %d\n", closed_at, opened, charging, sm.fault_source);
    return !(closed_at > 120 && opened == 0 && charging > 300);
}
