#include "services/crash_rec.h"
#include "esp_attr.h"
#include "esp_cpu_utils.h"
#include "esp_debug_helpers.h"
#include "esp_memory_utils.h"
#include "esp_private/panic_internal.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "xtensa_context.h"
#include "soc/i2c_struct.h"
#include "soc/system_reg.h"
#include "xtensa/config/specreg.h"
#include <string.h>

#define MAGIC 0xC4A54EC1u

static RTC_NOINIT_ATTR crash_rec_t s_rec;
extern void *g_exc_frames[2];

void __real_esp_panic_handler(panic_info_t *info);

static uint32_t sum(const crash_rec_t *r)
{
    uint32_t s = MAGIC;
    const uint8_t *p = (const uint8_t *)r;
    for (size_t i = 0; i < offsetof(crash_rec_t, sum); i++) s = s * 31u + p[i];
    return s;
}

static void copy_text(char *d, const char *s, size_t n)
{
    size_t i = 0;
    if (s) for (; i + 1 < n && s[i] >= 0x20 && s[i] < 0x7F && s[i] != '"' && s[i] != '\\'; i++) d[i] = s[i];
    d[i] = '\0';
}

// 這裡不能鎖、不能配置記憶體；出錯也只是少一份紀錄
void __wrap_esp_panic_handler(panic_info_t *info)
{
    static bool s_once;
    if (!s_once) {
        s_once = true;
        memset(&s_rec, 0, sizeof s_rec);
        s_rec.core      = (uint8_t)info->core;
        s_rec.uptime_ms = (uint32_t)(esp_timer_get_time() / 1000);
        copy_text(s_rec.reason, info->reason ? info->reason : info->description, sizeof s_rec.reason);
        for (int c = 0; c < 2; c++) {
            const XtExcFrame *f = g_exc_frames[c];
            if (!f || !esp_stack_ptr_is_sane((uint32_t)f->a1)) continue;
            TaskHandle_t t = xTaskGetCurrentTaskHandleForCore(c);
            copy_text(s_rec.task[c], t ? pcTaskGetName(t) : NULL, sizeof s_rec.task[c]);
            esp_backtrace_frame_t b = { .pc = (uint32_t)f->pc, .sp = (uint32_t)f->a1, .next_pc = (uint32_t)f->a0, .exc_frame = f };
            int i = 0;
            s_rec.pc[c][i++] = esp_cpu_process_stack_pc(b.pc);
            while (i < CRASH_REC_DEPTH && b.next_pc != 0 && esp_backtrace_get_next_frame(&b))
                s_rec.pc[c][i++] = esp_cpu_process_stack_pc(b.pc);
            s_rec.n[c] = (uint8_t)i;
        }
        // CPU 處理 panic 時讀自己的暫存器；另一顆核心觸發的話，看到的是處理的那顆
        __asm__ __volatile__("rsr %0, INTERRUPT" : "=a"(s_rec.intr));
        __asm__ __volatile__("rsr %0, INTENABLE" : "=a"(s_rec.inten));
        s_rec.i2c_clk = REG_GET_BIT(SYSTEM_PERIP_CLK_EN0_REG, SYSTEM_I2C_EXT0_CLK_EN) ? 1 : 0;
        s_rec.i2c_raw = I2C0.int_raw.val;
        s_rec.i2c_ena = I2C0.int_ena.val;
        s_rec.magic = MAGIC;
        s_rec.sum   = sum(&s_rec);
    }
    __real_esp_panic_handler(info);
}

const crash_rec_t *crash_rec_get(void)
{
    static crash_rec_t s_last;
    static bool s_read, s_ok;
    if (!s_read) {
        s_read = true;
        if (s_rec.magic == MAGIC && s_rec.sum == sum(&s_rec)) { s_last = s_rec; s_ok = true; }
        s_rec.magic = 0;
    }
    return s_ok ? &s_last : NULL;
}
