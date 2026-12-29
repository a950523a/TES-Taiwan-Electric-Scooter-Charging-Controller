// 主機測試：gcc -std=c11 -Wall -Wextra -Werror -Icomponents/services/include components/services/pause_log.c test/test_pause_log.c -o t && ./t
#include "services/pause_log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int n;
#define OK(x) do { n++; if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
int main(void)
{
    static pause_book_t b; charge_pause_t out[PAUSE_MAX], p[2] = {{ .session_id = 7, .t_s = 100, .soc = 80 }, { .session_id = 7, .t_s = 900, .soc = 90 }};
    OK(pause_book_len(&b) == 4 && pause_book_valid(&b, 4) && !pause_book_valid(&b, 20) && !pause_book_valid(&b, 0));
    pause_book_add(&b, p, 2);
    OK(pause_book_get(&b, 7, out) == 2 && out[0].soc == 80 && out[1].t_s == 900);
    OK(pause_book_get(&b, 8, out) == 0 && pause_book_get(&b, 0, out) == 0);
    p[0].session_id = 0; pause_book_add(&b, p, 1); OK(b.n == 2);
    // 滿了丟最舊的
    for (uint32_t s = 100; s < 100 + PAUSE_BOOK; s++) { p[0].session_id = s; pause_book_add(&b, p, 1); }
    OK(b.n == PAUSE_BOOK && pause_book_get(&b, 7, out) == 0 && pause_book_get(&b, 100, out) == 1 && pause_book_get(&b, 139, out) == 1);
    OK(pause_book_valid(&b, sizeof b)); b.n = PAUSE_BOOK + 1; OK(!pause_book_valid(&b, sizeof b));
    // 同一個編號超過 5 個也不會寫出界
    memset(&b, 0, sizeof b); p[0].session_id = 9; for (int i = 0; i < 8; i++) pause_book_add(&b, p, 1);
    OK(pause_book_get(&b, 9, out) == PAUSE_MAX);
    printf("pause_log: %d checks passed\n", n);
    return 0;
}
