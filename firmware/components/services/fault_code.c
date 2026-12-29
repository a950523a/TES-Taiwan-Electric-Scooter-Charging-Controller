#include "services/fault_code.h"
#include "tes_protocol/tes_types.h"
#include <string.h>

uint16_t fault_code_make(const fault_facts_t *f)
{
    uint8_t sub = 1;
    switch ((fault_source_t)f->source) {
    case FAULT_SRC_NONE: return 0;
    case FAULT_SRC_VEHICLE_TIMEOUT:
        sub = (f->ctx_b & 0x100u) ? 4       // 充電流程中 CAN 斷掉
            : f->can_seen ? 3               // 車子有回應，但一直不同意充電
            : f->cp_on ? 2                  // 槍有插到，完全沒有 CAN
            : 1;                            // 槍沒插到或車子沒醒
        break;
    case FAULT_SRC_PRECHARGE_TIMEOUT: sub = f->cp_on ? 2 : 1; break;
    case FAULT_SRC_PSU_LOST: sub = (f->ctx_b & 0x8000u) ? 2 : (f->ctx_b & 0x4000u) ? 3 : 1; break;
    case FAULT_SRC_BMS_FAULT:
        sub = (f->ctx_a & V500_FAULT_SUPPLY_SYSTEM) ? 1
            : (f->ctx_a & 0x10u) ? 4        // 電池高溫
            : (f->ctx_a & 0x02u) ? 2        // 過電壓
            : (f->ctx_a & 0x04u) ? 3        // 電壓不足
            : 5;                            // 電流差異、電壓差、未定義
        break;
    case FAULT_SRC_EMERGENCY_VEHICLE: sub = f->was_active ? 2 : 1; break;
    default: break;
    }
    return (uint16_t)(f->source * 10u + sub);
}

uint8_t fault_repeat_add(fault_repeat_t *r, uint16_t code, uint32_t charged_s)
{
    if (code != r->code || charged_s >= 600u) { r->code = code; r->n = 0; }
    if (r->n < 255u) r->n++;
    return r->n;
}

// ── QR Code 版本 2、容錯 L、byte 模式：34 個資料碼字＋10 個校正碼字，單一區塊 ──
#define N FAULT_QR_N
#define DATA_CW 34
#define ECC_CW  10
#define MASK    4     // 固定用遮罩 4；哪個都合法，只影響好不好掃，這個網址多半是 4 最好

static uint8_t gf_mul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    for (; b; b >>= 1) { if (b & 1u) r ^= a; a = (uint8_t)((a << 1) ^ ((a & 0x80u) ? 0x1Du : 0)); }
    return r;
}

static void put(uint32_t *m, uint32_t *used, int x, int y, bool on)
{
    if (x < 0 || y < 0 || x >= N || y >= N) return;
    if (on) m[y] |= 1u << x; else m[y] &= ~(1u << x);
    used[y] |= 1u << x;
}

static void square(uint32_t *m, uint32_t *used, int cx, int cy, int r)   // 定位（r=4 含白邊）與對齊（r=2）
{
    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++) {
            int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy, d = ax > ay ? ax : ay;
            put(m, used, cx + dx, cy + dy, r == 4 ? (d != 2 && d != 4) : d != 1);
        }
}

bool fault_qr_make(const char *text, uint32_t rows[N])
{
    size_t len = strlen(text);
    if (len > DATA_CW - 2) return false;

    uint8_t cw[DATA_CW + ECC_CW] = {0};
    cw[0] = (uint8_t)(0x40u | (len >> 4));                 // 模式 0100 ＋ 8 位元長度
    cw[1] = (uint8_t)(len << 4);
    for (size_t i = 0; i < len; i++) {
        cw[1 + i] |= (uint8_t)text[i] >> 4;
        cw[2 + i]  = (uint8_t)((uint8_t)text[i] << 4);     // 最後的低 4 位元就是結束碼 0000
    }
    for (size_t i = len + 2, k = 0; i < DATA_CW; i++, k++) cw[i] = (k & 1u) ? 0x11 : 0xEC;

    uint8_t gen[ECC_CW] = {0}, root = 1;                   // Reed–Solomon
    gen[ECC_CW - 1] = 1;
    for (int i = 0; i < ECC_CW; i++, root = gf_mul(root, 2))
        for (int j = 0; j < ECC_CW; j++)
            gen[j] = gf_mul(gen[j], root) ^ (j + 1 < ECC_CW ? gen[j + 1] : 0);
    uint8_t *ecc = cw + DATA_CW;
    for (int i = 0; i < DATA_CW; i++) {
        uint8_t f = cw[i] ^ ecc[0];
        memmove(ecc, ecc + 1, ECC_CW - 1);
        ecc[ECC_CW - 1] = 0;
        for (int j = 0; j < ECC_CW; j++) ecc[j] ^= gf_mul(gen[j], f);
    }

    uint32_t used[N] = {0};
    memset(rows, 0, N * sizeof rows[0]);
    for (int i = 0; i < N; i++) { put(rows, used, 6, i, !(i & 1)); put(rows, used, i, 6, !(i & 1)); }
    square(rows, used, 3, 3, 4);
    square(rows, used, N - 4, 3, 4);
    square(rows, used, 3, N - 4, 4);
    square(rows, used, 18, 18, 2);

    uint32_t fmt = (1u << 3) | MASK, rem = fmt;            // 格式：容錯 L = 01
    for (int i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537u);
    fmt = ((fmt << 10) | rem) ^ 0x5412u;
#define B(i) ((fmt >> (i)) & 1u)
    for (int i = 0; i <= 5; i++) put(rows, used, 8, i, B(i));
    put(rows, used, 8, 7, B(6)); put(rows, used, 8, 8, B(7)); put(rows, used, 7, 8, B(8));
    for (int i = 9; i < 15; i++) put(rows, used, 14 - i, 8, B(i));
    for (int i = 0; i < 8; i++)  put(rows, used, N - 1 - i, 8, B(i));
    for (int i = 8; i < 15; i++) put(rows, used, 8, N - 15 + i, B(i));
    put(rows, used, 8, N - 8, true);

    int bit = 0;                                           // 資料由右往左、上下來回填
    for (int right = N - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int v = 0; v < N; v++)
            for (int j = 0; j < 2; j++) {
                int x = right - j, y = ((right + 1) & 2) ? v : N - 1 - v;
                if (used[y] & (1u << x)) continue;
                bool on = bit < (DATA_CW + ECC_CW) * 8 && ((cw[bit >> 3] >> (7 - (bit & 7))) & 1u);
                bit++;
                if ((x / 3 + y / 2) % 2 == 0) on = !on;
                if (on) rows[y] |= 1u << x;
            }
    }
    return true;
}
