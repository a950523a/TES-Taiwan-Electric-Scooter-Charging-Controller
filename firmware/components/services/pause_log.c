#include "services/pause_log.h"
#include <string.h>

_Static_assert(sizeof(charge_pause_t) == 16, "charge_pause_t is stored in NVS: changing it needs a migration");

void pause_book_add(pause_book_t *b, const charge_pause_t *p, uint8_t n)
{
    for (uint8_t i = 0; i < n; i++) {
        if (!p[i].session_id) continue;      // 沒有編號就對不回紀錄
        if (b->n == PAUSE_BOOK) memmove(&b->p[0], &b->p[1], (size_t)--b->n * sizeof b->p[0]);
        b->p[b->n++] = p[i];
    }
}

uint8_t pause_book_get(const pause_book_t *b, uint32_t session_id, charge_pause_t out[PAUSE_MAX])
{
    uint8_t n = 0;
    if (!session_id) return 0;
    for (uint8_t i = 0; i < b->n && n < PAUSE_MAX; i++)
        if (b->p[i].session_id == session_id) out[n++] = b->p[i];
    return n;
}

size_t pause_book_len(const pause_book_t *b) { return offsetof(pause_book_t, p) + (size_t)b->n * sizeof b->p[0]; }

bool pause_book_valid(const pause_book_t *b, size_t len)
{
    return len >= offsetof(pause_book_t, p) && b->n <= PAUSE_BOOK && len == pause_book_len(b);
}
