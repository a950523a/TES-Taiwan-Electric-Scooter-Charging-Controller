// 主機測試：gcc -std=c11 -Wall -Wextra -Icomponents/tes_sm/include -Icomponents/tes_protocol/include components/tes_sm/tes_sm.c components/tes_protocol/tes_codec.c test/test_rated_power.c -o t && ./t
// 0x509 額定功率要跟著電壓、電流設定更新（2026-12-25 之前只在開機算一次：開機 5 A、改 10 A 仍送 600 W）
#include "tes_protocol/tes_sm.h"
#include <stdio.h>
#include <string.h>

int main(void)
{
    static const struct { uint16_t v, i; int w; } T[] = {   // 0.1 V、0.1 A
        {1200, 50, 600}, {1200, 100, 1200}, {1200, 55, 650},  // 660 W → 往下取 50 W
        {1008, 150, 1500}, {1200, 1100, 12700}, {0, 100, 0} }; // 13.2 kW：表 16 上限 12700 W，不能溢位
    static tes_sm_t sm; tes_sm_inputs_t in = {0}; tes_sm_outputs_t out;
    tes_sm_config_t cfg = { .max_voltage_01v = 1200, .max_current_01a = 1100 };
    int bad = 0;
    tes_sm_init(&sm, &cfg);
    if (sm.params_509.rated_power_50w * 50 != 12700) { bad++; printf("init: %d W\n", sm.params_509.rated_power_50w * 50); }
    for (unsigned k = 0; k < sizeof T / sizeof T[0]; k++) {
        in.tick_ms += 10; in.max_voltage_01v = T[k].v; in.max_current_01a = T[k].i;
        tes_sm_tick(&sm, &in, &out);
        int w = sm.params_509.rated_power_50w * 50;
        if (w != T[k].w) { bad++; printf("%u.%u V x %u.%u A: %d W, want %d\n", T[k].v/10, T[k].v%10, T[k].i/10, T[k].i%10, w, T[k].w); }
    }
    printf("rated power: %d bad\n", bad);
    return bad != 0;
}
