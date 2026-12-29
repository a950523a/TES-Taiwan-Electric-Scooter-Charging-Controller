#include "drivers/ccb_link.h"
#include <math.h>
#include <string.h>

// 位元組位置（2026-12-26 用使用者的實機核對過讀取的部分；寫入設定與開關輸出還沒做過帶載驗證）
#define FB_LEN_MIN     95u     // 狀態…＋16 個 float32（31 起）
#define FA_LEN_MIN     25u     // 6 個 float32（1 起）
#define FF_LEN_MIN     207u    // 旗標＋39 個 float32（51 起）
#define FF_FLOATS      51u
#define STEP_I_CA      50u     // 電流一階 0.5 A
#define CCB_AC_EFF     0.92f   // AC → DC 效率，取低一點：算出來的功率偏少
#define MATCH_CENTI    6       // 讀回誤差 0.06 以內算相符

static float rd_f32le(const uint8_t *p)
{
    uint32_t u = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static bool sane(float f, float max) { return isfinite(f) && f >= -1.0f && f <= max; }

static uint16_t centi(float f)
{
    if (!(f > 0.0f)) return 0;
    return f >= 655.0f ? 65500u : (uint16_t)(f * 100.0f + 0.5f);
}

static bool near16(uint16_t a, uint16_t b) { return (a > b ? a - b : b - a) <= MATCH_CENTI; }

bool ccb_name_supported(const char *name) { return name && strncmp(name, "CAN_", 4) == 0; }

void ccb_init(ccb_t *c, const char *password)
{
    memset(c, 0, sizeof *c);
    c->power_req = -1;
    ccb_set_password(c, password);
}

void ccb_set_password(ccb_t *c, const char *password)
{
    memset(c->pass, 0, sizeof c->pass);
    if (password) strncpy(c->pass, password, CCB_PASS_MAX);
    if (c->state == CCB_AUTH_FAILED) c->state = CCB_OFF;
    if (c->err == CCB_ERR_AUTH) c->err = CCB_ERR_NONE;
}

static void reset_link(ccb_t *c)
{
    memset(&c->d, 0, sizeof c->d);
    c->hello_step = 0;
    c->write_due = c->wait_read = c->read_sent = c->confirmed = false;
    c->unconf_ms = 0;
    c->power_req = -1;      // 斷線前的開關要求不留到下一次連線
    c->drop      = false;
}

void ccb_on_connect(ccb_t *c, uint32_t now_ms)
{
    if (c->state == CCB_AUTH_FAILED) { c->drop = true; return; }
    reset_link(c);
    c->state      = CCB_HELLO;
    c->state_ms   = now_ms;
    c->last_tx_ms = now_ms;
}

void ccb_on_disconnect(ccb_t *c, ccb_err_t why)
{
    reset_link(c);
    if (c->state != CCB_AUTH_FAILED) c->state = CCB_OFF;
    if (why != CCB_ERR_NONE) c->err = why;
}

static void fail(ccb_t *c, ccb_err_t e)
{
    c->err  = e;
    c->drop = true;
    c->d.live_ok = false;
}

static void on_live(ccb_t *c, float v, float a, uint32_t now_ms)
{
    c->d.v = v;
    c->d.a = a;
    c->d.live_ms = now_ms;
    c->d.live_ok = true;
    if (c->err == CCB_ERR_NO_DATA || c->err == CCB_ERR_LOGIN_TMO) c->err = CCB_ERR_NONE;
}

static void on_settings(ccb_t *c, const uint8_t *p, uint32_t now_ms)
{
    float f[20];
    for (int i = 0; i < 20; i++) {
        f[i] = rd_f32le(p + FF_FLOATS + 4 * i);
        if (i != 8 && i != 9 && (i < 10 || i > 15) && !sane(f[i], 1000.0f)) return;   // 只檢查用得到的
    }
    uint8_t g = p[31];
    if (g < 1 || g > 4) return;
    ccb_data_t *d = &c->d;
    d->group    = g;
    d->set_v_cv = centi(f[(g - 1) * 2]);
    d->set_i_ca = centi(f[(g - 1) * 2 + 1]);
    d->i_min_ca = centi(f[16]);
    d->i_max_ca = centi(f[17]);
    d->v_min_cv = centi(f[18]);
    d->v_max_cv = centi(f[19]);
    d->p_limit_w = isfinite(f[11]) && f[11] >= 1.0f && f[11] <= 60000.0f ? (uint16_t)f[11] : 0;
    d->settings_known = true;
    c->recheck_ms = now_ms;
    if (c->wait_read && c->read_sent) {
        c->wait_read = false;
        c->confirmed = near16(d->set_v_cv, c->sent_v_cv) && near16(d->set_i_ca, c->sent_i_ca);
        if (c->confirmed) {
            c->unconf_ms = 0;
            if (c->err == CCB_ERR_SET) c->err = CCB_ERR_NONE;
        }
    } else if (c->confirmed) {
        // 定期讀回：值被別處改掉就重寫
        c->confirmed = near16(d->set_v_cv, c->sent_v_cv) && near16(d->set_i_ca, c->sent_i_ca);
    }
}

void ccb_on_notify(ccb_t *c, const uint8_t *p, size_t n, uint32_t now_ms)
{
    if (n == 0 || c->drop || c->state == CCB_OFF || c->state == CCB_AUTH_FAILED) return;   // drop：判定失敗後晚到的讀值不能再變回有效
    switch (p[0]) {
    case 0xEE:
    case 0xFE:
        if (n < 10) return;
        c->d.info_known = true;
        c->d.proto_type = p[7];
        c->d.fw_x100    = (uint16_t)(p[8] << 8 | p[9]);
        return;
    case 0xFF:
        if (n < 2) return;
        if (c->state == CCB_LOGIN) {
            if (p[1] != 1) {              // 密碼錯：停在這裡，不拿同一組密碼一直試
                c->state = CCB_AUTH_FAILED;
                c->err   = CCB_ERR_AUTH;
                c->drop  = true;
                return;
            }
            c->state    = CCB_READY;
            c->state_ms = now_ms;
            c->d.live_ms = now_ms;        // 從登入起算 CCB_LIVE_TIMEOUT_MS
            if (c->err == CCB_ERR_AUTH || c->err == CCB_ERR_LOGIN_TMO) c->err = CCB_ERR_NONE;
        }
        if (n >= FF_LEN_MIN) on_settings(c, p, now_ms);
        return;
    case 0xFB: {
        if (c->state != CCB_READY || n < FB_LEN_MIN) return;
        float v = rd_f32le(p + 31), a = rd_f32le(p + 35);
        float t = rd_f32le(p + 43), iv = rd_f32le(p + 47);
        c->d.board_state = p[1];
        c->d.can_ok      = p[3] != 0;
        memcpy(c->d.fault, p + 23, 8);
        // 控制板和模組斷了：它顯示的電壓電流是舊的，不能當有效讀值
        if (!c->d.can_ok || !sane(v, 1000.0f) || !sane(a, 500.0f)) return;
        c->d.temp_c = sane(t, 300.0f) ? t : 0.0f;
        c->d.in_v   = sane(iv, 1000.0f) ? iv : 0.0f;
        float ia = rd_f32le(p + 51);
        c->d.in_a   = sane(ia, 500.0f) ? ia : 0.0f;
        on_live(c, v, a, now_ms);
        return;
    }
    case 0xFA: {
        // 沒有狀態與 CAN 旗標：上一筆 FB 說 CAN 正常才採用
        if (c->state != CCB_READY || n < FA_LEN_MIN || !c->d.can_ok) return;
        float v = rd_f32le(p + 1), a = rd_f32le(p + 5);
        if (!sane(v, 1000.0f) || !sane(a, 500.0f)) return;
        on_live(c, v, a, now_ms);
        return;
    }
    default:
        return;
    }
}

// 正常範圍 = 標稱 ±10 %（使用者 2026-12-29 定）。充電中不放寬：壓降再大就是線太細或接點發熱，本來就該降
#define NO_LOAD_A   1.0f
#define AC_LOW_MS   5000u   // 充電中連續低這麼久才算數（別的電器啟動會瞬間拉低）

static bool in_band(float v, float nominal) { return v >= nominal * 0.9f && v <= nominal * 1.1f; }

bool ccb_ac_normal(float in_v) { return in_band(in_v, 110.0f) || in_band(in_v, 220.0f); }

bool ccb_ac_high(ccb_ac_t *t, float in_v, float out_a, uint32_t now_ms)
{
    bool ok = in_band(in_v, 220.0f), loaded = out_a >= NO_LOAD_A;
    if (ok) {
        t->low = false;
        if (!loaded) t->high = true;   // 有負載時只降不升：不然降功率→電壓回升→又升回去，來回跳
    } else if (!t->low) {
        t->low    = true;
        t->low_ms = now_ms;
    }
    if (t->low && (!loaded || now_ms - t->low_ms >= AC_LOW_MS)) t->high = false;
    return t->high;
}

uint16_t ccb_outlet_da(bool ac_high, uint16_t outlet_da, uint16_t outlet110_da)
{
    if (ac_high) return outlet_da;
    if (outlet110_da) return outlet110_da;
    return outlet_da && outlet_da < CCB_OUTLET110_DEF_DA ? outlet_da : CCB_OUTLET110_DEF_DA;
}

uint16_t ccb_power_w(bool ac_high, uint16_t outlet_da, uint16_t board_limit_w)
{
    uint32_t p = 0;
    if (outlet_da) {
        // 讀到的電壓只用來分辨 110／220 V，不拿來算：負載一上來電壓就會被拉低，功率會跟著往下掉（使用者 2026-12-29 定）
        float v = ac_high ? 220.0f : 110.0f;
        p = (uint32_t)(v * outlet_da / 10.0f * CCB_AC_EFF);
    }
    if (board_limit_w && (p == 0 || board_limit_w < p)) p = board_limit_w;
    return p > 65535u ? 65535u : (uint16_t)p;
}

uint16_t ccb_quantize_i(const ccb_data_t *d, uint16_t i_ca)
{
    uint16_t lo = d->i_min_ca > CCB_I_FLOOR_CA ? d->i_min_ca : CCB_I_FLOOR_CA;
    uint16_t hi = d->i_max_ca ? d->i_max_ca : UINT16_MAX;
    uint16_t q = (uint16_t)(i_ca / STEP_I_CA * STEP_I_CA);
    if (q > hi) q = hi;
    if (q < lo) q = lo;
    return q;
}

uint16_t ccb_quantize_v(const ccb_data_t *d, uint16_t v_cv)
{
    uint16_t q = (uint16_t)(v_cv / 10u * 10u);
    if (d->v_max_cv && q > d->v_max_cv) q = d->v_max_cv;
    return (q == 0 || q < d->v_min_cv) ? 0 : q;
}

void ccb_set_target(ccb_t *c, uint16_t v_cv, uint16_t i_ca)
{
    c->want      = true;
    c->want_v_cv = v_cv;
    c->want_i_ca = i_ca;
}

void ccb_clear_target(ccb_t *c)
{
    c->want = c->wait_read = c->read_sent = c->confirmed = false;
    c->unconf_ms = 0;
    if (c->err == CCB_ERR_RANGE) c->err = CCB_ERR_NONE;
}

void ccb_request_power(ccb_t *c, bool on) { c->power_req = on ? 1 : 0; }

bool ccb_output_off(uint8_t s) { return s == 4 || s == 43; }

// 目標換算成要寫的值；false = 現在不能寫（還沒讀到設定、或電壓低於下限）
static bool target_values(const ccb_t *c, uint16_t *v, uint16_t *i)
{
    if (!c->want || !c->d.settings_known) return false;
    *v = c->want_v_cv ? ccb_quantize_v(&c->d, c->want_v_cv) : c->d.set_v_cv;
    *i = ccb_quantize_i(&c->d, c->want_i_ca);
    return *v != 0;
}

bool ccb_target_ok(const ccb_t *c)
{
    if (c->state != CCB_READY || !c->d.live_ok) return false;
    if (!c->want) return true;
    uint16_t v, i;
    if (!target_values(c, &v, &i) || !c->confirmed) return false;
    // 正在等調高的間隔：控制板上的電流比目標低，安全，算就緒
    return near16(v, c->sent_v_cv) && c->sent_i_ca <= i;
}

static size_t put(ccb_t *c, uint32_t now_ms, uint8_t *out, const void *src, size_t n)
{
    memcpy(out, src, n);
    c->last_tx_ms = now_ms;
    return n;
}

static size_t tick_control(ccb_t *c, uint32_t now, uint8_t *out)
{
    uint16_t v, i;
    if (!c->want) return 0;
    if (!target_values(c, &v, &i)) {
        // 電壓低於下限：不寫、也不說就緒（狀態機就不會閉合主繼電器），讓使用者看到原因
        if (c->d.settings_known) c->err = CCB_ERR_RANGE;
        return 0;
    }
    if (c->err == CCB_ERR_RANGE) c->err = CCB_ERR_NONE;

    bool have_sent = c->confirmed || c->wait_read || c->unconf_ms != 0;
    bool same      = have_sent && v == c->sent_v_cv && i == c->sent_i_ca;
    // 剛連上，控制板上的設定本來就是目標：不用寫
    if (!have_sent && near16(v, c->d.set_v_cv) && near16(i, c->d.set_i_ca)) {
        c->sent_v_cv = v;
        c->sent_i_ca = i;
        c->confirmed = true;
        return 0;
    }

    bool write = false;
    if (!same) {
        bool raise = have_sent && (i > c->sent_i_ca || v > c->sent_v_cv) && i >= c->sent_i_ca;
        // 調低馬上寫；調高要隔開，車端請求上下抖動時才不會一直寫（寫入會不會進 Flash 還不知道）
        write = !raise || (!c->wait_read && (!c->confirmed || now - c->raise_ms >= CCB_RAISE_GAP_MS));
    } else if (!c->confirmed && !c->wait_read) {
        write = true;                      // 讀回不符或讀回逾時：重寫
    }

    if (c->unconf_ms && now - c->unconf_ms >= CCB_CONFIRM_TMO_MS) {
        fail(c, CCB_ERR_SET);
        return 0;
    }
    if (write) {
        uint8_t b[10] = { 0xA8, c->d.group, 0, 0, (uint8_t)(v >> 8), (uint8_t)v,
                          0, 0, (uint8_t)(i >> 8), (uint8_t)i };
        if (!have_sent || i > c->sent_i_ca) c->raise_ms = now;
        c->sent_v_cv = v;
        c->sent_i_ca = i;
        c->write_ms  = now;
        c->wait_read = true;
        c->read_sent = false;
        c->confirmed = false;
        if (!c->unconf_ms) c->unconf_ms = now ? now : 1u;
        c->n_writes++;
        return put(c, now, out, b, sizeof b);
    }
    if (c->wait_read && !c->read_sent && now - c->write_ms >= CCB_READBACK_MS) {
        c->read_sent = true;
        c->read_ms   = now;
        return put(c, now, out, "\xFF", 1);
    }
    if (c->wait_read && c->read_sent && now - c->read_ms >= CCB_READBACK_TMO_MS) c->wait_read = false;
    if (c->confirmed && now - c->recheck_ms >= CCB_RECHECK_MS) {
        c->recheck_ms = now;
        return put(c, now, out, "\xFF", 1);
    }
    return 0;
}

size_t ccb_tick(ccb_t *c, uint32_t now, uint8_t *out)
{
    if (c->drop) return 0;
    if (c->state == CCB_READY && now - c->d.live_ms >= CCB_LIVE_TIMEOUT_MS) {
        fail(c, CCB_ERR_NO_DATA);
        return 0;
    }
    if (c->state == CCB_LOGIN && now - c->state_ms >= CCB_LOGIN_TIMEOUT_MS) {
        fail(c, CCB_ERR_LOGIN_TMO);
        return 0;
    }
    if (now - c->last_tx_ms < CCB_TX_GAP_MS) return 0;

    switch (c->state) {
    case CCB_HELLO:
        if (c->hello_step == 0) { c->hello_step = 1; return put(c, now, out, "\xA0\xEE", 2); }
        if (c->hello_step == 1) { c->hello_step = 2; return put(c, now, out, "\xEE", 1); }
        {
            uint8_t b[CCB_TX_MAX];
            size_t  l = strlen(c->pass);
            b[0] = 0xFF;
            memcpy(b + 1, c->pass, l);
            c->state    = CCB_LOGIN;
            c->state_ms = now;
            return put(c, now, out, b, 1 + l);
        }
    case CCB_READY: {
        // 只會寫 A8（電壓、電流）和 A6（手動開關輸出）；其他設定一律不碰
        size_t n = tick_control(c, now, out);
        if (n || c->drop) return n;
        if (c->power_req >= 0) {
            uint8_t b[2] = { 0xA6, (uint8_t)c->power_req };
            c->power_req = -1;
            return put(c, now, out, b, 2);
        }
        return 0;
    }
    default:
        return 0;
    }
}

const char *ccb_state_text(uint8_t s)
{
    switch (s) {
    case 0:  return "等待接入電池";
    case 1:  case 56: return "輸出中";
    case 2:  return "第二段輸出";
    case 3:  case 57: return "已完成";
    case 4:  case 43: return "輸出已關閉";
    case 5:  return "預充";
    case 40: return "預約等待";
    case 44: case 45: case 58: return "過熱停止";
    case 50: return "中止";
    case 51: return "錯誤";
    case 52: case 53: return "交握中";
    case 54: return "等待輸出達到設定電壓";
    case 55: return "就緒";
    case 59: return "絕緣測試";
    default: return "其他";
    }
}
