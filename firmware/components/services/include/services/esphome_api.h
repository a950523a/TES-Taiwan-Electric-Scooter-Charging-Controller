#pragma once
// esphome_api.h — ESPHome native API 的伺服端（明文版），只有一個開關「充電」
//
// 純邏輯：吃位元組、吐位元組，不碰 socket／FreeRTOS（主機測試 firmware/test/test_esphome_api.c）。
// 訊框：0x00、varint 長度、varint 訊息代碼、protobuf 內容。代碼與欄位編號照 ESPHome 的 api.proto。

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ESPHOME_RX_MAX 512     // 我們用得到的訊息都很短，超過就斷線

typedef struct {
    const char *name;          // 主機名 tes-<id>，要和 mDNS 的主機名一樣
    const char *friendly_name; // 顯示名稱
    const char *mac;           // "AA:BB:CC:DD:EE:FF"
    const char *version;       // 我們的韌體版本
} esphome_info_t;

typedef struct {
    void *user;
    bool (*send)(void *user, const uint8_t *data, size_t len);   // false = 送不出去，斷線
    bool (*get_state)(void *user);
    void (*command)(void *user, bool on);
} esphome_io_t;

typedef struct {
    uint8_t rx[ESPHOME_RX_MAX];
    size_t  len;
    bool    hello;             // 打過招呼才理其他訊息
    bool    subscribed;        // 要狀態更新
} esphome_conn_t;

void esphome_conn_init(esphome_conn_t *c);
// 處理收到的資料。false = 該斷線（對方要求、格式錯、要求加密、送不出去）
bool esphome_conn_feed(esphome_conn_t *c, const esphome_info_t *info, const esphome_io_t *io,
                       const uint8_t *data, size_t len);
// 狀態變了、或收到做不到的指令時，把實際狀態送過去（沒訂閱就不送）
bool esphome_conn_push_state(const esphome_conn_t *c, const esphome_io_t *io, bool on);
