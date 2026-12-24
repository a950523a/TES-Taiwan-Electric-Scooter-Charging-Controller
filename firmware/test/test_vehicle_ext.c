// 主機測試：gcc -std=c11 -Wall -Wextra -Werror -Icomponents/services/include components/services/vehicle_ext.c test/test_vehicle_ext.c -o t && ./t
#include "services/vehicle_ext.h"
#include <stdio.h>
#include <string.h>
static int fails, n;
#define CK(c) do { n++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
#define FEED(id, ...) vehicle_ext_feed(&t, id, (const uint8_t[8]){__VA_ARGS__}, 8, ++ms)

int main(void)
{
    static vehicle_ext_t t; vehicle_ext_decoded_t d; char s[VEHICLE_EXT_SIG_LEN]; uint32_t ms = 0;
    vehicle_ext_clear(&t);
    vehicle_ext_decode(&t, &d);
    CK(!d.has_vid && !d.has_pid);

    // 只有標準內容的車（iE125 那種）：不產生任何非標準事件，標準旗標／SOC 變動也不算
    CK(FEED(0x500, 0, 0x02, 0, 0, 0xE8, 3, 0xF0, 3) == VEHICLE_EXT_NONE);
    CK(FEED(0x500, 0, 0x03, 50, 0, 0xE8, 3, 0xF0, 3) == VEHICLE_EXT_NONE);
    CK(FEED(0x501, 18, 87, 10, 0, 0x68, 1, 0, 0) == VEHICLE_EXT_NONE);
    CK(FEED(0x501, 18, 88, 9, 0, 0x68, 1, 0, 0) == VEHICLE_EXT_NONE);
    CK(FEED(0x5F0, 0, 0, 0x1A, 4, 0, 0, 0, 0) == VEHICLE_EXT_NONE);
    vehicle_ext_signature(&t, s, sizeof s);
    CK(!strcmp(s, "M0 S18 V1008 I1050 R00.00 A0000 B00.00.0000"));
    // 結束時車子把值歸零、送 0x5F0 緊急旗標：特徵碼不變
    FEED(0x500, 0, 0, 0, 0, 0, 0, 0, 0); FEED(0x501, 0, 0, 0, 0, 0, 0, 0, 0); FEED(0x5F0, 1, 0, 0, 0, 0, 0, 0, 0);
    char s2[VEHICLE_EXT_SIG_LEN]; vehicle_ext_signature(&t, s2, sizeof s2); CK(!strcmp(s, s2));

    // 預備／備用位元
    CK(FEED(0x500, 0xC1, 0xA3, 0, 0, 0, 0, 0, 0) == VEHICLE_EXT_CHANGED);
    CK(FEED(0x501, 18, 88, 9, 0, 0, 0, 0xAB, 0xCD) == VEHICLE_EXT_CHANGED);
    CK(FEED(0x5F0, 0x85, 0x11, 0, 0, 0x34, 0x12, 0x22, 0x33) == VEHICLE_EXT_CHANGED);
    vehicle_ext_decode(&t, &d);
    CK(d.r500_fault == 0xC0 && d.r500_status == 0xA0 && d.s501[0] == 0xAB && d.s501[1] == 0xCD);
    CK(d.r5f0_flags == 0x84 && d.s5f0_1 == 0x11 && d.s5f0_67[0] == 0x22 && d.s5f0_67[1] == 0x33);
    vehicle_ext_signature(&t, s, sizeof s);
    CK(strstr(s, "M4660 ") && strstr(s, " A---- ") && strstr(s, "B84.--.----"));   // 變過的 byte 不當特徵

    // 車輛標識：兩半都到才算；高半段先到也一樣
    vehicle_ext_clear(&t);
    CK(FEED(0x581, 'E', 'F', 'G', 'H', 0, 0, 0, 0) == VEHICLE_EXT_NEW);
    vehicle_ext_decode(&t, &d); CK(!d.has_vid);
    CK(FEED(0x580, '1', '2', '3', '4', '5', '6', '7', '8') == VEHICLE_EXT_NEW);
    CK(FEED(0x580, '1', '2', '3', '4', '5', '6', '7', '8') == VEHICLE_EXT_NONE);
    vehicle_ext_decode(&t, &d); CK(d.has_vid && !strcmp(d.vid_text, "12345678EFGH"));
    FEED(0x582, 1, 2, 3, 0, 0, 0, 0, 0); FEED(0x583, 0, 0, 0, 0, 0, 0, 0, 0);
    vehicle_ext_decode(&t, &d); CK(d.has_pid && d.pid_text[0] == 0 && d.pid[2] == 3);   // 不可列印 → 沒有文字
    vehicle_ext_signature(&t, s, sizeof s); CK(strstr(s, " X580,581,582,583"));

    // 一直變的 ID：Log 次數有上限；短訊框；表滿了不溢位、特徵碼不超長
    int ev = 0; for (int i = 0; i < 100; i++) ev += FEED(0x5A0, (uint8_t)i) != VEHICLE_EXT_NONE;
    CK(ev == 6);
    vehicle_ext_feed(&t, 0x590, (const uint8_t[]){7, 8}, 2, ++ms);
    for (uint32_t i = 0; i < 40; i++) FEED(0x18FF0000u + i, 1);
    CK(t.n == VEHICLE_EXT_FRAMES && t.dropped == 40 - (VEHICLE_EXT_FRAMES - 9));
    vehicle_ext_signature(&t, s, sizeof s); CK(strlen(s) < sizeof s);
    printf("%d checks, %d failed\n", n, fails);
    return fails != 0;
}
