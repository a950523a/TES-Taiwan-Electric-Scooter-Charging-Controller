#include "services/esphome_api.h"
#include <string.h>

enum {
    MSG_HELLO_REQ = 1,  MSG_HELLO_RESP = 2,
    MSG_CONNECT_REQ = 3, MSG_CONNECT_RESP = 4,     // 新版 HA 不再送，舊版要回
    MSG_DISCONNECT_REQ = 5, MSG_DISCONNECT_RESP = 6,
    MSG_PING_REQ = 7,   MSG_PING_RESP = 8,
    MSG_INFO_REQ = 9,   MSG_INFO_RESP = 10,
    MSG_LIST_REQ = 11,  MSG_LIST_SWITCH = 17, MSG_LIST_DONE = 19,
    MSG_SUB_STATES = 20,
    MSG_SWITCH_STATE = 26, MSG_SWITCH_CMD = 33,
};

#define API_MAJOR 1
#define API_MINOR 10
#define COMPAT_VERSION "2025.1.0"        // esphome_version：這份實作對照的 ESPHome 版本
#define PROJECT_NAME   "Turtle Power.TES Charger"   // 「廠商.型號」，HA 拆開顯示
#define SWITCH_KEY     0x54455331u       // 固定值；改了 HA 會當成另一個實體

// ── protobuf 寫入 ────────────────────────────────────────────────────────────
typedef struct { uint8_t b[384]; size_t n; bool over; } buf_t;

static void put(buf_t *o, const void *d, size_t n)
{
    if (o->n + n > sizeof o->b) { o->over = true; return; }
    memcpy(o->b + o->n, d, n);
    o->n += n;
}
static void put_varint(buf_t *o, uint32_t v)
{
    uint8_t t[5]; size_t n = 0;
    do { t[n] = (uint8_t)(v & 0x7F); v >>= 7; if (v) t[n] |= 0x80; n++; } while (v);
    put(o, t, n);
}
static void f_uint(buf_t *o, uint32_t field, uint32_t v)
{
    if (!v) return;                       // proto3：預設值不送
    put_varint(o, field << 3);
    put_varint(o, v);
}
static void f_str(buf_t *o, uint32_t field, const char *s)
{
    size_t n = strlen(s);
    if (!n) return;
    put_varint(o, field << 3 | 2);
    put_varint(o, (uint32_t)n);
    put(o, s, n);
}
static void f_fixed32(buf_t *o, uint32_t field, uint32_t v)
{
    uint8_t t[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    put_varint(o, field << 3 | 5);
    put(o, t, 4);
}

static bool send_msg(const esphome_io_t *io, uint32_t type, const buf_t *body)
{
    static const uint8_t zero = 0;
    buf_t o = { .n = 0 };
    size_t n = body ? body->n : 0;
    if (body && body->over) return false;
    put(&o, &zero, 1);
    put_varint(&o, (uint32_t)n);
    put_varint(&o, type);
    if (n) put(&o, body->b, n);
    return !o.over && io->send(io->user, o.b, o.n);
}

// ── protobuf 讀取 ────────────────────────────────────────────────────────────
// 1 = 成功，0 = 資料還不夠，-1 = 格式錯
static int get_varint(const uint8_t *p, size_t len, size_t *pos, uint32_t *v)
{
    uint32_t r = 0;
    for (int i = 0; i < 5; i++) {
        if (*pos + (size_t)i >= len) return 0;
        uint8_t b = p[*pos + (size_t)i];
        r |= (uint32_t)(b & 0x7F) << (7 * i);
        if (!(b & 0x80)) { *pos += (size_t)i + 1; *v = r; return 1; }
    }
    return -1;
}

static bool parse_switch(const uint8_t *p, size_t len, uint32_t *key, bool *on)
{
    size_t pos = 0;
    *key = 0; *on = false;                // 關 = false 是預設值，不會出現在內容裡
    while (pos < len) {
        uint32_t tag, v;
        if (get_varint(p, len, &pos, &tag) != 1) return false;
        switch (tag & 7) {
        case 0:
            if (get_varint(p, len, &pos, &v) != 1) return false;
            if (tag >> 3 == 2) *on = v != 0;
            break;
        case 5:
            if (len - pos < 4) return false;
            if (tag >> 3 == 1) *key = (uint32_t)p[pos] | (uint32_t)p[pos + 1] << 8 |
                                      (uint32_t)p[pos + 2] << 16 | (uint32_t)p[pos + 3] << 24;
            pos += 4;
            break;
        case 1:
            if (len - pos < 8) return false;
            pos += 8;
            break;
        case 2:
            if (get_varint(p, len, &pos, &v) != 1 || v > len - pos) return false;
            pos += v;
            break;
        default:
            return false;
        }
    }
    return true;
}

// ── 連線 ─────────────────────────────────────────────────────────────────────
void esphome_conn_init(esphome_conn_t *c)
{
    c->len = 0;
    c->hello = c->subscribed = false;
}

bool esphome_conn_push_state(const esphome_conn_t *c, const esphome_io_t *io, bool on)
{
    if (!c->subscribed) return true;
    buf_t b = { .n = 0 };
    f_fixed32(&b, 1, SWITCH_KEY);
    f_uint(&b, 2, on);
    return send_msg(io, MSG_SWITCH_STATE, &b);
}

static bool on_message(esphome_conn_t *c, const esphome_info_t *info, const esphome_io_t *io,
                       uint32_t type, const uint8_t *p, size_t len)
{
    buf_t b = { .n = 0 };
    if (!c->hello && type != MSG_HELLO_REQ) return false;

    switch (type) {
    case MSG_HELLO_REQ:
        c->hello = true;
        f_uint(&b, 1, API_MAJOR);
        f_uint(&b, 2, API_MINOR);
        f_str(&b, 3, "TES Charger");
        f_str(&b, 4, info->name);
        return send_msg(io, MSG_HELLO_RESP, &b);

    case MSG_CONNECT_REQ:                 // 沒有密碼：invalid_password = false
        return send_msg(io, MSG_CONNECT_RESP, NULL);

    case MSG_DISCONNECT_REQ:
        send_msg(io, MSG_DISCONNECT_RESP, NULL);
        return false;

    case MSG_PING_REQ:
        return send_msg(io, MSG_PING_RESP, NULL);

    case MSG_INFO_REQ:
        f_str(&b, 2, info->name);
        f_str(&b, 3, info->mac);
        f_str(&b, 4, COMPAT_VERSION);
        f_str(&b, 6, "ESP32-S3");
        f_str(&b, 8, PROJECT_NAME);
        f_str(&b, 9, info->version);
        f_uint(&b, 10, 80);               // HA 的「前往裝置」連到我們的網頁
        f_str(&b, 12, "Turtle Power");
        f_str(&b, 13, info->friendly_name);
        return send_msg(io, MSG_INFO_RESP, &b);

    case MSG_LIST_REQ:
        f_str(&b, 1, "charging");         // object_id：HA 用它認實體，不要改
        f_fixed32(&b, 2, SWITCH_KEY);
        f_str(&b, 3, "充電");
        f_str(&b, 5, "mdi:ev-station");
        return send_msg(io, MSG_LIST_SWITCH, &b) && send_msg(io, MSG_LIST_DONE, NULL);

    case MSG_SUB_STATES:
        c->subscribed = true;
        return esphome_conn_push_state(c, io, io->get_state(io->user));

    case MSG_SWITCH_CMD: {
        uint32_t key; bool on;
        if (!parse_switch(p, len, &key, &on)) return false;
        if (key == SWITCH_KEY) io->command(io->user, on);
        return true;
    }
    default:
        return true;                      // 其他功能（log、時間、服務……）我們沒有，不回
    }
}

bool esphome_conn_feed(esphome_conn_t *c, const esphome_info_t *info, const esphome_io_t *io,
                       const uint8_t *data, size_t len)
{
    while (len) {
        size_t n = sizeof c->rx - c->len;
        if (n == 0) return false;         // 緩衝滿了還湊不成一則訊息（varint 故意寫很長）
        if (n > len) n = len;
        memcpy(c->rx + c->len, data, n);
        c->len += n; data += n; len -= n;

        size_t used = 0;
        while (used < c->len) {
            // 第一個 byte 不是 0：對方要求加密（0x01），或根本不是這個協定（瀏覽器的 "POST /..."）
            if (c->rx[used] != 0) return false;
            size_t pos = used + 1;
            uint32_t size, type;
            int r = get_varint(c->rx, c->len, &pos, &size);
            if (r > 0) r = get_varint(c->rx, c->len, &pos, &type);
            if (r < 0) return false;
            if (r == 0) break;
            if (size > sizeof c->rx - 8) return false;
            if (c->len - pos < size) break;
            if (!on_message(c, info, io, type, c->rx + pos, size)) return false;
            used = pos + size;
        }
        memmove(c->rx, c->rx + used, c->len - used);
        c->len -= used;
    }
    return true;
}
