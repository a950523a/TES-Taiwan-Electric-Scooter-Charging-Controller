// 主機測試：gcc -std=c11 -Wall -Wextra -Werror -Icomponents/services/include components/services/esphome_api.c test/test_esphome_api.c -o t && ./t
#include "services/esphome_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int fails, n;
#define CK(c) do { n++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static uint8_t out[4096]; static size_t outn; static bool state, broken; static int cmds, last_cmd;
static bool snd(void *u, const uint8_t *d, size_t l) { (void)u; if (broken || outn + l > sizeof out) return false; memcpy(out + outn, d, l); outn += l; return true; }
static bool get(void *u) { (void)u; return state; }
static void cmd(void *u, bool on) { (void)u; cmds++; last_cmd = on; }
static const esphome_io_t io = { .send = snd, .get_state = get, .command = cmd };
static const esphome_info_t info = { "tes-a1b2c3", "車庫充電樁", "AA:BB:CC:DD:EE:FF", "v3.7.0" };
static int types(int *t) { int k = 0; for (size_t i = 0; i < outn;) { t[k++] = out[i + 2]; i += 3u + out[i + 1]; } return k; }   // 測試裡的訊息都 < 128
#define FEED(c, ...) esphome_conn_feed(c, &info, &io, (const uint8_t[]){__VA_ARGS__}, sizeof (const uint8_t[]){__VA_ARGS__})
static const uint8_t HELLO[] = { 0, 0, 1 };

static bool has(const uint8_t *h, size_t hn, const char *p, size_t pn)
{
    for (size_t i = 0; i + pn <= hn; i++) if (!memcmp(h + i, p, pn)) return true;
    return false;
}

int main(void)
{
    esphome_conn_t c; int t[32];
    esphome_conn_init(&c);
    CK(!FEED(&c, 0, 0, 9));                              // 沒打招呼就問資料
    esphome_conn_init(&c); CK(!FEED(&c, 'P', 'O', 'S', 'T', ' '));   // 瀏覽器
    esphome_conn_init(&c); CK(!FEED(&c, 1, 0, 0));       // 要求加密
    CK(cmds == 0 && outn == 0);

    // HA 的實際順序，逐 byte 送
    const uint8_t s[] = { 0,6,1, 0x0A,2,'H','A', 0x10,1,  0,0,3,  0,0,9,  0,0,11,  0,0,20,  0,0,7 };
    esphome_conn_init(&c); outn = 0; state = false;
    for (size_t i = 0; i < sizeof s; i++) CK(esphome_conn_feed(&c, &info, &io, s + i, 1));
    CK(types(t) == 7 && t[0] == 2 && t[1] == 4 && t[2] == 10 && t[3] == 17 && t[4] == 19 && t[5] == 26 && t[6] == 8);
    CK(has(out, outn, "\x12\x0Ates-a1b2c3", 12) && has(out, outn, "\x1A\x11" "AA:BB:CC:DD:EE:FF", 19));
    // 一次送完，結果要一樣
    static uint8_t first[4096]; size_t fn = outn; memcpy(first, out, outn);
    esphome_conn_init(&c); outn = 0;
    CK(esphome_conn_feed(&c, &info, &io, s, sizeof s) && outn == fn && !memcmp(first, out, fn));

    // 狀態：關不帶欄位 2（proto3），開帶
    outn = 0; esphome_conn_push_state(&c, &io, false);
    CK(outn == 8 && !memcmp(out, "\x00\x05\x1A\x0D\x31\x53\x45\x54", 8));
    outn = 0; esphome_conn_push_state(&c, &io, true);
    CK(outn == 10 && out[1] == 7 && out[8] == 0x10 && out[9] == 1);

    // 開關指令：開、關（false 不出現）、別的 key 不理、多帶未知欄位也行、壞的斷線
    CK(FEED(&c, 0, 7, 33, 0x0D, 0x31, 0x53, 0x45, 0x54, 0x10, 1) && cmds == 1 && last_cmd == 1);
    CK(FEED(&c, 0, 5, 33, 0x0D, 0x31, 0x53, 0x45, 0x54) && cmds == 2 && last_cmd == 0);
    CK(FEED(&c, 0, 7, 33, 0x0D, 0x32, 0x53, 0x45, 0x54, 0x10, 1) && cmds == 2);
    CK(FEED(&c, 0, 9, 33, 0x0D, 0x31, 0x53, 0x45, 0x54, 0x10, 1, 0x18, 5) && cmds == 3 && last_cmd == 1);
    CK(FEED(&c, 0, 0, 99));                              // 不認得的訊息：略過、不斷線
    CK(!FEED(&c, 0, 3, 33, 0x0D, 0x31, 0x53) && cmds == 3);
    esphome_conn_init(&c); CK(esphome_conn_feed(&c, &info, &io, HELLO, 3) && !FEED(&c, 0, 0xFF, 0x7F, 9));  // 太長
    esphome_conn_init(&c); CK(!FEED(&c, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 1));     // varint 不結束
    esphome_conn_init(&c); outn = 0; CK(!FEED(&c, 0, 0, 1, 0, 0, 5) && out[outn - 1] == 6);   // 對方要斷線：先回應
    esphome_conn_init(&c); broken = true; CK(!esphome_conn_feed(&c, &info, &io, HELLO, 3)); broken = false;
    // 沒訂閱不送
    esphome_conn_init(&c); esphome_conn_feed(&c, &info, &io, HELLO, 3); outn = 0;
    CK(esphome_conn_push_state(&c, &io, true) && outn == 0);

    // 亂數：不能當、不能卡住（跑 ASan 時才看得到越界）
    srand(1);
    for (int k = 0; k < 200000; k++) {
        esphome_conn_init(&c); outn = 0;
        esphome_conn_feed(&c, &info, &io, HELLO, 3);
        uint8_t r[700]; size_t l = (size_t)rand() % (k % 50 ? 24 : sizeof r);
        for (size_t i = 0; i < l; i++) r[i] = (uint8_t)(rand() % 3 ? rand() % 40 : rand());
        if (l) r[0] = 0;
        esphome_conn_feed(&c, &info, &io, r, l);
        if (c.len > sizeof c.rx) { CK(0); break; }
    }
    printf("%d checks, %d failed\n", n, fails);
    return fails != 0;
}
