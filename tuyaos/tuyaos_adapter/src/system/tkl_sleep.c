/**
 * @file tkl_sleep.c
 * @brief CPU sleep adapter for JieLi WL82 (AC791) and WL83 (AC792).
 *
 * TuyaOpen's generic power path (tuya_pm -> lpmgr -> tal_sleep) bottoms out in
 * tkl_cpu_sleep_mode_set(): TRUE lets the core idle into its low-power state,
 * FALSE holds it awake. The two SDKs express that with different primitives,
 * so the mapping is chip-specific:
 *
 *   WL82  low_power_sys_unsleep_lock() / low_power_sys_unsleep_unlock()
 *         declared in asm/power_interface.h, defined in cpu/wl82/liba/cpu.a
 *         (llvm-nm: T low_power_sys_unsleep_lock / _unlock).
 *   WL83  low_power_disable() / low_power_enable()
 *         declared in asm/power/power_api.h, defined in the cpu/wl83/liba
 *         archives (llvm-nm: T low_power_disable / T low_power_enable). WL83
 *         has no *_unsleep_lock equivalent - the whole liba set was searched.
 *
 * The WL82 pair is counted inside the SDK and the WL83 pair is a plain global
 * switch, so neither is safe to call once per request: a second lock with no
 * second unlock would stay locked forever, and two callers asking for "awake"
 * followed by one release would wrongly re-enable sleep. This adapter keeps
 * one boolean and only touches the vendor API on a state CHANGE, which makes
 * every entry point idempotent. Reference counting belongs to
 * tal_cpu_lp_disable()/tal_cpu_lp_enable() and the TAL wakelock bitmap above
 * this layer; duplicating it here would let the two counters drift apart.
 *
 * Deep sleep (TUYA_CPU_DEEP_SLEEP) requires at least one wakeup source armed
 * via tkl_wakeup_source_set() (GPIO or one-shot timer) and enters the vendor
 * soft-poweroff path via power_set_soft_poweroff(), waking via chip reset.
 *
 * @copyright Copyright (c) 2021-2026 Tuya Inc. All Rights Reserved.
 */

#include "tkl_sleep.h"

#include "jieli/jieli_wakeup_internal.h"
#include "tkl_mutex.h"
#include "tuya_error_code.h"

#include "system/os/os_api.h"

#if defined(JIELI_SELECTED_CHIP_WL82)
#include "asm/power_interface.h"
#elif defined(JIELI_SELECTED_CHIP_WL83)
#include "asm/power/power_api.h"
#include "asm/power/power_manage.h"
#else
#error "Jieli CPU sleep requires a selected chip"
#endif

#define JIELI_SLEEP_CB_MAX 4

static TKL_MUTEX_HANDLE s_sleep_mutex = NULL;
static TUYA_SLEEP_CB_T  s_sleep_cbs[JIELI_SLEEP_CB_MAX];
static uint32_t         s_sleep_cb_count = 0;
/* Matches the hardware state left by board_power_init(): both boards call
 * power_init() with low power enabled, so the core may sleep until someone
 * says otherwise. Starting at TRUE also makes the first request for the state
 * the hardware is already in a no-op instead of a vendor call issued before
 * power_init() has run. */
static BOOL_T s_sleep_allowed = TRUE;

/* Hold the core awake, or let it idle. Idempotent: the vendor call happens
 * only when the state actually changes. */
static OPERATE_RET jieli_sleep_allowed_set(BOOL_T allow)
{
    OPERATE_RET rt = jieli_pm_lock(&s_sleep_mutex);

    if (OPRT_OK != rt) {
        return rt;
    }

    if (s_sleep_allowed == allow) {
        tkl_mutex_unlock(s_sleep_mutex);
        return OPRT_OK;
    }

#if defined(JIELI_SELECTED_CHIP_WL82)
    if (allow) {
        low_power_sys_unsleep_unlock();
    } else {
        low_power_sys_unsleep_lock();
    }
#else
    if (allow) {
        low_power_enable();
    } else {
        low_power_disable();
    }
#endif

    s_sleep_allowed = allow;
    tkl_mutex_unlock(s_sleep_mutex);

    return OPRT_OK;
}

void tkl_system_sleep(uint32_t num_ms)
{
    os_time_dly((int)((num_ms + 9u) / 10u));
}

void tkl_system_delay(uint32_t num_ms)
{
    os_time_dly((int)((num_ms + 9u) / 10u));
}

static void jieli_run_pre_sleep_cbs(void)
{
    uint32_t count = __atomic_load_n(&s_sleep_cb_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < count; i++) {
        if (s_sleep_cbs[i].pre_sleep_cb != NULL) {
            s_sleep_cbs[i].pre_sleep_cb();
        }
    }
}

static void jieli_run_post_wakeup_cbs(void)
{
    uint32_t count = __atomic_load_n(&s_sleep_cb_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < count; i++) {
        if (s_sleep_cbs[i].post_wakeup_cb != NULL) {
            s_sleep_cbs[i].post_wakeup_cb();
        }
    }
}

#if defined(JIELI_SELECTED_CHIP_WL82)
/* WL82 demo_hello does not install a board callback or expose the
 * deepsleep_target iterator. The SDK calls enter in multiple steps. */
static void jieli_deepsleep_enter(u8 step)
{
    if (step == 1) {
        jieli_run_pre_sleep_cbs();
    }
}

static void jieli_deepsleep_exit(u32 usec)
{
    (void)usec;
    jieli_run_post_wakeup_cbs();
}
#else
static u8 jieli_deepsleep_enter(void)
{
    jieli_run_pre_sleep_cbs();
    return 0;
}

static u8 jieli_deepsleep_exit(void)
{
    jieli_run_post_wakeup_cbs();
    return 0;
}

DEEPSLEEP_TARGET_REGISTER(jieli_tkl_sleep_target) = {
    .name  = "tkl_sleep",
    .enter = jieli_deepsleep_enter,
    .exit  = jieli_deepsleep_exit,
};
#endif

OPERATE_RET tkl_cpu_sleep_mode_set(BOOL_T enable, TUYA_CPU_SLEEP_MODE_E mode)
{
    if (TUYA_CPU_SLEEP == mode) {
        return jieli_sleep_allowed_set(enable ? TRUE : FALSE);
    }

    if (TUYA_CPU_DEEP_SLEEP == mode) {
        if (!enable) {
            return OPRT_OK;
        }
#if defined(ENABLE_WAKEUP) && (ENABLE_WAKEUP == 1)
        return jieli_wakeup_poweroff(jieli_run_pre_sleep_cbs);
#else
        return OPRT_NOT_SUPPORTED;
#endif
    }

    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_cpu_sleep_callback_register(TUYA_SLEEP_CB_T *sleep_cb)
{
    OPERATE_RET rt;

    if (NULL == sleep_cb || (!sleep_cb->pre_sleep_cb && !sleep_cb->post_wakeup_cb)) {
        return OPRT_INVALID_PARM;
    }

    rt = jieli_pm_lock(&s_sleep_mutex);
    if (OPRT_OK != rt) {
        return rt;
    }

    uint32_t count = __atomic_load_n(&s_sleep_cb_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < count; i++) {
        if (s_sleep_cbs[i].pre_sleep_cb == sleep_cb->pre_sleep_cb &&
            s_sleep_cbs[i].post_wakeup_cb == sleep_cb->post_wakeup_cb) {
            tkl_mutex_unlock(s_sleep_mutex);
            return OPRT_OK;
        }
    }

    if (count >= JIELI_SLEEP_CB_MAX) {
        tkl_mutex_unlock(s_sleep_mutex);
        return OPRT_COM_ERROR;
    }

    /* Sleep hooks cannot block. Publish only complete, immutable entries. */
    s_sleep_cbs[count] = *sleep_cb;
    __atomic_store_n(&s_sleep_cb_count, count + 1, __ATOMIC_RELEASE);
#if defined(JIELI_SELECTED_CHIP_WL82)
    if (count == 0) {
        power_set_callback(low_power_get_config(), jieli_deepsleep_enter, jieli_deepsleep_exit, NULL);
    }
#endif
    tkl_mutex_unlock(s_sleep_mutex);

    return OPRT_OK;
}

void tkl_cpu_allow_sleep(void)
{
    (void)jieli_sleep_allowed_set(TRUE);
}

void tkl_cpu_force_wakeup(void)
{
    /* On both chips the core only sleeps inside the idle task, so a running
     * thread has no suspended context to resume. The useful action is to stop
     * the next idle from sleeping, which is what holding the core awake does. */
    (void)jieli_sleep_allowed_set(FALSE);
}
