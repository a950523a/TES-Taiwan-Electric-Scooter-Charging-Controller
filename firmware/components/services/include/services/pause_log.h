#pragma once
// pause_log.h — 一次充電途中自動續充的停充點（2026-12-27 使用者決定：自動續充的整段算一次充電，
// 紀錄裡標出哪裡停、為什麼停）。以 session_id 對應 log_svc 的充電紀錄。純邏輯，主機測試用得到。
// 原因都是電源降電流太慢（slow_retry.h）：車子中止，或車子一次降太多、充電樁自己先停（PAUSE_OWN_STOP）。
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define PAUSE_MAX   5       // 一次充電最多幾個 = SLOW_RETRY_MAX
#define PAUSE_OWN_STOP 0x80u // fault 的 bit 7（車端沒有用到）：充電樁自己先停的
#define PAUSE_BOOK 40       // 全部紀錄合計，滿了丟最舊的

typedef struct {
    uint32_t session_id;
    uint32_t t_s;           // 開始充電後幾秒停的（含之前停充的時間）
    uint16_t gap_s;         // 停了幾秒才續充；0 = 沒有續充成功
    uint16_t req_01a;       // 車子要求的電流，也是續充的上限
    uint16_t cur_01a;       // 當時實際輸出的電流
    uint8_t  soc;
    uint8_t  fault;         // 車端 0x500 byte 0 的故障位元；0 = 只收回許可。bit 7 = PAUSE_OWN_STOP
} charge_pause_t;           // 16 bytes

typedef struct {
    uint8_t        n;
    uint8_t        _pad[3];
    charge_pause_t p[PAUSE_BOOK];   // 由舊到新
} pause_book_t;             // NVS blob：只存用到的長度

void    pause_book_add(pause_book_t *b, const charge_pause_t *p, uint8_t n);
uint8_t pause_book_get(const pause_book_t *b, uint32_t session_id, charge_pause_t out[PAUSE_MAX]);
size_t  pause_book_len(const pause_book_t *b);
bool    pause_book_valid(const pause_book_t *b, size_t len);
