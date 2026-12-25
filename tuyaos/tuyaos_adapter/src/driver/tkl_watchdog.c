#include "tkl_watchdog.h"
#include "tuya_error_code.h"

#include "generic/typedef.h"
#include "asm/wdt.h"
#if defined(JIELI_SELECTED_CHIP_WL83)
#include "asm/power/p33/p33_sfr.h"
#else
#include "asm/p33.h"
#endif

static volatile uint8_t s_wdt_manual;

static void jieli_wdt_hw_clear(void)
{
    p33_or_1byte(P3_WDT_CON, (u8)(1u << 6));
}

/* Override the SDK's weak wdt_clear(): once tkl_watchdog_init() arms manual
 * supervision, ignore the RTOS idle-task feed so a stalled app thread triggers
 * a reset unless tkl_watchdog_refresh() runs; keep idle-task feeding otherwise
 * so apps that do not use tkl_watchdog do not hit the boot 4s timeout. */
void wdt_clear(void)
{
    if (!s_wdt_manual) {
        jieli_wdt_hw_clear();
    }
}

/* Jieli wdt_init(code) encodes the timeout as 2^code ms for codes 0x00..0x0F
 * (WDT_1MS .. WDT_32S). Pick the smallest tier >= requested interval, or cap at
 * WDT_32S. */
uint32_t tkl_watchdog_init(TUYA_WDOG_BASE_CFG_T *cfg)
{
    uint32_t code;
    uint32_t actual_ms;

    if (cfg == NULL || cfg->interval_ms == 0u) {
        return 0u;
    }

    for (code = WDT_1MS; code < WDT_32S; code++) {
        actual_ms = (code >= WDT_1S) ? (1000u << (code - WDT_1S)) : (1u << code);
        if (actual_ms >= cfg->interval_ms) {
            break;
        }
    }
    if (code >= WDT_32S) {
        code = WDT_32S;
        actual_ms = 32000u;
    }

    s_wdt_manual = 1u;
    wdt_init((u8)code);
    wdt_reset_enable();
    wdt_enable();
    jieli_wdt_hw_clear();
    return actual_ms;
}

OPERATE_RET tkl_watchdog_deinit(void)
{
    wdt_disable();
    wdt_close();
    s_wdt_manual = 0u;
    return OPRT_OK;
}

OPERATE_RET tkl_watchdog_refresh(void)
{
    jieli_wdt_hw_clear();
    return OPRT_OK;
}
