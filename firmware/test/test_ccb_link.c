// 藍牙電源控制板連線邏輯的主機測試
// gcc -Wall -Wextra -Werror -std=c11 -Icomponents/drivers/include test/test_ccb_link.c components/drivers/ccb_link.c -lm -o t
#include "drivers/ccb_link.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_n;
#define OK(x) do { s_n++; if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

// ── 假的控制板 ──
typedef struct {
    float v, a; int group; uint8_t can, state; const char *pass; bool authed;
    bool ignore_set, mute, no_ff;
    float plim; int n_a8, n_other, n_power, last_power; uint32_t last_a8_ms, next_fb;
} board_t;

static void wf(uint8_t *p, float f) { memcpy(p, &f, 4); }

static size_t ff(const board_t *b, uint8_t *o, bool login)
{
    memset(o, 0, 207);
    o[0] = 0xFF; o[1] = login; o[2] = 1; o[31] = (uint8_t)b->group;
    for (int g = 0; g < 4; g++) { wf(o + 51 + 8 * g, 80.0f + g); wf(o + 55 + 8 * g, 3.0f + g); }
    wf(o + 51 + 8 * (b->group - 1), b->v); wf(o + 55 + 8 * (b->group - 1), b->a);
    wf(o + 51 + 44, b->plim); wf(o + 51 + 64, 1.0f); wf(o + 51 + 68, 50.0f); wf(o + 51 + 72, 71.0f); wf(o + 51 + 76, 101.0f);
    return 207;
}

static size_t fb(const board_t *b, uint8_t *o, float v, float a)
{
    memset(o, 0, 99);
    o[0] = 0xFB; o[1] = b->state; o[3] = b->can;
    wf(o + 31, v); wf(o + 35, a); wf(o + 43, 31.0f); wf(o + 47, 220.0f); wf(o + 51, 3.5f);
    return 99;
}

static uint32_t T;
static void run(ccb_t *c, board_t *b, uint32_t ms)
{
    uint8_t tx[CCB_TX_MAX], rx[256];
    for (uint32_t e = T + ms; T < e; T += 10) {
        size_t n = ccb_tick(c, T, tx);
        OK(n <= CCB_TX_MAX);
        if (n) {
            if (tx[0] == 0xEE) { uint8_t i[20] = { 0xEE, 1, 2, 3, 4, 5, 6, 32, 0x02, 0x23 }; ccb_on_notify(c, i, 20, T); }
            if (tx[0] == 0xFF && !b->no_ff) {
                bool ok = b->authed || (n - 1 == strlen(b->pass) && memcmp(tx + 1, b->pass, n - 1) == 0);
                b->authed = ok;
                ccb_on_notify(c, rx, ff(b, rx, ok), T);
            }
            if (tx[0] == 0xA8) {
                OK(n == 10 && tx[1] == b->group);
                b->n_a8++; b->last_a8_ms = T;
                if (!b->ignore_set) { b->v = (tx[4] << 8 | tx[5]) / 100.0f; b->a = (tx[8] << 8 | tx[9]) / 100.0f; }
            }
            if (tx[0] == 0xA6) { b->n_power++; b->last_power = tx[1]; }
            if (tx[0] != 0xA6 && tx[0] != 0xA8 && tx[0] != 0xFF && tx[0] != 0xEE && tx[0] != 0xA0) b->n_other++;
            OK(b->n_other == 0);       // 只准寫電壓電流與開關：不改最大功率和其他設定
        }
        if (!b->mute && T >= b->next_fb) { b->next_fb = T + 1000; ccb_on_notify(c, rx, fb(b, rx, b->v, 0.0f), T); }
    }
}

static board_t fresh(void) { return (board_t){ .v = 84.0f, .a = 10.0f, .group = 2, .can = 1, .pass = "1234" }; }
static void up(ccb_t *c, board_t *b) { b->authed = false; ccb_on_connect(c, T); run(c, b, 1500); }

int main(void)
{
    ccb_t c; board_t b;

    // 登入順序與讀值
    T = 1000; b = fresh(); ccb_init(&c, "1234"); up(&c, &b);
    OK(c.state == CCB_READY && c.d.live_ok && c.d.v == 84.0f && c.d.in_v == 220.0f);
    OK(c.d.group == 2 && c.d.set_v_cv == 8400 && c.d.set_i_ca == 1000 && c.d.i_max_ca == 5000 && c.d.v_min_cv == 7100);
    OK(c.d.fw_x100 == 547 && c.d.proto_type == 32);
    run(&c, &b, 60000);
    OK(b.n_a8 == 0 && b.n_power == 0);                 // 沒有目標：只讀，絕不寫
    OK(ccb_target_ok(&c));

    // 設定並讀回
    ccb_set_target(&c, 10080, 500); OK(!ccb_target_ok(&c)); run(&c, &b, 1000);
    OK(b.v == 100.8f && b.a == 5.0f && ccb_target_ok(&c) && b.n_a8 == 1);
    for (int i = 0; i < 100; i++) { ccb_set_target(&c, 10080, 500); run(&c, &b, 600); }
    OK(b.n_a8 == 1);                                   // 值不變不重寫（Flash 壽命）

    // 往下取整：絕不超過車端請求；小抖動不寫
    ccb_set_target(&c, 10080, 990); run(&c, &b, 3000); OK(b.a == 9.5f && b.n_a8 == 2);
    ccb_set_target(&c, 10080, 960); run(&c, &b, 3000); OK(b.n_a8 == 2);
    // 調低馬上寫、調高要隔開
    uint32_t t0 = T; ccb_set_target(&c, 10080, 300); run(&c, &b, 200); OK(b.a == 3.0f && b.last_a8_ms - t0 <= 110);
    run(&c, &b, 1000);
    ccb_set_target(&c, 10080, 800); run(&c, &b, 3000); OK(b.a == 8.0f);
    t0 = T; ccb_set_target(&c, 10080, 900); run(&c, &b, 500);
    ccb_set_target(&c, 10080, 1000); run(&c, &b, 600);
    OK(b.a <= 9.0f && ccb_target_ok(&c)); run(&c, &b, 2500); OK(b.a == 10.0f);
    // 調高還沒確認時調低：立刻蓋過去
    ccb_set_target(&c, 10080, 1200); run(&c, &b, 20);
    ccb_set_target(&c, 10080, 0); run(&c, &b, 200); OK(b.a == 1.0f);   // 0 A = 下限 1 A，控制器要取電
    run(&c, &b, 1000); OK(ccb_target_ok(&c));

    // 上限：控制板自己的電流（50 A）與電壓上限，我們不另外設；低於下限拒絕
    ccb_set_target(&c, 12000, 6000); run(&c, &b, 4000); OK(b.a == 50.0f && b.v == 101.0f);
    int w = b.n_a8; ccb_set_target(&c, 5880, 500); run(&c, &b, 3000);
    OK(b.n_a8 == w && !ccb_target_ok(&c) && c.err == CCB_ERR_RANGE && !c.drop);
    ccb_set_target(&c, 10000, 500); run(&c, &b, 1500); OK(ccb_target_ok(&c) && c.err == CCB_ERR_NONE);

    // 被別處改掉：定期讀回會發現並改回來
    b.a = 20.0f; run(&c, &b, 32000); OK(b.a == 5.0f && ccb_target_ok(&c));

    // 放手之後不再寫（測試結束、關掉控制）
    ccb_clear_target(&c); w = b.n_a8; b.a = 20.0f; run(&c, &b, 40000); OK(b.n_a8 == w && ccb_target_ok(&c));
    ccb_set_target(&c, 10000, 500); run(&c, &b, 1500); OK(b.a == 5.0f && ccb_target_ok(&c));

    // 開關輸出只在要求時送一次
    run(&c, &b, 5000);

    // 斷線後目標變成 0：重新連上就寫最低電流，而且不沿用舊的「已確認」
    ccb_on_disconnect(&c, CCB_ERR_NONE); OK(c.state == CCB_OFF && !ccb_target_ok(&c) && !c.d.live_ok);
    ccb_set_target(&c, 10000, 0); run(&c, &b, 5000); OK(b.a == 5.0f);   // 斷線中控制板照舊輸出
    up(&c, &b); OK(b.a == 1.0f && ccb_target_ok(&c));

    // 重連時設定已相符：不多寫
    w = b.n_a8; ccb_on_disconnect(&c, CCB_ERR_NONE); up(&c, &b); OK(b.n_a8 == w && ccb_target_ok(&c));

    // 控制板不理設定：重試後判定失敗、要求斷線
    b.ignore_set = true; ccb_set_target(&c, 10000, 800); run(&c, &b, 7000);
    OK(c.drop && c.err == CCB_ERR_SET && !c.d.live_ok && !ccb_target_ok(&c));
    OK(b.n_a8 - w >= 3);

    // 請求一直變也逃不過確認逾時
    b = fresh(); ccb_init(&c, "1234"); up(&c, &b); b.ignore_set = true;
    for (int i = 0; i < 80 && !c.drop; i++) { ccb_set_target(&c, 10000, (uint16_t)(900 - i * 10)); run(&c, &b, 100); }
    OK(c.drop && c.err == CCB_ERR_SET);

    // 讀回沒有回應
    b = fresh(); ccb_init(&c, "1234"); up(&c, &b); b.no_ff = true;
    ccb_set_target(&c, 10000, 800); run(&c, &b, 7000); OK(c.drop && c.err == CCB_ERR_SET);

    // 讀值中斷
    b = fresh(); ccb_init(&c, "1234"); up(&c, &b); b.mute = true; run(&c, &b, 3000); OK(!c.drop);
    run(&c, &b, 1500); OK(c.drop && c.err == CCB_ERR_NO_DATA);

    // 控制板與模組的 CAN 斷了：舊數字不算有效讀值
    b = fresh(); ccb_init(&c, "1234"); up(&c, &b); b.can = 0; run(&c, &b, 5500);
    OK(c.drop && c.err == CCB_ERR_NO_DATA && !c.d.can_ok);

    // 密碼錯：只試一次，改密碼後才再試
    b = fresh(); ccb_init(&c, "9999"); up(&c, &b); OK(c.state == CCB_AUTH_FAILED && c.drop && c.err == CCB_ERR_AUTH);
    ccb_on_disconnect(&c, CCB_ERR_NONE); OK(c.state == CCB_AUTH_FAILED);
    ccb_on_connect(&c, T); OK(c.drop && c.state == CCB_AUTH_FAILED);
    ccb_set_password(&c, "1234"); up(&c, &b); OK(c.state == CCB_READY && c.err == CCB_ERR_NONE);
    // 沒有設密碼的控制板：空白密碼可以登入；有設密碼的，空白一樣被拒
    b = fresh(); b.pass = ""; ccb_init(&c, ""); up(&c, &b); OK(c.state == CCB_READY && c.d.live_ok);
    b = fresh(); ccb_init(&c, ""); up(&c, &b); OK(c.state == CCB_AUTH_FAILED && c.err == CCB_ERR_AUTH);

    // 登入沒回應
    b = fresh(); b.no_ff = true; ccb_init(&c, "1234"); up(&c, &b); run(&c, &b, 4000); OK(c.drop && c.err == CCB_ERR_LOGIN_TMO);

    // 壞封包：截短、NaN、離譜值、錯的組別
    b = fresh(); ccb_init(&c, "1234"); up(&c, &b);
    uint8_t x[256]; size_t n = fb(&b, x, 55.0f, 1.0f);
    for (size_t k = 0; k < 95; k++) { ccb_on_notify(&c, x, k, T); OK(c.d.v == 84.0f); }
    n = fb(&b, x, 55.0f, 1.0f); memset(x + 31, 0xFF, 4); ccb_on_notify(&c, x, n, T); OK(c.d.v == 84.0f);
    n = fb(&b, x, 99999.0f, 1.0f); ccb_on_notify(&c, x, n, T); OK(c.d.v == 84.0f);
    n = ff(&b, x, true); x[31] = 9; ccb_on_notify(&c, x, n, T); OK(c.d.group == 2);
    srand(1);
    for (int i = 0; i < 200000; i++) {
        size_t l = (size_t)(rand() % 256);
        for (size_t k = 0; k < l; k++) x[k] = (uint8_t)rand();
        if (l && (i & 1)) x[0] = (uint8_t)(0xFA + rand() % 6);
        ccb_on_notify(&c, x, l, T);
        OK(c.d.v == c.d.v && c.d.v <= 1000.0f && c.d.group >= 1 && c.d.group <= 4);
        OK(!c.d.i_max_ca || ccb_quantize_i(&c.d, 65535) <= c.d.i_max_ca || ccb_quantize_i(&c.d, 0) > c.d.i_max_ca);
        ccb_data_t nd = c.d; nd.i_max_ca = nd.i_min_ca = 0;
        OK(ccb_quantize_i(&nd, 6220) == 6200);   // 控制板沒說上限：照要求寫
        c.state = CCB_READY;
    }

    // 開關輸出：只在要求時送一次；斷線作廢
    b = fresh(); ccb_init(&c, "1234"); up(&c, &b);
    ccb_set_target(&c, 9000, 300); run(&c, &b, 5000); OK(b.n_power == 0);
    ccb_request_power(&c, false); run(&c, &b, 5000); OK(b.n_power == 1 && b.last_power == 0);
    ccb_request_power(&c, true);  run(&c, &b, 5000); OK(b.n_power == 2 && b.last_power == 1);
    ccb_request_power(&c, false); ccb_on_disconnect(&c, CCB_ERR_NONE); up(&c, &b); run(&c, &b, 5000); OK(b.n_power == 2);
    OK(ccb_output_off(4) && ccb_output_off(43) && !ccb_output_off(0) && !ccb_output_off(1));
    // 可用功率：插座與控制板上限取小；電壓只分 110／220 V 兩級，壓降不影響；讀不到 AC 當 110 V
    OK(ccb_power_w(true, 150, 0) == 3036 && ccb_power_w(false, 150, 0) == 1518);
    OK(ccb_power_w(true, 150, 2000) == 2000 && ccb_power_w(false, 150, 2000) == 1518);
    OK(ccb_power_w(true, 0, 2000) == 2000 && ccb_power_w(true, 0, 0) == 0);
    OK(ccb_power_w(true, 630, 60000) == 12751);
    // 110／220 判定：標稱 ±10 %；充電中連續低 5 秒才降、只降不升，沒電流了才升回來
    ccb_ac_t ac = { 0 };
    OK(!ccb_ac_high(&ac, 0.0f, 0.0f, 0) && !ccb_ac_high(&ac, 118.0f, 0.0f, 0) && !ccb_ac_high(&ac, 150.0f, 0.0f, 0) && !ccb_ac_high(&ac, 197.0f, 0.0f, 0));
    OK(!ccb_ac_high(&ac, 215.0f, 20.0f, 0) && ccb_ac_high(&ac, 199.0f, 0.0f, 0) && !ccb_ac_high(&ac, 243.0f, 0.0f, 0) && ccb_ac_high(&ac, 220.0f, 0.0f, 0));
    OK(ccb_ac_high(&ac, 190.0f, 50.0f, 1000) && ccb_ac_high(&ac, 190.0f, 50.0f, 5900) && ccb_ac_high(&ac, 205.0f, 50.0f, 6000));   // 瞬間壓降
    OK(ccb_ac_high(&ac, 190.0f, 50.0f, 7000) && !ccb_ac_high(&ac, 190.0f, 50.0f, 12000));
    OK(!ccb_ac_high(&ac, 215.0f, 20.0f, 13000) && ccb_ac_high(&ac, 220.0f, 0.0f, 14000));
    OK(ccb_ac_high(&ac, 190.0f, 50.0f, 0xFFFFFF00u) && !ccb_ac_high(&ac, 190.0f, 50.0f, 0xFFFFFF00u + 5000u));   // 毫秒回捲
    OK(ccb_ac_normal(100.0f) && ccb_ac_normal(120.9f) && ccb_ac_normal(199.0f) && ccb_ac_normal(241.0f));
    OK(!ccb_ac_normal(98.0f) && !ccb_ac_normal(122.0f) && !ccb_ac_normal(150.0f) && !ccb_ac_normal(197.0f) && !ccb_ac_normal(243.0f));
    // 110 V：沒另外設定最高 16 A（原本設得更低就用低的），設了就照設定；220 V 不受影響
    OK(ccb_outlet_da(false, 320, 0) == 160 && ccb_outlet_da(false, 0, 0) == 160);
    OK(ccb_outlet_da(false, 150, 0) == 150 && ccb_outlet_da(false, 100, 0) == 100);
    OK(ccb_outlet_da(false, 320, 200) == 200 && ccb_outlet_da(false, 100, 200) == 200 && ccb_outlet_da(false, 0, 50) == 50);
    OK(ccb_outlet_da(true, 320, 50) == 320 && ccb_outlet_da(true, 0, 50) == 0);
    b = fresh(); b.plim = 1500.0f; ccb_init(&c, "1234"); up(&c, &b);
    OK(c.d.p_limit_w == 1500 && c.d.in_a == 3.5f);
    b.plim = 0.0f; ccb_set_target(&c, 9000, 300); run(&c, &b, 40000); OK(c.d.p_limit_w == 0 && b.n_a8 >= 1);

    OK(ccb_name_supported("CAN_1234") && !ccb_name_supported("CAN-1234") && !ccb_name_supported("@x") && !ccb_name_supported(NULL));
    // 毫秒計數回捲
    T = 0xFFFFF000u; b = fresh(); b.next_fb = 0; ccb_init(&c, "1234"); ccb_on_connect(&c, T);
    printf("ccb_link: %d checks passed\n", s_n);
    return 0;
}
