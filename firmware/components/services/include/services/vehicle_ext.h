#pragma once
// vehicle_ext.h — 車端 CAN 裡「TES-0D-02-01 沒有定義」的部分：擷取、解碼、特徵碼（做車輛辨識用）
//
// 規範表 15／16 留白的地方：
//   * 0x580／0x581 電動車標識 低／高位元組（各 8 bytes）—— 只寫「保留」，內容格式沒定義
//   * 0x582／0x583 協議標識符 低／高位元組（各 8 bytes）—— 同上
//   * 0x500 byte 0 bit 6-7、byte 1 bit 4-7；0x5F0 byte 0 bit 2-7（預備，應為 0）
//   * 0x501 byte 6-7；0x5F0 byte 1、byte 6-7（備用）
//   * 其他任何 ID（0x588~0x5FF 預留，或車廠自己的）
//
// ⚠️ 只供顯示與辨識，不得拿來影響充電判斷：這些內容沒有規範保證，也沒有驗證過來源。
// 寫入端只有 task_tes_sm；讀取端（HTTP）用 vehicle_ext_get() 拿一份複本。

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VEHICLE_EXT_FRAMES 16      // 前 3 格固定給 0x500／0x501／0x5F0，其餘先到先得
#define VEHICLE_EXT_SIG_LEN 72

typedef struct {
    uint32_t id;
    uint32_t count;                // 0 = 這次還沒收到
    uint32_t last_ms;
    uint8_t  dlc;
    uint8_t  changed;              // bit n = byte n 在這次連線中變過（辨識只能用沒變過的）
    uint8_t  logged;               // 已寫進 Log 的次數（上限見 .c）
    uint8_t  data[8];
} vehicle_ext_frame_t;

typedef struct {
    vehicle_ext_frame_t f[VEHICLE_EXT_FRAMES];
    uint8_t  n;                    // 用掉幾格（含前 3 格）
    uint32_t dropped;              // 表滿了、放不下的訊框數
    // 結束時車子會把數值歸零，所以留這次連線看過的值
    uint16_t max_voltage_01v;      // 0x500 byte 6-7 的最大值
    uint16_t max_current_01a;      // 0x5F0 byte 2-3 的最大值
    uint16_t maker;                // 0x5F0 byte 4-5，最後一個非 0
    uint8_t  seq;                  // 0x501 byte 0，最後一個非 0
} vehicle_ext_t;

typedef struct {
    bool    has_vid, has_pid;      // 兩個半段都收到才算
    uint8_t vid[16], pid[16];      // 低位元組訊框在前：0x580 b0..7、0x581 b0..7
    char    vid_text[17], pid_text[17];   // 全是可列印 ASCII 才有字，否則空字串
    uint8_t r500_fault;            // 0x500 byte 0 & 0xC0
    uint8_t r500_status;           // 0x500 byte 1 & 0xF0
    uint8_t s501[2];               // 0x501 byte 6-7
    uint8_t r5f0_flags;            // 0x5F0 byte 0 & 0xFC
    uint8_t s5f0_1;                // 0x5F0 byte 1
    uint8_t s5f0_67[2];            // 0x5F0 byte 6-7
} vehicle_ext_decoded_t;

typedef enum {
    VEHICLE_EXT_NONE = 0,
    VEHICLE_EXT_NEW,               // 第一次看到這個非標準 ID
    VEHICLE_EXT_CHANGED,           // 非標準的內容變了（同一個 ID 有次數上限）
} vehicle_ext_event_t;

// ── 純邏輯（主機測試用）──
void vehicle_ext_clear(vehicle_ext_t *t);
vehicle_ext_event_t vehicle_ext_feed(vehicle_ext_t *t, uint32_t id, const uint8_t *data,
                                     uint8_t dlc, uint32_t now_ms);
void vehicle_ext_decode(const vehicle_ext_t *t, vehicle_ext_decoded_t *out);
// 特徵碼：同一台車每次應該一樣。例 "M0 S18 V1008 I1050 R00.00 A0000 B00.00.0000 X580,581"
//   M 廠商編號、S 序列號、V 最大充電電壓、I 最大充電電流、R 0x500 預備位元、
//   A 0x501 備用、B 0x5F0 預備／備用、X 非標準 ID。會變動的 byte 寫 "--"
void vehicle_ext_signature(const vehicle_ext_t *t, char *out, size_t n);

// ── 全域的那一份（韌體用）──
void vehicle_ext_session_start(void);
vehicle_ext_event_t vehicle_ext_note(uint32_t id, const uint8_t *data, uint8_t dlc, uint32_t now_ms);
void vehicle_ext_get(vehicle_ext_t *out);
