// 主機測試：gcc -std=c11 -Wall -Wextra -Icomponents/services/include components/services/battery_log.c components/services/vehicle_ext.c test/test_battery_log.c -lm -o t && ./t
// 給一個檔名就改成重播實車紀錄（每行：秒 充電中 soc V A 0x623 0x624 0x625，後三個是 16 位 hex），紀錄不進 git
#include "services/battery_log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int pass, fail;
#define CK(c) do { if (c) pass++; else { fail++; printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)

static void f625(vehicle_ext_t *t, uint32_t ms, int pack_01v, int hi, int lo, int temp)
{
    uint8_t d[8] = { 0, (uint8_t)pack_01v, (uint8_t)(pack_01v >> 8), 2, (uint8_t)(hi % 100), (uint8_t)(lo % 100), (uint8_t)temp, (uint8_t)temp };
    vehicle_ext_feed(t, 0x625, d, 8, ms);
}

// 模擬一次充電：cap Ah、單體內阻 r mΩ、從 soc0 充到 soc1、電流 amp
static bool charge(batt_rec_t *r, double cap, double rm, int soc0, int soc1, double amp, int pack_off, bool measured, const char *id, double soc_frac)
{
    static vehicle_ext_t t; batt_acc_t a;
    vehicle_ext_clear(&t); batt_acc_start(&a);
    uint8_t x[16] = {0}; memcpy(x, id, strlen(id));
    vehicle_ext_feed(&t, 0x623, x, 8, 0); vehicle_ext_feed(&t, 0x624, x + 8, 8, 0);
    double s = soc0 + soc_frac, ah = 0;
    for (uint32_t k = 0; k < 40000 && (int)s < soc1; k++) {
        bool on = k >= 3;
        double i = on ? amp : 0, mean = 3500 + s * 4 + i * rm;
        double dv = 4 + s / 20;
        int lo = (int)(mean - dv / 2 + .5), hi = (int)(mean + dv / 2 + .5), pack = (int)(mean * 24 / 100) + pack_off;
        f625(&t, k * 1000, pack, hi, lo, 30 + (int)s / 20);
        batt_acc_tick(&a, &t, k * 1000, on, on ? (uint8_t)s : 0, on ? (float)(pack - pack_off) / 10 + .1f * (float)i : 0, (float)i, (float)ah, measured);
        if (on) { ah += amp / 3600; s += amp / 3600 / cap * 100; }
    }
    return batt_acc_finish(&a, r);
}

static int replay(const char *path)
{
    FILE *fp = fopen(path, "r"); if (!fp) return 2;
    static vehicle_ext_t t; batt_acc_t a; vehicle_ext_clear(&t); batt_acc_start(&a);
    double ts, v, i, ah = 0, prev = -1; int ch, soc; char h[3][17];
    while (fscanf(fp, "%lf %d %d %lf %lf %16s %16s %16s", &ts, &ch, &soc, &v, &i, h[0], h[1], h[2]) == 8) {
        if (prev >= 0 && ch) ah += i * (ts - prev) / 3600;
        prev = ts;
        for (int k = 0; k < 3; k++) {
            uint8_t d[8]; for (int b = 0; b < 8; b++) { unsigned u; sscanf(h[k] + b * 2, "%2x", &u); d[b] = (uint8_t)u; }
            vehicle_ext_feed(&t, 0x623u + (unsigned)k, d, 8, (uint32_t)(ts * 1000));
        }
        batt_acc_tick(&a, &t, (uint32_t)(ts * 1000), ch, (uint8_t)soc, (float)v, (float)i, (float)ah, false);
    }
    batt_rec_t r; bool ok = batt_acc_finish(&a, &r);
    printf("ok %d  SOC %u->%u  %.2f Ah  cap %.1f Ah  Rcell %.2f mOhm  dV max %u mV @%u%%  %d C  flags %u\n", ok, r.soc0, r.soc1,
           r.ah_100 / 100., r.cap_10 / 10., r.rcell_100 / 100., r.dv_max, r.dv_soc, r.temp_max, r.flags);
    return !ok;
}

int main(int argc, char **argv)
{
    if (argc > 1) return replay(argv[1]);
    batt_rec_t r;
    const char *ID = "TESTCELL0012345";
    CK(charge(&r, 30, 1.6, 20, 95, 10, 0, false, ID, .7));
    CK(abs(r.cap_10 - 300) <= 2);
    CK(abs(r.rcell_100 - 160) <= 15);
    CK(r.soc0 == 20 && r.soc1 == 94 && r.flags == 0 && r.temp_max == 34);
    CK(r.dv_max >= 8 && r.dv_max <= 10 && r.dv_soc >= 60);
    CK(charge(&r, 24, 3.2, 50, 90, 15, -12, true, ID, .1));       // 線路壓降 1.2 V 不影響
    CK(abs(r.cap_10 - 240) <= 2 && abs(r.rcell_100 - 320) <= 15 && r.flags == BATT_F_MEASURED);
    CK(charge(&r, 30, 1.6, 50, 58, 10, 0, false, ID, .5) && r.cap_10 == 0 && r.rcell_100 > 0);   // 太短：不推算容量
    CK(!charge(&r, 30, 1.6, 20, 40, 10, -100, false, ID, 0));     // 0x625 對不上電壓：別家車，不記
    CK(!charge(&r, 30, 1.6, 20, 40, 10, 0, false, "AB\"<x>1234", 0));   // 編號有怪字元
    CK(!charge(&r, 30, 1.6, 20, 40, 10, 0, false, "", 0));

    static batt_book_t b; memset(&b, 0, sizeof b);
    batt_rec_t q = {0}; char id[BATT_ID_LEN];
    CK(batt_book_valid(&b));
    for (int k = 0; k < 4; k++) { snprintf(id, sizeof id, "PACK-%03d", k); q.session_id = 100u + (unsigned)k; batt_book_add(&b, id, &q); }
    for (int k = 0; k < 60; k++) { q.session_id = 1000u + (unsigned)k; batt_book_add(&b, "PACK-000", &q); }
    CK(b.n_batt == 4 && b.n_rec == BATT_RECS && batt_book_valid(&b));       // 常充的不會擠掉別顆
    int seen = 0; for (int i = 0; i < b.n_rec; i++) if (b.rec[i].session_id >= 101 && b.rec[i].session_id <= 103) seen++;
    CK(seen == 3 && b.rec[b.n_rec - 1].session_id == 1059);
    b.batt[2].rated_10 = 360;
    for (int k = 10; k < 13; k++) { snprintf(id, sizeof id, "PACK-%03d", k); q.session_id = 2000u + (unsigned)k; batt_book_add(&b, id, &q); }
    CK(b.n_batt == BATT_MAX && batt_book_valid(&b));                        // 第 7 顆：丟最久沒充的 PACK-001
    CK(!strcmp(b.batt[0].id, "PACK-000") && !strcmp(b.batt[1].id, "PACK-002") && b.batt[1].rated_10 == 360);
    for (int i = 0; i < b.n_rec; i++) if (b.rec[i].session_id == 102) CK(b.rec[i].batt == 1);
    CK(b.rec[b.n_rec - 1].batt == 5);
    batt_book_t w; memset(&w, 0, sizeof w);
    batt_book_set_rated(&w, "PACK-NEW", 360);
    CK(w.n_batt == 1 && w.batt[0].rated_10 == 360 && batt_book_warn(&w, 0) == 0);
    for (int k = 0; k < 6; k++) { q.rcell_100 = k < 4 ? 150 : 240; q.dv_max = k < 4 ? 14 : 40; batt_book_add(&w, "PACK-NEW", &q);
        CK(batt_book_warn(&w, 0) == (k == 5 ? BATT_WARN_R | BATT_WARN_DV : 0)); }
    CK(batt_id_ok("PACK-NEW") && !batt_id_ok("AB") && !batt_id_ok("PACK<1>") && !batt_id_ok("12345678901234567"));
    b.rec[0].batt = 6; CK(!batt_book_valid(&b));
    printf("battery_log: %d passed, %d failed\n", pass, fail);
    return fail != 0;
}
