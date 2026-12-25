#include "tkl_timer.h"
#include "tuya_error_code.h"

#include <stdint.h>

#include "asm/clock.h"
#include "asm/cpu.h"
#include "asm/hwi.h"
#include "system/timer.h"

/* Exported by both chips' cpu.a but absent from every shipped header, so it is
 * declared here. Signature taken from the symbol's own use: no arguments, a
 * free-running microsecond count. Using an undeclared symbol would fail the
 * -Wimplicit-function-declaration check, and inventing a different counter
 * would change the unit. */
extern u32 local_timer_us_time(void);

/* Hardware timer.
 *
 * Both chips expose the same microsecond timer API, which is what makes one
 * backend possible here:
 *
 *   sys_usec_timer_add(priv, fn, usec, call_in_irq, once) -> id
 *   sys_usec_timer_set(id, usec)
 *   sys_usec_timer_del(id)
 *   local_timer_us_time()      - the hardware counter, in microseconds
 *
 * Two things about it matter for the TKL contract and are stated rather than
 * glossed:
 *
 *   Context. sys_usec_timer_add takes call_in_irq explicitly and this backend
 *   passes 0, so the callback runs in the SDK's timer task rather than in the
 *   interrupt. That is deliberate:
 *     - the in-tree consumers of tkl_timer (tdd_ir_driver_*) are written for
 *       other SoCs and are not built for Jieli, so nothing here needs
 *       interrupt latency;
 *     - examples/peripherals/timer calls tkl_timer_stop() and
 *       tkl_timer_deinit() from inside its callback, which would mean deleting
 *       the running timer from its own ISR, and it also logs. Both are unsafe
 *       in interrupt context.
 *   The cost is that callback latency is a scheduler tick rather than the
 *   interrupt latency, and it is the vendor's flag, not an accident.
 *
 *   Expiry vs capture. local_timer_us_time() reads a free-running counter, so
 *   tkl_timer_get() reports elapsed time since the timer was started, which is
 *   how the TKL contract's "current value" is used by the IR path. There is no
 *   separate capture register in this API.
 *
 * The vendor internal timer1_init/timer1_run/timer1_stop symbols exist in the
 * prebuilt archives but have no header declaration and no caller anywhere in
 * the SDK, so they are deliberately not used: their units and interrupt wiring
 * are undocumented.
 *
 * sys_timer_get_ms() is millisecond-resolution and is not used for the timer
 * itself; it only backs nothing here. The microsecond counter is the one that
 * matches the contract's usec units.
 */

#define TKL_TIMER_MAX TUYA_TIMER_NUM_MAX

typedef struct {
    int id;              /* vendor timer id, negative when unused */
    TUYA_TIMER_MODE_E mode;
    TUYA_TIMER_ISR_CB cb;
    void *args;
    uint32_t started_us;
    uint8_t hw_running;
} tkl_timer_ctx_t;

static tkl_timer_ctx_t s_timer[TKL_TIMER_MAX];
static int s_timer_ready;
/* Both Jieli SDK timer.h files document a single concurrently running usec
 * timer. Keep the TKL IDs logically independent while reserving that one
 * vendor resource explicitly. TUYA_TIMER_NUM_1 and TUYA_TIMER_NUM_2 use
 * dedicated hardware JL_TIMER4 and JL_TIMER5 so up to 3 timers run concurrently. */
static int s_active_timer = -1;

static JL_TIMER_TypeDef *const s_hw_timers[2] = { JL_TIMER4, JL_TIMER5 };
static const u8 s_hw_timer_irqs[2] = { IRQ_TIMER4_IDX, IRQ_TIMER5_IDX };
static uint8_t s_hw_irq_requested[2];

static int jieli_hw_timer_slot(TUYA_TIMER_NUM_E timer_id)
{
    if (timer_id == TUYA_TIMER_NUM_1) {
        return 0;
    }
    if (timer_id == TUYA_TIMER_NUM_2) {
        return 1;
    }
    return -1;
}

static void jieli_hw_timer_stop(int hw_slot)
{
    JL_TIMER_TypeDef *tmr = s_hw_timers[hw_slot];
    tmr->CON &= ~BIT(0);
    tmr->CON |= BIT(14);
}

static void jieli_hw_timer_cfg(int hw_slot, uint32_t us)
{
    static const uint8_t timer_index[16] = {
        0, 4, 1, 5, 2, 6, 3, 7, 8, 12, 9, 13, 10, 14, 11, 15
    };
    static const uint32_t timer_table[16] = {
        1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768
    };
    JL_TIMER_TypeDef *tmr = s_hw_timers[hw_slot];
    uint32_t clock = (uint32_t)clk_get("timer");
    uint64_t ticks;
    uint32_t prd = 1u;
    uint8_t psc = 0u;

    if (clock == 0u) {
        clock = 24000000u;
    }
    ticks = ((uint64_t)clock * (uint64_t)us) / 1000000ULL;
    if (ticks == 0ULL) {
        ticks = 1ULL;
    }
    for (psc = 0u; psc < 16u; psc++) {
        uint64_t scaled = ticks / (uint64_t)timer_table[psc];
        if (scaled == 0ULL) {
            scaled = 1ULL;
        }
        if (scaled <= 65535ULL) {
            prd = (uint32_t)scaled;
            break;
        }
        if (psc == 15u) {
            prd = 65535u;
        }
    }

    tmr->CON = 0;
    tmr->CNT = 0;
#if defined(JIELI_SELECTED_CHIP_WL83)
    tmr->CON |= (1u << 10);
#endif
    tmr->CON |= BIT(14);
    tmr->PRD = prd;
    tmr->CON |= ((uint32_t)timer_index[psc] << 4);
    tmr->CON |= BIT(0);
}

static void jieli_hw_timer_isr_common(int hw_slot, TUYA_TIMER_NUM_E timer_id)
{
    JL_TIMER_TypeDef *tmr = s_hw_timers[hw_slot];
    tkl_timer_ctx_t *ctx = &s_timer[timer_id];

    if ((tmr->CON & BIT(15)) == 0u) {
        return;
    }
    tmr->CON |= BIT(14);
    if (ctx->mode == TUYA_TIMER_MODE_ONCE) {
        tmr->CON &= ~BIT(0);
        ctx->hw_running = 0u;
    } else {
        ctx->started_us = local_timer_us_time();
    }
    if (ctx->cb != NULL) {
        ctx->cb(ctx->args);
    }
}

static ___interrupt void jieli_hw_timer4_isr(void)
{
    jieli_hw_timer_isr_common(0, TUYA_TIMER_NUM_1);
}

static ___interrupt void jieli_hw_timer5_isr(void)
{
    jieli_hw_timer_isr_common(1, TUYA_TIMER_NUM_2);
}

static void jieli_timer_dispatch(void *priv)
{
    tkl_timer_ctx_t *ctx;
    int one_shot;
    int owner;

    if (priv == NULL) {
        return;
    }
    ctx = (tkl_timer_ctx_t *)priv;
    one_shot = ctx->mode == TUYA_TIMER_MODE_ONCE;
    owner = (int)(ctx - s_timer);
    if (one_shot) {
        /* The vendor's `once` flag already stops it; remember that so a later
         * tkl_timer_stop does not try to delete an id the vendor has retired.
         * Release the logical slot before the callback so it can start another
         * timer; the vendor add result remains authoritative for hardware reuse. */
        ctx->id = -1;
        if (s_active_timer == owner) {
            s_active_timer = -1;
        }
    } else {
        ctx->started_us = local_timer_us_time();
    }
    if (ctx->cb != NULL) {
        ctx->cb(ctx->args);
    }
}

static void jieli_timer_reset_table(void)
{
    uint32_t i;

    if (s_timer_ready) {
        return;
    }
    for (i = 0; i < TKL_TIMER_MAX; i++) {
        s_timer[i].id = -1;
        s_timer[i].mode = TUYA_TIMER_MODE_ONCE;
        s_timer[i].cb = NULL;
        s_timer[i].args = NULL;
        s_timer[i].started_us = local_timer_us_time();
        s_timer[i].hw_running = 0u;
    }
    s_active_timer = -1;
    s_timer_ready = 1;
}

static int jieli_timer_valid(TUYA_TIMER_NUM_E timer_id)
{
    jieli_timer_reset_table();
    return (int)timer_id >= (int)TUYA_TIMER_NUM_0 && timer_id < TUYA_TIMER_NUM_MAX;
}

OPERATE_RET tkl_timer_init(TUYA_TIMER_NUM_E timer_id, TUYA_TIMER_BASE_CFG_T *cfg)
{
    tkl_timer_ctx_t *ctx;
    int hw_slot;

    if (!jieli_timer_valid(timer_id) || cfg == NULL) {
        return OPRT_INVALID_PARM;
    }
    if (cfg->mode != TUYA_TIMER_MODE_ONCE && cfg->mode != TUYA_TIMER_MODE_PERIOD) {
        return OPRT_INVALID_PARM;
    }

    ctx = &s_timer[timer_id];
    hw_slot = jieli_hw_timer_slot(timer_id);
    if (hw_slot >= 0) {
        if (ctx->hw_running) {
            jieli_hw_timer_stop(hw_slot);
            ctx->hw_running = 0u;
        }
    } else if (ctx->id >= 0) {
        /* Re-initialising a running timer: hand the vendor id back first, or the
         * timer stays armed with a stale context. */
        sys_usec_timer_del(ctx->id);
        ctx->id = -1;
        if (s_active_timer == (int)timer_id) {
            s_active_timer = -1;
        }
    }
    ctx->mode = cfg->mode;
    ctx->cb = cfg->cb;
    ctx->args = cfg->args;
    return OPRT_OK;
}

OPERATE_RET tkl_timer_start(TUYA_TIMER_NUM_E timer_id, uint32_t us)
{
    tkl_timer_ctx_t *ctx;
    int hw_slot;
    int id;

    if (!jieli_timer_valid(timer_id) || us == 0u) {
        return OPRT_INVALID_PARM;
    }
    ctx = &s_timer[timer_id];
    if (ctx->cb == NULL) {
        return OPRT_INVALID_PARM;
    }

    hw_slot = jieli_hw_timer_slot(timer_id);
    if (hw_slot >= 0) {
        if (!s_hw_irq_requested[hw_slot]) {
            request_irq(s_hw_timer_irqs[hw_slot], 3,
                        hw_slot == 0 ? jieli_hw_timer4_isr : jieli_hw_timer5_isr, 0);
            s_hw_irq_requested[hw_slot] = 1u;
        }
        ctx->hw_running = 1u;
        ctx->started_us = local_timer_us_time();
        jieli_hw_timer_cfg(hw_slot, us);
        return OPRT_OK;
    }

    if (ctx->id >= 0) {
        /* Already armed: change the period in place, which is what the vendor
         * exposes, rather than creating a second timer on the same slot. */
        sys_usec_timer_set(ctx->id, us);
        ctx->started_us = local_timer_us_time();
        return OPRT_OK;
    }

    if (s_active_timer >= 0) {
        return OPRT_RESOURCE_NOT_READY;
    }

    /* call_in_irq = 0: task context, so a callback may stop/deinit its own
     * timer. See the file header. */
    id = sys_usec_timer_add(ctx, jieli_timer_dispatch, us, 0u,
                            ctx->mode == TUYA_TIMER_MODE_ONCE ? 1u : 0u);
    if (id < 0) {
        return OPRT_RESOURCE_NOT_READY;
    }
    ctx->id = id;
    s_active_timer = (int)timer_id;
    ctx->started_us = local_timer_us_time();
    return OPRT_OK;
}

OPERATE_RET tkl_timer_stop(TUYA_TIMER_NUM_E timer_id)
{
    tkl_timer_ctx_t *ctx;
    int hw_slot;

    if (!jieli_timer_valid(timer_id)) {
        return OPRT_INVALID_PARM;
    }
    ctx = &s_timer[timer_id];
    hw_slot = jieli_hw_timer_slot(timer_id);
    if (hw_slot >= 0) {
        if (ctx->hw_running) {
            jieli_hw_timer_stop(hw_slot);
            ctx->hw_running = 0u;
        }
        return OPRT_OK;
    }
    if (ctx->id >= 0) {
        sys_usec_timer_del(ctx->id);
        ctx->id = -1;
        if (s_active_timer == (int)timer_id) {
            s_active_timer = -1;
        }
    }
    return OPRT_OK;
}

OPERATE_RET tkl_timer_deinit(TUYA_TIMER_NUM_E timer_id)
{
    OPERATE_RET rt = tkl_timer_stop(timer_id);

    if (rt != OPRT_OK) {
        return rt;
    }
    s_timer[timer_id].cb = NULL;
    s_timer[timer_id].args = NULL;
    return OPRT_OK;
}

OPERATE_RET tkl_timer_get_current_value(TUYA_TIMER_NUM_E timer_id, uint32_t *us)
{
    if (!jieli_timer_valid(timer_id) || us == NULL) {
        return OPRT_INVALID_PARM;
    }
    /* Free-running counter since the timer was last started. */
    *us = local_timer_us_time() - s_timer[timer_id].started_us;
    return OPRT_OK;
}

OPERATE_RET tkl_timer_get(TUYA_TIMER_NUM_E timer_id, uint32_t *us)
{
    return tkl_timer_get_current_value(timer_id, us);
}
