#pragma once
// 當機紀錄：panic／看門狗重開前，把兩顆核心當時的呼叫位置存進 RTC 記憶體（重開後還在，斷電就沒了）。
// 裝在外殼裡的機器沒有接 USB，不然只看得到「看門狗逾時」。/hw.json 的 "crash" 會列出位址，
// 用同一版的 .elf 跑 xtensa-esp32s3-elf-addr2line 換成檔名行號。
#include <stdbool.h>
#include <stdint.h>

#define CRASH_REC_DEPTH 14

typedef struct {
    uint32_t magic;
    uint8_t  core;                               // 觸發的核心
    uint8_t  n[2];                               // 各核心有幾層
    char     reason[40];
    char     task[2][16];                        // 當時在跑的任務
    uint32_t pc[2][CRASH_REC_DEPTH];
    uint32_t uptime_ms;
    uint32_t intr, inten;                        // 觸發的核心：待處理／已開啟的中斷
    uint32_t i2c_clk, i2c_raw, i2c_ena;          // I2C0：時脈有沒有開、中斷狀態、中斷開關
    uint32_t sum;
} crash_rec_t;

// 上一次開機是當機結束的話回傳紀錄，否則 NULL。第一次呼叫時讀出並清掉
const crash_rec_t *crash_rec_get(void);
