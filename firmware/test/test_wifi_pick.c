// 主機測試：gcc -std=c11 -Wall -Wextra -Werror -Icomponents/services/include components/services/wifi_list.c test/test_wifi_pick.c -o t && ./t
#include "services/wifi_list.h"
#include <stdio.h>
#include <string.h>
static int fails, n; 
#define CK(c) do { n++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
int main(void)
{
    wifi_list_t l = {0}; wifi_bad_t bad = {0}; int k = -1;
    wifi_list_add(&l, "work", "12345678"); wifi_list_add(&l, "home", "12345678");      // home = 0、work = 1
    const char *seen[] = { "home", "other", "home", "work", "" };
    const uint8_t b[][6] = { {1,0,0,0,0,1}, {2,0,0,0,0,2}, {3,0,0,0,0,3}, {4,0,0,0,0,4}, {5,0,0,0,0,5} };
    const int8_t rssi[] = { -50, -40, -72, -80, -30 };
    CK(wifi_list_pick_ap(&l, seen, b, rssi, 5, &bad, &k) == 0 && k == 0);               // 最強的那台
    wifi_bad_add(&bad, b[0]); wifi_bad_add(&bad, b[0]); CK(bad.n == 1);
    CK(wifi_list_pick_ap(&l, seen, b, rssi, 5, &bad, &k) == 2 && k == 0);               // 同名的另一台
    wifi_bad_add(&bad, b[2]);
    CK(wifi_list_pick_ap(&l, seen, b, rssi, 5, &bad, &k) == 3 && k == 1);               // 另一組網路
    wifi_bad_add(&bad, b[3]);
    CK(wifi_list_pick_ap(&l, seen, b, rssi, 5, &bad, &k) == 0 && bad.n == 0);           // 都試過：重來
    CK(wifi_list_pick_ap(&l, seen + 1, b + 1, rssi + 1, 1, &bad, &k) == -1);            // 沒有認得的
    CK(wifi_list_pick_ap(&l, seen, b, rssi, 0, &bad, &k) == -1);
    const uint8_t zero[6] = {0}; wifi_bad_add(&bad, zero); CK(bad.n == 0);
    for (uint8_t i = 1; i <= 20; i++) { uint8_t x[6] = { 9, i }; wifi_bad_add(&bad, x); }
    CK(bad.n == WIFI_BAD_MAX); const uint8_t last[6] = { 9, 20 }, old[6] = { 9, 12 }; CK(wifi_bad_has(&bad, last) && !wifi_bad_has(&bad, old));
    printf("%d checks, %d failed\n", n, fails); return fails != 0;
}
