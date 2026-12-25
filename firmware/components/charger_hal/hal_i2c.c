#include "hal/hal_i2c.h"
#include <driver/i2c_master.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// 用新版 i2c_master 驅動，不要換回 driver/i2c.h（2026-12-26）。舊驅動由任務啟動傳輸時，
// 先開中斷才把狀態設成 WRITE／READ；中斷插在中間的話，ISR 不認得狀態、沒清中斷就返回，
// 接著無限重進，CPU0 卡到 interrupt watchdog 重開。藍牙搜尋時實際發生過（crash 紀錄：
// END_DETECT 一直掛著）。新驅動的 ISR 一進來就先清中斷。

static const char *TAG = "hal_i2c";

#define XFER_TIMEOUT_MS 100
#define MAX_DEV         4

static i2c_master_bus_handle_t s_bus;
static SemaphoreHandle_t       s_dev_mux;
static struct { uint8_t addr; i2c_master_dev_handle_t h; } s_dev[MAX_DEV];
static hal_i2c_stats_t         s_stats;

hal_i2c_stats_t hal_i2c_stats(void) { return s_stats; }

esp_err_t hal_i2c_init(void)
{
    s_dev_mux = xSemaphoreCreateMutex();
    if (!s_dev_mux) return ESP_ERR_NO_MEM;
    const i2c_master_bus_config_t conf = {
        .i2c_port                     = HAL_I2C_PORT,
        .sda_io_num                   = PIN_I2C_SDA,
        .scl_io_num                   = PIN_I2C_SCL,
        .clk_source                   = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt            = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t ret = i2c_new_master_bus(&conf, &s_bus);
    if (ret != ESP_OK) ESP_LOGE(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(ret));
    return ret;
}

// 第一次用到某個位址時才加進匯流排（ADS1115、OLED）
static i2c_master_dev_handle_t dev_for(uint8_t addr7)
{
    i2c_master_dev_handle_t h = NULL;
    if (!s_bus) return NULL;
    xSemaphoreTake(s_dev_mux, portMAX_DELAY);
    for (int i = 0; i < MAX_DEV; i++) {
        if (s_dev[i].h && s_dev[i].addr == addr7) { h = s_dev[i].h; break; }
        if (!s_dev[i].h) {
            const i2c_device_config_t dc = {
                .dev_addr_length = I2C_ADDR_BIT_LEN_7,
                .device_address  = addr7,
                .scl_speed_hz    = HAL_I2C_FREQ_HZ,
            };
            if (i2c_master_bus_add_device(s_bus, &dc, &h) == ESP_OK) {
                s_dev[i].addr = addr7;
                s_dev[i].h    = h;
            } else {
                h = NULL;
            }
            break;
        }
    }
    xSemaphoreGive(s_dev_mux);
    return h;
}

static esp_err_t done(int64_t t0, esp_err_t ret)
{
    uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    if (ms > s_stats.max_ms) s_stats.max_ms = ms;
    if (ret != ESP_OK) s_stats.errors++;
    return ret;
}

esp_err_t hal_i2c_write(uint8_t addr7, const uint8_t *data, size_t len)
{
    i2c_master_dev_handle_t h = dev_for(addr7);
    if (!h) return ESP_ERR_INVALID_STATE;
    int64_t t0 = esp_timer_get_time();
    return done(t0, i2c_master_transmit(h, data, len, XFER_TIMEOUT_MS));
}

esp_err_t hal_i2c_read(uint8_t addr7, uint8_t *data, size_t len)
{
    i2c_master_dev_handle_t h = dev_for(addr7);
    if (!h) return ESP_ERR_INVALID_STATE;
    int64_t t0 = esp_timer_get_time();
    return done(t0, i2c_master_receive(h, data, len, XFER_TIMEOUT_MS));
}

esp_err_t hal_i2c_write_read(uint8_t addr7,
                              const uint8_t *wr, size_t wr_len,
                              uint8_t       *rd, size_t rd_len)
{
    i2c_master_dev_handle_t h = dev_for(addr7);
    if (!h) return ESP_ERR_INVALID_STATE;
    int64_t t0 = esp_timer_get_time();
    return done(t0, i2c_master_transmit_receive(h, wr, wr_len, rd, rd_len, XFER_TIMEOUT_MS));
}
