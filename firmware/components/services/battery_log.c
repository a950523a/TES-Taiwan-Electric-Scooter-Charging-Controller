#include "services/battery_log.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define FRESH_MS      2000     // 0x625 超過這麼久沒更新就不用
#define V_TOL         6.0f     // 0x625 總電壓與充電樁量到的容許差（實測 10 A 時差 1.2 V，是線路壓降）
#define MISMATCH_MAX  5        // 連續幾秒對不上就判定不是這個格式
#define CAP_MIN_SPAN  10       // SOC 至少跳這麼多格才推算容量
#define STEP_MIN_A    3.0f     // 電流變化至少這麼多才算內阻
#define STEP_WAIT_S   20       // 電源升電流約 15 秒才到位（實測），太早看會偏低
#define I_STABLE_A    0.5f

_Static_assert(sizeof(batt_rec_t) == 24 && sizeof(batt_t) == 20 && sizeof(batt_book_t) == 700,
               "batt_book_t is an NVS blob: changing it needs a migration");

// 編號會進 JSON 與網頁，只收這些字
#define ID_CHARS "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-_."

static const vehicle_ext_frame_t *find(const vehicle_ext_t *t, uint32_t id)
{
    for (int i = 0; i < t->n && i < VEHICLE_EXT_FRAMES; i++)
        if (t->f[i].id == id && t->f[i].count && t->f[i].dlc == 8) return &t->f[i];
    return NULL;
}

bool batt_parse_id(const vehicle_ext_t *t, char out[BATT_ID_LEN])
{
    out[0] = 0;
    const vehicle_ext_frame_t *a = find(t, 0x623), *b = find(t, 0x624);
    if (!a || !b) return false;
    uint8_t d[16];
    memcpy(d, a->data, 8);
    memcpy(d + 8, b->data, 8);
    int n = 16;
    while (n > 0 && (d[n - 1] == 0 || d[n - 1] == ' ' || d[n - 1] == 0xFF)) n--;
    if (n < 6) return false;
    for (int i = 0; i < n; i++) if (!d[i] || !strchr(ID_CHARS, d[i])) return false;
    memcpy(out, d, (size_t)n);
    out[n] = 0;
    return true;
}

bool batt_id_ok(const char *id)
{
    size_t n = strlen(id);
    return n >= 6 && n < BATT_ID_LEN && strspn(id, ID_CHARS) == n;
}

void batt_acc_start(batt_acc_t *a)
{
    memset(a, 0, sizeof *a);
    a->temp_max = INT8_MIN;
}

// 末兩位的差，考慮 99 → 0
static float wrap50(float d)
{
    while (d > 50.0f) d -= 100.0f;
    while (d < -50.0f) d += 100.0f;
    return d;
}

static void rcell_tick(batt_acc_t *a, float mv, float amp)
{
    if (a->step_s) {                                   // 電流變過，等它穩定 STEP_WAIT_S 秒
        a->hold = fabsf(amp - a->last_i) <= I_STABLE_A ? (uint8_t)(a->hold + 1) : 0;
        if (++a->step_s > STEP_WAIT_S) {
            float di = amp - a->ref_i, dv = wrap50(mv - a->ref_mv);
            // 取電流變化最大的那一次；電流變小時 di、dv 都是負的，一樣能算
            if (a->hold >= 5 && fabsf(di) >= STEP_MIN_A && fabsf(di) > fabsf(a->best_di) + 0.5f && dv / di > 0.0f) {
                a->best_di = di;
                a->rcell   = dv / di;                  // mV ÷ A = mΩ
            }
            a->step_s = 0;
            a->hold = 0;
            a->ref_ok = false;
        }
    } else if (a->ref_ok && fabsf(amp - a->ref_i) > I_STABLE_A) {
        a->step_s = 1;
        a->hold = 0;
    }
    if (!a->step_s) {                                  // 穩定時一直更新基準
        a->ref_ok = true;
        a->ref_i  = amp;
        a->ref_mv = mv;
    }
    a->last_i = amp;
}

void batt_acc_tick(batt_acc_t *a, const vehicle_ext_t *t, uint32_t now_ms, bool charging, uint8_t soc,
                   float volt, float amp, float ah, bool measured)
{
    if (!charging) amp = 0.0f;
    if (!a->id[0]) batt_parse_id(t, a->id);

    if (charging && soc > 0 && soc <= 100) {
        if (!a->have_soc) {
            a->have_soc = true;
            a->soc0 = a->soc = soc;
            a->measured = true;
        } else if (soc != a->soc) {
            // 剛好跳格的那一刻 SOC 才是準的，起點也要等第一次跳格
            if (soc == a->soc + 1) {
                if (!a->edge_a) { a->edge_a = true; a->soc_a = soc; a->ah_a = ah; }
                a->soc_b = soc;
                a->ah_b  = ah;
            } else {
                a->edge_a = false;                     // 跳了好幾格：BMS 自己校正，之前的不能接著算
                a->soc_a = a->soc_b = 0;
            }
            a->soc = soc;
        }
        a->ah = ah;
        if (!measured) a->measured = false;
    }

    const vehicle_ext_frame_t *f = find(t, 0x625);
    if (a->bad || !f || (uint32_t)(now_ms - f->last_ms) > FRESH_MS) return;
    float   pack = (float)(f->data[1] | f->data[2] << 8) / 10.0f;
    uint8_t hi = f->data[4], lo = f->data[5];
    if (pack == 0.0f) return;                          // 剛通訊的頭幾幀是 0
    if (volt < 20.0f || !charging) {
        // 繼電器還沒接，充電樁量到的不是電池電壓，不比對；只留一筆 0 A 的基準給內阻用
        if (hi < 100 && lo < 100) rcell_tick(a, (float)lo + (float)((hi + 100 - lo) % 100) / 2.0f, 0.0f);
        return;
    }
    if (fabsf(pack - volt) > V_TOL || hi > 99 || lo > 99) {
        if (++a->mismatch >= MISMATCH_MAX) a->bad = true;
        return;
    }
    a->mismatch = 0;

    uint8_t dv = (uint8_t)((hi + 100 - lo) % 100);
    if (dv > a->dv_max) { a->dv_max = dv; a->dv_soc = soc; }
    int temp = f->data[6];
    if (temp <= 120 && temp > a->temp_max) a->temp_max = (int8_t)temp;
    rcell_tick(a, (float)lo + (float)dv / 2.0f, amp);
}

static uint16_t clamp16(float v) { return v <= 0.0f ? 0 : v >= 65535.0f ? 65535 : (uint16_t)(v + 0.5f); }

bool batt_acc_finish(const batt_acc_t *a, batt_rec_t *o)
{
    memset(o, 0, sizeof *o);
    if (a->bad || !a->id[0] || !a->have_soc || a->ah < 0.1f || a->temp_max == INT8_MIN) return false;
    o->ah_100 = clamp16(a->ah * 100.0f);
    o->soc0   = a->soc0;
    o->soc1   = a->soc;
    if (a->edge_a && a->soc_b >= a->soc_a + CAP_MIN_SPAN)
        o->cap_10 = clamp16((a->ah_b - a->ah_a) * 1000.0f / (float)(a->soc_b - a->soc_a));
    o->rcell_100 = clamp16(a->rcell * 100.0f);
    o->dv_max    = a->dv_max;
    o->dv_soc    = a->dv_soc;
    o->temp_max  = a->temp_max;
    o->flags     = a->measured ? BATT_F_MEASURED : 0;
    return true;
}

static void drop_rec(batt_book_t *b, int i)
{
    memmove(&b->rec[i], &b->rec[i + 1], (size_t)(b->n_rec - 1 - i) * sizeof b->rec[0]);
    b->n_rec--;
}

static void drop_batt(batt_book_t *b, uint8_t k)
{
    for (int i = b->n_rec - 1; i >= 0; i--) {
        if (b->rec[i].batt == k) drop_rec(b, i);
        else if (b->rec[i].batt > k) b->rec[i].batt--;
    }
    memmove(&b->batt[k], &b->batt[k + 1], (size_t)(b->n_batt - 1 - k) * sizeof b->batt[0]);
    b->n_batt--;
}

// 找這顆電池，沒有就新增（滿了丟最久沒充的）
static int batt_slot(batt_book_t *b, const char *id)
{
    int k = 0;
    while (k < b->n_batt && strcmp(b->batt[k].id, id)) k++;
    if (k == b->n_batt) {
        if (b->n_batt == BATT_MAX) {
            // 最久沒充的 = 最新一筆排最前面的；一筆紀錄都沒有的更先丟
            int last[BATT_MAX], old = 0;
            for (int i = 0; i < BATT_MAX; i++) last[i] = -1;
            for (int i = 0; i < b->n_rec; i++) last[b->rec[i].batt] = i;
            for (int i = 1; i < BATT_MAX; i++) if (last[i] < last[old]) old = i;
            drop_batt(b, (uint8_t)old);
        }
        k = b->n_batt++;
        memset(&b->batt[k], 0, sizeof b->batt[k]);
        snprintf(b->batt[k].id, sizeof b->batt[k].id, "%s", id);
    }
    return k;
}

void batt_book_set_rated(batt_book_t *b, const char *id, uint16_t rated_10)
{
    b->batt[batt_slot(b, id)].rated_10 = rated_10;
}

void batt_book_add(batt_book_t *b, const char *id, const batt_rec_t *r)
{
    int k = batt_slot(b, id);
    if (b->n_rec == BATT_RECS) {
        // 滿了：丟「紀錄最多的那顆」最舊的一筆，常充的電池才不會把別顆擠光
        int cnt[BATT_MAX] = {0}, most = 0, i = 0;
        for (int j = 0; j < b->n_rec; j++) cnt[b->rec[j].batt]++;
        for (int j = 1; j < b->n_batt; j++) if (cnt[j] > cnt[most]) most = j;
        while (b->rec[i].batt != most) i++;
        drop_rec(b, i);
    }
    b->rec[b->n_rec] = *r;
    b->rec[b->n_rec].batt = (uint8_t)k;
    b->n_rec++;
}

// 門檻是抓的，還沒有真的老化電池可以對：至少 4 筆，最近兩筆的平均比最早兩筆高出 1.5 倍（內阻）
// 或 2 倍且超過 30 mV（壓差）才提醒
uint8_t batt_book_warn(const batt_book_t *b, int k)
{
    float r[BATT_RECS], v[BATT_RECS];
    int nr = 0, nv = 0;
    for (int i = 0; i < b->n_rec; i++) {
        if (b->rec[i].batt != k) continue;
        if (b->rec[i].rcell_100) r[nr++] = b->rec[i].rcell_100;
        v[nv++] = b->rec[i].dv_max;
    }
    uint8_t w = 0;
    if (nr >= 4 && r[nr - 1] + r[nr - 2] > 1.5f * (r[0] + r[1])) w |= BATT_WARN_R;
    if (nv >= 4 && v[nv - 1] + v[nv - 2] > 60.0f && v[nv - 1] + v[nv - 2] > 2.0f * (v[0] + v[1])) w |= BATT_WARN_DV;
    return w;
}

bool batt_book_valid(const batt_book_t *b)
{
    if (b->n_batt > BATT_MAX || b->n_rec > BATT_RECS) return false;
    for (int i = 0; i < b->n_batt; i++) if (!memchr(b->batt[i].id, 0, BATT_ID_LEN)) return false;
    for (int i = 0; i < b->n_rec; i++) if (b->rec[i].batt >= b->n_batt) return false;
    return true;
}

// ── 全域的那一份 ─────────────────────────────────────────────────────────────
#ifdef ESP_PLATFORM
#include "hal/hal_nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define NVS_NS  "tes_batt"
#define NVS_KEY "book"

static const char       *TAG = "battery_log";
static batt_book_t       s_book;           // s_lock 保護
static SemaphoreHandle_t s_lock;
static batt_acc_t        s_acc;            // 只有 task_tes_sm 用
static portMUX_TYPE      s_mux = portMUX_INITIALIZER_UNLOCKED;
static struct { bool ready; char id[BATT_ID_LEN]; batt_rec_t rec; } s_done;   // s_mux 保護：交給 task_log
static char              s_cur[BATT_ID_LEN];                                  // s_mux 保護

void battery_log_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    batt_acc_start(&s_acc);
    size_t len = sizeof s_book;
    if (hal_nvs_get_blob(NVS_NS, NVS_KEY, &s_book, &len) != ESP_OK || len != sizeof s_book || !batt_book_valid(&s_book))
        memset(&s_book, 0, sizeof s_book);
    ESP_LOGI(TAG, "%u batteries, %u records", s_book.n_batt, s_book.n_rec);
}

static void set_cur(const char *id)
{
    taskENTER_CRITICAL(&s_mux);
    memcpy(s_cur, id, BATT_ID_LEN);
    taskEXIT_CRITICAL(&s_mux);
}

void battery_log_session_start(void)
{
    batt_acc_start(&s_acc);
    set_cur(s_acc.id);
}

void battery_log_tick(uint32_t now_ms, bool charging, uint8_t soc, float volt, float amp, float ah, bool measured)
{
    static vehicle_ext_t t;                // 約 330 bytes，不放 task 的 stack
    vehicle_ext_get(&t);
    bool had = s_acc.id[0] != 0;
    batt_acc_tick(&s_acc, &t, now_ms, charging, soc, volt, amp, ah, measured);
    if (!had && s_acc.id[0]) set_cur(s_acc.id);
}

void battery_log_session_end(uint32_t session_id, bool approx)
{
    batt_rec_t r;
    if (!batt_acc_finish(&s_acc, &r)) return;
    r.session_id = session_id;
    if (approx) r.flags |= BATT_F_APPROX;
    taskENTER_CRITICAL(&s_mux);
    s_done.ready = true;
    memcpy(s_done.id, s_acc.id, BATT_ID_LEN);
    s_done.rec = r;
    taskEXIT_CRITICAL(&s_mux);
}

static bool save_locked(void)
{
    esp_err_t err = hal_nvs_set_blob(NVS_NS, NVS_KEY, &s_book, sizeof s_book);
    if (err != ESP_OK) ESP_LOGW(TAG, "NVS write failed: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

void battery_log_save(uint32_t start_epoch)
{
    char id[BATT_ID_LEN];
    batt_rec_t r;
    taskENTER_CRITICAL(&s_mux);
    bool ready = s_done.ready;
    s_done.ready = false;
    memcpy(id, s_done.id, sizeof id);
    r = s_done.rec;
    taskEXIT_CRITICAL(&s_mux);
    if (!ready) return;
    r.start_epoch = start_epoch;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    batt_book_add(&s_book, id, &r);
    save_locked();
    xSemaphoreGive(s_lock);
}

void battery_log_set_epoch(uint32_t session_id, uint32_t start_epoch)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < s_book.n_rec; i++) {
        if (s_book.rec[i].session_id == session_id && s_book.rec[i].start_epoch == 0) {
            s_book.rec[i].start_epoch = start_epoch;
            save_locked();
            break;
        }
    }
    xSemaphoreGive(s_lock);
}

void battery_log_get(batt_book_t *out, char cur_id[BATT_ID_LEN])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_book;
    xSemaphoreGive(s_lock);
    taskENTER_CRITICAL(&s_mux);
    memcpy(cur_id, s_cur, BATT_ID_LEN);
    taskEXIT_CRITICAL(&s_mux);
}

bool battery_log_set_rated(const char *id, uint16_t rated_10)
{
    if (!batt_id_ok(id)) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    batt_book_set_rated(&s_book, id, rated_10);
    bool ok = save_locked();
    xSemaphoreGive(s_lock);
    return ok;
}
#endif
