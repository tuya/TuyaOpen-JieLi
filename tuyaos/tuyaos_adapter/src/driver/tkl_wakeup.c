/**
 * @file tkl_wakeup.c
 * @brief Wakeup source adapter for JieLi WL82 (AC791) and WL83 (AC792).
 *
 * Supports GPIO edge wakeup and one-shot timer wakeup (applied when entering
 * deep sleep via power_set_soft_poweroff). RTC alarm wakeup is not supported.
 *
 * @copyright Copyright (c) 2021-2026 Tuya Inc. All Rights Reserved.
 */

#include "tkl_wakeup.h"

#include "jieli/jieli_gpio_map.h"
#include "jieli/jieli_wakeup_internal.h"
#include "tkl_mutex.h"
#include "tuya_error_code.h"

#include "asm/cpu.h"

#if defined(JIELI_SELECTED_CHIP_WL82)
#include "asm/power_interface.h"
#elif defined(JIELI_SELECTED_CHIP_WL83)
#include "asm/power/power_wakeup.h"
#include "asm/power/power_api.h"
#else
#error "Jieli wakeup adapter requires a selected chip"
#endif

static TKL_MUTEX_HANDLE s_wk_mutex    = NULL;
static BOOL_T           s_powering_off = FALSE;
static uint32_t         s_timer_ms = 0;

#if defined(JIELI_SELECTED_CHIP_WL82)
static struct port_wakeup  s_wl82_ports[MAX_WAKEUP_PORT];
static BOOL_T              s_wl82_port_used[MAX_WAKEUP_PORT];
static struct wakeup_param s_wl82_wk_param;
#else
static p33_io_wakeup_config_t s_wl83_ports[MAX_WAKEUP_PORT];
static BOOL_T s_wl83_pin_used[MAX_WAKEUP_PORT];
#endif

static OPERATE_RET jieli_wakeup_lock(void)
{
    OPERATE_RET rt = jieli_pm_lock(&s_wk_mutex);
    if (rt == OPRT_OK && s_powering_off) {
        tkl_mutex_unlock(s_wk_mutex);
        return OPRT_RESOURCE_NOT_READY;
    }
    return rt;
}

static int jieli_wakeup_pin_valid(TUYA_GPIO_NUM_E pin_id)
{
    return (pin_id < TUYA_GPIO_NUM_MAX) && ((uint32_t)pin_id < 128u) && JIELI_PIN_EXISTS((uint32_t)pin_id);
}

static OPERATE_RET jieli_wakeup_edge_from_type(TUYA_GPIO_WAKE_TYPE_E level, int *rising)
{
    switch (level) {
    case TUYA_GPIO_WAKEUP_HIGH:
    case TUYA_GPIO_WAKEUP_RISE:
        *rising = 1;
        return OPRT_OK;
    case TUYA_GPIO_WAKEUP_LOW:
    case TUYA_GPIO_WAKEUP_FALL:
        *rising = 0;
        return OPRT_OK;
    default:
        return OPRT_INVALID_PARM;
    }
}

static OPERATE_RET jieli_wakeup_gpio_set(const TUYA_WAKEUP_SOURCE_GPIO_T *gpio_cfg)
{
    int         rising = 0;
    OPERATE_RET rt;

    if (!jieli_wakeup_pin_valid(gpio_cfg->gpio_num)) {
        return OPRT_INVALID_PARM;
    }

    rt = jieli_wakeup_edge_from_type(gpio_cfg->level, &rising);
    if (OPRT_OK != rt) {
        return rt;
    }

#if defined(JIELI_SELECTED_CHIP_WL82)
    int slot = -1;
    for (int i = 0; i < MAX_WAKEUP_PORT; i++) {
        if (s_wl82_port_used[i] && s_wl82_ports[i].iomap == (u8)gpio_cfg->gpio_num) {
            slot = i;
            break;
        }
        if (!s_wl82_port_used[i] && slot < 0) {
            slot = i;
        }
    }
    if (slot < 0) {
        return OPRT_COM_ERROR;
    }

    s_wl82_ports[slot].edge      = (u8)((rising ? RISING_EDGE : FALLING_EDGE) | AUTO_PUPD);
    s_wl82_ports[slot].attribute = BLUETOOTH_RESUME;
    s_wl82_ports[slot].iomap     = (u8)gpio_cfg->gpio_num;
    s_wl82_ports[slot].low_power = POWER_SLEEP_WAKEUP | POWER_OFF_WAKEUP;
    s_wl82_wk_param.port[slot]   = &s_wl82_ports[slot];
    s_wl82_port_used[slot]       = TRUE;

    power_wakeup_init(&s_wl82_wk_param);
    power_wakeup_index_enable((u8)slot);
#else
    int slot = -1;
    for (int i = 0; i < MAX_WAKEUP_PORT; i++) {
        if (s_wl83_pin_used[i] && s_wl83_ports[i].gpio == (u32)gpio_cfg->gpio_num) {
            slot = i;
            break;
        }
        if (!s_wl83_pin_used[i] && slot < 0) {
            slot = i;
        }
    }
    if (slot < 0) {
        return OPRT_COM_ERROR;
    }

    /* The board may already own a wake source with its own callback. */
    if (!s_wl83_pin_used[slot] && p33_get_io_wakeup_port_used(gpio_cfg->gpio_num) >= 0) {
        return OPRT_RESOURCE_NOT_READY;
    }
    s_wl83_ports[slot] = (p33_io_wakeup_config_t){
        .gpio               = (u32)gpio_cfg->gpio_num,
        .pullup_down_enable = 1,
        .filter             = PORT_FLT_1ms,
        .edge               = rising ? RISING_EDGE : FALLING_EDGE,
        .callback           = NULL,
    };
    if (s_wl83_pin_used[slot]) {
        p33_io_wakeup_edge(gpio_cfg->gpio_num, s_wl83_ports[slot].edge);
    } else {
        p33_io_wakeup_port_init(&s_wl83_ports[slot]);
    }
    if (p33_get_io_wakeup_port_used(gpio_cfg->gpio_num) < 0) {
        s_wl83_pin_used[slot] = FALSE;
        return OPRT_COM_ERROR;
    }
    p33_io_wakeup_enable(gpio_cfg->gpio_num, 1);
    s_wl83_pin_used[slot] = TRUE;
#endif

    return OPRT_OK;
}

static OPERATE_RET jieli_wakeup_gpio_clear(const TUYA_WAKEUP_SOURCE_GPIO_T *gpio_cfg)
{
    if (!jieli_wakeup_pin_valid(gpio_cfg->gpio_num)) {
        return OPRT_INVALID_PARM;
    }

#if defined(JIELI_SELECTED_CHIP_WL82)
    for (int i = 0; i < MAX_WAKEUP_PORT; i++) {
        if (s_wl82_port_used[i] && s_wl82_ports[i].iomap == (u8)gpio_cfg->gpio_num) {
            power_wakeup_index_disable((u8)i);
            s_wl82_wk_param.port[i] = NULL;
            s_wl82_port_used[i]     = FALSE;
            power_wakeup_init(&s_wl82_wk_param);
            return OPRT_OK;
        }
    }
#else
    for (int i = 0; i < MAX_WAKEUP_PORT; i++) {
        if (s_wl83_pin_used[i] && s_wl83_ports[i].gpio == (u32)gpio_cfg->gpio_num) {
            p33_io_wakeup_enable((u32)gpio_cfg->gpio_num, 0);
            p33_io_wakeup_port_uninit((u32)gpio_cfg->gpio_num);
            s_wl83_pin_used[i] = FALSE;
            return OPRT_OK;
        }
    }
#endif

    return OPRT_OK;
}

OPERATE_RET tkl_wakeup_source_set(const TUYA_WAKEUP_SOURCE_BASE_CFG_T *param)
{
    OPERATE_RET rt;

    if (NULL == param) {
        return OPRT_INVALID_PARM;
    }

    rt = jieli_wakeup_lock();
    if (OPRT_OK != rt) {
        return rt;
    }

    switch (param->source) {
    case TUYA_WAKEUP_SOURCE_GPIO:
        rt = jieli_wakeup_gpio_set(&param->wakeup_para.gpio_param);
        break;
    case TUYA_WAKEUP_SOURCE_TIMER:
        if (param->wakeup_para.timer_param.mode != TUYA_TIMER_MODE_ONCE) {
            rt = OPRT_NOT_SUPPORTED;
#if defined(JIELI_SELECTED_CHIP_WL83)
        /* Approximate LRC limit documented in power_api.h. */
        } else if (param->wakeup_para.timer_param.ms > 20000000u) {
            rt = OPRT_INVALID_PARM;
#endif
        } else if (0u == param->wakeup_para.timer_param.ms) {
            rt = OPRT_INVALID_PARM;
        } else {
            s_timer_ms    = param->wakeup_para.timer_param.ms;
            rt            = OPRT_OK;
        }
        break;
    case TUYA_WAKEUP_SOURCE_RTC:
    default:
        rt = OPRT_NOT_SUPPORTED;
        break;
    }

    tkl_mutex_unlock(s_wk_mutex);
    return rt;
}

OPERATE_RET tkl_wakeup_source_clear(const TUYA_WAKEUP_SOURCE_BASE_CFG_T *param)
{
    OPERATE_RET rt;

    if (NULL == param) {
        return OPRT_INVALID_PARM;
    }

    rt = jieli_wakeup_lock();
    if (OPRT_OK != rt) {
        return rt;
    }

    switch (param->source) {
    case TUYA_WAKEUP_SOURCE_GPIO:
        rt = jieli_wakeup_gpio_clear(&param->wakeup_para.gpio_param);
        break;
    case TUYA_WAKEUP_SOURCE_TIMER:
        s_timer_ms    = 0;
        rt            = OPRT_OK;
        break;
    case TUYA_WAKEUP_SOURCE_RTC:
    default:
        rt = OPRT_NOT_SUPPORTED;
        break;
    }

    tkl_mutex_unlock(s_wk_mutex);
    return rt;
}

OPERATE_RET jieli_wakeup_poweroff(void (*prepare)(void))
{
    OPERATE_RET rt = jieli_wakeup_lock();
    if (rt != OPRT_OK) {
        return rt;
    }

    uint32_t ms = s_timer_ms;
    BOOL_T armed = ms != 0;
    for (int i = 0; !armed && i < MAX_WAKEUP_PORT; i++) {
#if defined(JIELI_SELECTED_CHIP_WL82)
        armed = s_wl82_port_used[i];
#else
        armed = s_wl83_pin_used[i] && p33_get_io_wakeup_port_used(s_wl83_ports[i].gpio) >= 0;
#endif
    }
    /* Freeze the validated sources, but never call application code under the mutex. */
    s_powering_off = armed;
    tkl_mutex_unlock(s_wk_mutex);
    if (!armed) {
        return OPRT_INVALID_PARM;
    }

    prepare();
    power_set_soft_poweroff(ms);

    /* Successful soft-off wakes through reset and cannot return here. */
    rt = tkl_mutex_lock(s_wk_mutex);
    if (rt != OPRT_OK) {
        return rt;
    }
    s_powering_off = FALSE;
    tkl_mutex_unlock(s_wk_mutex);
    return OPRT_COM_ERROR;
}
