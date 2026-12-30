#include "tes_protocol/slow_retry.h"
#include "tes_protocol/tes_wire.h"
#include <string.h>

#define FLAGS_OK  (V500_FAULT_SUPPLY_SYSTEM | V500_FAULT_CURRENT_DIFF)

static void reset(slow_retry_t *r, tes_state_t st)
{
    memset(r, 0, sizeof *r);
    r->prev = st;
}

static bool aborted_by_vehicle(const slow_retry_in_t *in)
{
    if (in->state == TES_STATE_ENDING) return in->stop_reason == STOP_REASON_BMS;
    return in->state == TES_STATE_FAULT && in->fault_source == FAULT_SRC_BMS_FAULT;
}

// 上限要比上一次低才有意義：已經照 33 A 充還是被中止，再用 33 A 試也一樣
static bool can_retry(const slow_retry_t *r, const slow_retry_in_t *in)
{
    return !in->cancel && in->slow_supply && r->last_req_01a >= SLOW_RETRY_MIN_01A &&
           in->current_a >= (float)r->last_req_01a / 10.0f + SLOW_RETRY_EXCESS_A &&
           (r->cap_01a == 0 || r->last_req_01a < r->cap_01a) && r->count < SLOW_RETRY_MAX;
}

// 車子的要求一次掉很多：電源來不及降，等下去車子會記故障中止，不如自己先停
static void step_tick(slow_retry_t *r, const slow_retry_in_t *in)
{
    uint16_t req = in->req_01a;
    bool step = req && r->ref_01a > (uint32_t)req + SLOW_STEP_01A &&
                in->limit_01a >= (uint32_t)req + SLOW_STEP_LIMIT_01A &&
                in->vehicle_fault == 0 && can_retry(r, in);
    if (step) {
        if (!r->stepping) { r->stepping = true; r->step_ms = in->tick_ms; }
        if (in->tick_ms - r->step_ms >= SLOW_STEP_HOLD_MS) r->pause = r->own = true;
        return;
    }
    r->stepping = false;
    if (req >= r->ref_01a || in->tick_ms - r->ref_ms >= SLOW_STEP_WINDOW_MS) { r->ref_01a = req; r->ref_ms = in->tick_ms; }
}

bool slow_retry_tick(slow_retry_t *r, const slow_retry_in_t *in)
{
    tes_state_t prev = r->prev;
    r->prev = in->state;
    // 送了 START 狀態機卻沒動（例如剛好在更新韌體）：放棄，上限不能留到下一次充電
    if (r->sent && in->state == TES_STATE_IDLE) { reset(r, in->state); return false; }
    r->sent = r->pause = false;

    if (in->state == TES_STATE_CHARGING) {
        if (prev != TES_STATE_CHARGING) { r->last_req_01a = 0; r->flags = 0; r->ref_01a = 0; r->stepping = r->own = false; }
        if (in->req_01a) r->last_req_01a = in->req_01a;
        step_tick(r, in);
        return false;
    }

    if (prev == TES_STATE_CHARGING) {
        if (!aborted_by_vehicle(in) || !can_retry(r, in)) { reset(r, in->state); return false; }
        r->pending = true;
        r->waiting = false;
        r->cap_01a = r->last_req_01a;
        r->count++;
    }

    // 等待中被別的路徑開始了（電源還沒就緒時按 START、自動開始）：不再自己送 START，上限留著
    if (r->pending && r->waiting && in->state != TES_STATE_IDLE) r->pending = r->waiting = false;

    if (r->pending) {
        if (in->state != TES_STATE_IDLE) r->flags |= in->vehicle_fault;
        // 電池過壓、高溫等其他故障不續充；急停、拔槍造成的故障也不續充
        bool bad = (r->flags & (uint8_t)~FLAGS_OK) != 0 || in->state == TES_STATE_EMERGENCY ||
                   (in->state == TES_STATE_FAULT && in->fault_source != FAULT_SRC_BMS_FAULT);
        if (in->cancel || bad) { reset(r, in->state); return false; }
        if (in->state != TES_STATE_IDLE) return false;
        if (!r->waiting) { r->waiting = true; r->wait_ms = in->tick_ms; }
        uint32_t t = in->tick_ms - r->wait_ms;
        if (!in->supply_ready) {
            if (t >= SLOW_RETRY_GIVEUP_MS) reset(r, in->state);
            return false;
        }
        if (t < SLOW_RETRY_WAIT_MS && !in->user_start) return false;
        r->pending = r->waiting = false;
        r->sent = true;
        return true;
    }

    // 續充結束（充飽、按停止、握手失敗）回到待機：下一次充電從頭來。剛送出 START 的那一拍 state 還是 IDLE
    if (in->state == TES_STATE_IDLE && prev != TES_STATE_IDLE) reset(r, in->state);
    return false;
}

bool slow_retry_session_open(const slow_retry_t *r, tes_state_t state)
{
    if (state != TES_STATE_IDLE && state != TES_STATE_FAULT && state != TES_STATE_EMERGENCY) return true;
    return r->pending || r->sent;
}

uint8_t slow_retry_wait_s(const slow_retry_t *r, uint32_t tick_ms)
{
    if (!r->pending) return 0;
    uint32_t t = r->waiting ? tick_ms - r->wait_ms : 0;
    return t >= SLOW_RETRY_WAIT_MS ? 1u : (uint8_t)((SLOW_RETRY_WAIT_MS - t + 999u) / 1000u);
}

uint8_t slow_retry_show_soc(const slow_retry_t *r, uint8_t soc, uint8_t last_soc)
{
    // cap 從決定續充那一拍留到那次充電結束；取消、放棄、急停時清成 0
    return soc == 0 && r->cap_01a ? last_soc : soc;
}
