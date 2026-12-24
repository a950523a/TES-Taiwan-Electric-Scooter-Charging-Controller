#include "services/vehicle_ext.h"
#include <stdio.h>
#include <string.h>

#define LOG_MAX_PER_ID 6
enum { S500 = 0, S501, S5F0, STD_SLOTS };

// 標準訊框裡，哪些 bit 屬於規範沒定義的部分
static const uint8_t EXT_MASK[STD_SLOTS][8] = {
    [S500] = { 0xC0, 0xF0, 0, 0, 0, 0, 0, 0 },
    [S501] = { 0, 0, 0, 0, 0, 0, 0xFF, 0xFF },
    [S5F0] = { 0xFC, 0xFF, 0, 0, 0, 0, 0xFF, 0xFF },
};

void vehicle_ext_clear(vehicle_ext_t *t)
{
    memset(t, 0, sizeof *t);
    t->f[S500].id = 0x500;
    t->f[S501].id = 0x501;
    t->f[S5F0].id = 0x5F0;
    t->n = STD_SLOTS;
}

static uint16_t u16le(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

vehicle_ext_event_t vehicle_ext_feed(vehicle_ext_t *t, uint32_t id, const uint8_t *data,
                                     uint8_t dlc, uint32_t now_ms)
{
    if (dlc > 8) dlc = 8;
    int i = 0;
    while (i < t->n && t->f[i].id != id) i++;
    if (i == t->n) {
        if (t->n >= VEHICLE_EXT_FRAMES) { t->dropped++; return VEHICLE_EXT_NONE; }
        t->f[t->n++].id = id;
    }
    vehicle_ext_frame_t *f = &t->f[i];

    uint8_t d[8] = {0};
    memcpy(d, data, dlc);

    uint8_t diff = 0;          // 這一幀和上一幀不同的 byte
    bool    ext  = false;      // 非標準的部分有沒有東西要記
    for (int b = 0; b < 8; b++) {
        uint8_t x = d[b] ^ f->data[b];
        uint8_t m = i < STD_SLOTS ? EXT_MASK[i][b] : 0xFF;
        if (f->count && x) diff |= (uint8_t)(1u << b);
        if (x & m) ext = true;              // 第一幀的 f->data 是 0，所以標準訊框只有非 0 才算
    }
    bool first = f->count == 0;
    f->changed |= diff;
    f->dlc = dlc;
    memcpy(f->data, d, 8);
    f->count++;
    f->last_ms = now_ms;

    if (i == S500 && u16le(d + 6) > t->max_voltage_01v) t->max_voltage_01v = u16le(d + 6);
    if (i == S501 && d[0]) t->seq = d[0];
    if (i == S5F0) {
        if (u16le(d + 2) > t->max_current_01a) t->max_current_01a = u16le(d + 2);
        if (u16le(d + 4)) t->maker = u16le(d + 4);
    }

    if (i >= STD_SLOTS && first) { f->logged = 1; return VEHICLE_EXT_NEW; }
    if (ext && f->logged < LOG_MAX_PER_ID) { f->logged++; return VEHICLE_EXT_CHANGED; }
    return VEHICLE_EXT_NONE;
}

static const vehicle_ext_frame_t *find(const vehicle_ext_t *t, uint32_t id)
{
    for (int i = 0; i < t->n; i++)
        if (t->f[i].id == id && t->f[i].count) return &t->f[i];
    return NULL;
}

// 全部可列印才當成文字；結尾的 0x00／0xFF／空白是填充，去掉
static void to_text(const uint8_t *b, char *out)
{
    int n = 16;
    while (n > 0 && (b[n - 1] == 0x00 || b[n - 1] == 0xFF || b[n - 1] == ' ')) n--;
    out[0] = 0;
    for (int i = 0; i < n; i++)
        if (b[i] < 0x20 || b[i] > 0x7E) return;
    memcpy(out, b, (size_t)n);
    out[n] = 0;
}

static bool join(const vehicle_ext_t *t, uint32_t lo, uint8_t *out, char *text)
{
    const vehicle_ext_frame_t *a = find(t, lo), *b = find(t, lo + 1);
    if (!a || !b) return false;
    memcpy(out, a->data, 8);
    memcpy(out + 8, b->data, 8);
    to_text(out, text);
    return true;
}

void vehicle_ext_decode(const vehicle_ext_t *t, vehicle_ext_decoded_t *o)
{
    memset(o, 0, sizeof *o);
    o->has_vid = join(t, 0x580, o->vid, o->vid_text);
    o->has_pid = join(t, 0x582, o->pid, o->pid_text);
    o->r500_fault  = t->f[S500].data[0] & EXT_MASK[S500][0];
    o->r500_status = t->f[S500].data[1] & EXT_MASK[S500][1];
    memcpy(o->s501, t->f[S501].data + 6, 2);
    o->r5f0_flags  = t->f[S5F0].data[0] & EXT_MASK[S5F0][0];
    o->s5f0_1      = t->f[S5F0].data[1];
    memcpy(o->s5f0_67, t->f[S5F0].data + 6, 2);
}

// 整個 byte 都非標準才用 changed 判斷；和標準位元共用的 byte 變動多半是標準旗標造成的
static void byte_hex(const vehicle_ext_frame_t *f, int b, char *out)
{
    if (f->changed & (1u << b)) strcpy(out, "--");
    else snprintf(out, 3, "%02X", f->data[b]);
}

void vehicle_ext_signature(const vehicle_ext_t *t, char *out, size_t n)
{
    vehicle_ext_decoded_t d;
    vehicle_ext_decode(t, &d);
    char a6[3], a7[3], b1[3], b6[3], b7[3];
    byte_hex(&t->f[S501], 6, a6); byte_hex(&t->f[S501], 7, a7);
    byte_hex(&t->f[S5F0], 1, b1); byte_hex(&t->f[S5F0], 6, b6); byte_hex(&t->f[S5F0], 7, b7);
    int k = snprintf(out, n, "M%u S%u V%u I%u R%02X.%02X A%s%s B%02X.%s.%s%s",
                     t->maker, t->seq, t->max_voltage_01v, t->max_current_01a,
                     d.r500_fault, d.r500_status, a6, a7, d.r5f0_flags, b1, b6, b7);
    // ID 由小到大，和收到的先後無關
    uint32_t last = 0;
    for (int c = STD_SLOTS; c < t->n && k > 0 && (size_t)k < n; c++) {
        uint32_t best = UINT32_MAX;
        for (int i = STD_SLOTS; i < t->n; i++)
            if ((c == STD_SLOTS || t->f[i].id > last) && t->f[i].id < best) best = t->f[i].id;
        k += snprintf(out + k, n - (size_t)k, "%s%lX", c == STD_SLOTS ? " X" : ",", (unsigned long)best);
        last = best;
    }
}

// ── 全域的那一份 ─────────────────────────────────────────────────────────────
#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
#define LOCK()   taskENTER_CRITICAL(&s_mux)
#define UNLOCK() taskEXIT_CRITICAL(&s_mux)
#else
#define LOCK()
#define UNLOCK()
#endif

static vehicle_ext_t s_t = {
    .f = { [S500] = { .id = 0x500 }, [S501] = { .id = 0x501 }, [S5F0] = { .id = 0x5F0 } },
    .n = STD_SLOTS,
};

void vehicle_ext_session_start(void)
{
    LOCK();
    vehicle_ext_clear(&s_t);
    UNLOCK();
}

vehicle_ext_event_t vehicle_ext_note(uint32_t id, const uint8_t *data, uint8_t dlc, uint32_t now_ms)
{
    LOCK();
    vehicle_ext_event_t e = vehicle_ext_feed(&s_t, id, data, dlc, now_ms);
    UNLOCK();
    return e;
}

void vehicle_ext_get(vehicle_ext_t *out)
{
    LOCK();
    *out = s_t;
    UNLOCK();
}
