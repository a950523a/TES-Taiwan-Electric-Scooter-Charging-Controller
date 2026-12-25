#pragma once
#include <esp_err.h>
#include <driver/gpio.h>
#include <stdint.h>
#include <stddef.h>

#define HAL_I2C_PORT    0
#define PIN_I2C_SDA     GPIO_NUM_16
#define PIN_I2C_SCL     GPIO_NUM_15
#define HAL_I2C_FREQ_HZ 400000

esp_err_t hal_i2c_init(void);

typedef struct { uint32_t errors; uint32_t max_ms; } hal_i2c_stats_t;
hal_i2c_stats_t hal_i2c_stats(void);    // 開機到現在：失敗次數（含逾時、沒回應）、最久的一次（毫秒）

// 低階 I2C 讀寫（供 adc_driver 和 display_driver 使用）
esp_err_t hal_i2c_write     (uint8_t addr7, const uint8_t *data, size_t len);
esp_err_t hal_i2c_read      (uint8_t addr7, uint8_t *data, size_t len);
esp_err_t hal_i2c_write_read(uint8_t addr7,
                              const uint8_t *wr, size_t wr_len,
                              uint8_t       *rd, size_t rd_len);
