#pragma once
// 降電流跟不上而被車子中止時，用車子中止前要求的電流當上限，自動再充一次（2026-12-27 使用者決定）。
// 藍牙控制板收到新設定約 3 秒後才開始降，每秒 1～2 A；車子一次降很多（實測 SOC 80% 時 54 → 33 A），
// 約 5 秒後就判定電流差異並中止。每台車降電流的時間點都不同，不能預先避開，所以改成中止後續充。
// 2026-12-28 使用者決定：車子一次降超過 15 A 時不等它中止，自己先正常停充，設好新電流再接續（step_tick）。
// 降得少、或沒抓到而被車子中止的，照上面的方式續充。
// 純邏輯、不碰硬體；重新開始走一般的 START 流程，所有保護照舊。
#include <stdbool.h>
#include <stdint.h>
#include "tes_protocol/tes_types.h"

#define SLOW_RETRY_EXCESS_A    3.0f     // 中止時實際電流比車子要求高這麼多，才算是降太慢
#define SLOW_RETRY_MIN_01A     30u      // 車子只要 3 A 以下：快充滿了，不續充
#define SLOW_RETRY_MAX         5u       // 一輪最多自動續充幾次
#define SLOW_RETRY_WAIT_MS     10000u   // 回到待機後隔多久再開始（車子要看到 VP 斷過）
#define SLOW_STEP_01A          150u     // 車子的要求一次掉超過這麼多，就自己先停（實測一次降 13 A 以內車子能接受）
#define SLOW_STEP_WINDOW_MS    1000u    // 「一次」：跟這段時間內的要求比
#define SLOW_STEP_HOLD_MS      300u     // 要維持這麼久，單一幀的錯值不算
#define SLOW_STEP_LIMIT_01A    10u      // 新要求要比我們的上限低這麼多才算車子自己降的（使用者調低上限時要求會跟著降）
#define SLOW_RETRY_GIVEUP_MS   60000u   // 這麼久電源還沒就緒就放棄

typedef struct {
    uint32_t    tick_ms;
    tes_state_t state;
    uint8_t     stop_reason;      // stop_reason_t
    uint8_t     fault_source;     // fault_source_t
    uint8_t     vehicle_fault;    // 0x500 byte 0
    uint16_t    req_01a;          // 0x500 車子要求的電流
    uint16_t    limit_01a;        // 我們給車子的電流上限；0 = 不做「自己先停」
    float       current_a;        // 實測輸出電流
    bool        slow_supply;      // 反應慢、可命令、而且量得到電流的電源
    bool        supply_ready;
    bool        user_start;       // 等待中按 START：馬上續充
    bool        cancel;           // STOP、急停、韌體更新
} slow_retry_in_t;

typedef struct {
    tes_state_t prev;
    uint16_t    last_req_01a;
    uint8_t     flags;            // 這次中止看到的車端故障位元
    bool        pending, waiting;
    uint32_t    wait_ms;
    uint16_t    cap_01a;          // 續充的電流上限；0 = 沒有
    uint8_t     count;
    bool        sent;             // 剛送出 START，狀態機下一拍才會動
    uint16_t    ref_01a;          // 車子降電流之前的要求
    uint32_t    ref_ms, step_ms;
    bool        stepping;
    bool        pause;            // 下一拍請狀態機停充（tes_sm_inputs_t.slow_pause）
    bool        own;              // 這次是我們自己停的，不是車子中止
} slow_retry_t;

// 每拍在 tes_sm_tick 之後呼叫（state 是這一拍的結果）；回傳 true = 下一拍要送 START
bool slow_retry_tick(slow_retry_t *r, const slow_retry_in_t *in);

// 這次充電還沒結束（充電中、結束中，或正等著續充）。false = 可以結算成一筆紀錄了
bool slow_retry_session_open(const slow_retry_t *r, tes_state_t state);

// 還有幾秒續充；0 = 沒有在等
uint8_t slow_retry_wait_s(const slow_retry_t *r, uint32_t tick_ms);

// 給畫面看的 SOC：停充後車子的資料會被清成 0，等續充和重新握手時沿用停充前的值；取消或結束才歸零
uint8_t slow_retry_show_soc(const slow_retry_t *r, uint8_t soc, uint8_t last_soc);
