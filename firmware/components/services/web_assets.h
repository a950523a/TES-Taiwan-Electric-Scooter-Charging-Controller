#pragma once
// 網頁檔案（gzip）。內容由 web/pack.py 在建置時產生
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *data;
    size_t         len;
    const char    *type;
    const char    *etag;       // 內容雜湊，含引號
} web_asset_t;

extern const web_asset_t web_index, web_devices, web_hw, web_i18n, web_i18n_en,
                         web_sw, web_manifest, web_icon, web_board_base;
