#pragma once
#include <stdbool.h>
#include <stdint.h>
// 故障碼（E013）：fault_source × 10 ＋細分。細分用當下的紀錄判斷（有沒有收到車子訊號、CP、充到一半還是充完）。
// 只給人看：OLED、網頁、App、官網排除頁共用同一組數字。不參與充電判斷。
// 已經印在畫面和網頁上的碼不要改意思，要分得更細就加新的尾數。

#define FAULT_GUIDE_URL "https://a950523a.github.io/e#"   // ＋三位數＝32 字元，剛好是 QR 版本 2-L 的上限
#define FAULT_CODE_NORMAL_END 91                          // 充完後車子送的 0x5F0，不是故障

typedef struct {
    uint8_t  source;       // fault_source_t
    uint16_t ctx_a, ctx_b;
    bool     can_seen;     // 這次按開始之後收過車子的 CAN
    bool     cp_on;        // CP 顯示車子在線
    bool     was_active;   // 故障前在握手、預充或充電中
} fault_facts_t;

uint16_t fault_code_make(const fault_facts_t *f);          // 沒有故障回 0

// 同一個碼連續出現幾次。中間順利充過 10 分鐘就重新算
typedef struct { uint16_t code; uint8_t n; } fault_repeat_t;
uint8_t fault_repeat_add(fault_repeat_t *r, uint16_t code, uint32_t charged_s);

// QR Code 版本 2-L（25×25）。rows[y] 的 bit x = 黑格。text 最多 32 bytes，太長回 false
#define FAULT_QR_N 25
bool fault_qr_make(const char *text, uint32_t rows[FAULT_QR_N]);
