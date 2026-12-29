// 主機測試：gcc -std=c11 -Wall -Wextra -Werror -Icomponents/services/include -Icomponents/tes_protocol/include components/services/fault_code.c test/test_fault_code.c -o t && ./t
#include "services/fault_code.h"
#include "tes_protocol/tes_types.h"
#include <stdio.h>
#include <stdlib.h>
static int n;
#define OK(x) do { n++; if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static uint16_t c(uint8_t s, uint16_t a, uint16_t b, bool can, bool cp, bool act)
{
    fault_facts_t f = { s, a, b, can, cp, act };
    return fault_code_make(&f);
}
int main(void)
{
    OK(c(FAULT_SRC_NONE, 0, 0, 1, 1, 1) == 0);
    OK(c(FAULT_SRC_VEHICLE_TIMEOUT, 15, 0, 0, 0, 1) == 11 && c(FAULT_SRC_VEHICLE_TIMEOUT, 15, 0, 0, 1, 1) == 12);
    OK(c(FAULT_SRC_VEHICLE_TIMEOUT, 15, 2, 1, 1, 1) == 13 && c(FAULT_SRC_VEHICLE_TIMEOUT, 3, 0x105, 1, 1, 1) == 14);
    OK(c(FAULT_SRC_VOLTAGE_INCOMPAT, 1, 1, 1, 1, 1) == 21 && c(FAULT_SRC_CONTACTOR_TIMEOUT, 10, 0, 1, 1, 1) == 41);
    OK(c(FAULT_SRC_PRECHARGE_TIMEOUT, 0, 1, 1, 0, 1) == 31 && c(FAULT_SRC_PRECHARGE_TIMEOUT, 90, 0, 1, 1, 1) == 32);
    OK(c(FAULT_SRC_PSU_LOST, 9, 0, 1, 1, 1) == 51 && c(FAULT_SRC_PSU_LOST, 9, 0x8000 | 100, 1, 1, 1) == 52 && c(FAULT_SRC_PSU_LOST, 0, 0x4000, 1, 1, 1) == 53);
    OK(c(FAULT_SRC_BMS_FAULT, 0x09, 0, 1, 1, 1) == 61 && c(FAULT_SRC_BMS_FAULT, 0x02, 0, 1, 1, 1) == 62 && c(FAULT_SRC_BMS_FAULT, 0x04, 0, 1, 1, 1) == 63);
    OK(c(FAULT_SRC_BMS_FAULT, 0x12, 0, 1, 1, 1) == 64 && c(FAULT_SRC_BMS_FAULT, 0x20, 0, 1, 1, 1) == 65 && c(FAULT_SRC_BMS_FAULT, 0x80, 0, 1, 1, 1) == 65);
    OK(c(FAULT_SRC_CP_LOST, 0, 0, 1, 0, 1) == 71 && c(FAULT_SRC_EMERGENCY_BTN, 0, 0, 0, 0, 0) == 81 && c(FAULT_SRC_OVER_CURRENT, 170, 100, 1, 1, 1) == 101);
    OK(c(FAULT_SRC_EMERGENCY_VEHICLE, 0, 0, 1, 1, 0) == FAULT_CODE_NORMAL_END && c(FAULT_SRC_EMERGENCY_VEHICLE, 0, 0, 1, 1, 1) == 92);

    fault_repeat_t r = {0};
    OK(fault_repeat_add(&r, 13, 0) == 1 && fault_repeat_add(&r, 13, 0) == 2 && fault_repeat_add(&r, 13, 599) == 3);
    OK(fault_repeat_add(&r, 13, 600) == 1 && fault_repeat_add(&r, 71, 0) == 1);
    for (int i = 0; i < 300; i++) fault_repeat_add(&r, 71, 0);
    OK(r.n == 255);

    // 標準答案由 python-qrcode 產生（版本 2-L、byte、遮罩 4）
    static const uint32_t ref[FAULT_QR_N] = { 0x1fdfd7f, 0x1040141, 0x174475d, 0x1756d5d, 0x174dc5d, 0x1056141, 0x1fd557f, 0x1da00, 0x1e81273, 0xbbad09, 0x6edc54, 0xc11229, 0x1ed18c4, 0x92db2f, 0x799e64, 0xd912ac, 0x7f1d47, 0x11af00, 0x155a7f, 0xf1cd41, 0x17f1f5d, 0x4cea5d, 0xa5285d, 0xfa1741, 0x1c45d7f };
    uint32_t q[FAULT_QR_N];
    OK(fault_qr_make(FAULT_GUIDE_URL "013", q));
    for (int i = 0; i < FAULT_QR_N; i++) OK(q[i] == ref[i]);
    OK(!fault_qr_make(FAULT_GUIDE_URL "0130", q) && fault_qr_make("", q));
    printf("fault_code: %d checks passed\n", n);
    return 0;
}
