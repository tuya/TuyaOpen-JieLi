/**
 * @file tkl_adc.c
 * @brief Tuya ADC adapter for JieLi WL82 and WL83.
 *
 * The JieLi SDK owns one process-global ADC sampler queue. Board startup must
 * call adc_init() before registering the ADC channels. This adapter only adds
 * channels to that queue and tracks which channels are available through the
 * Tuya ADC API; it never resets or removes shared vendor queue entries.
 */

#include "tkl_adc.h"

#include "tuya_error_code.h"
#include "generic/typedef.h"
#include "asm/adc_api.h"
#include "system/os/pthread.h"
#include "system/tkl_system.h"

/* gpio.h uses u32/u8 without including their definitions. */
#include "asm/cpu.h"
#include "gpio.h"


#include <stdbool.h>

#define JIELI_ADC_RAW_MAX       1023U
#define JIELI_ADC_REF_MV        3300U
#define JIELI_ADC_INNER_CHANNEL_COUNT 3U
#define JIELI_ADC_PORT_COUNT    2U

#if defined(JIELI_SELECTED_CHIP_WL83)
#define JIELI_ADC_EXTERNAL_CHANNEL_COUNT 16U /* ADC_IO_CH_PD00..ADC_IO_CH_DM */
static const uint32_t s_inner_ch[JIELI_ADC_INNER_CHANNEL_COUNT] = {
    ADC_PMU_CH_VBAT,
    ADC_PMU_CH_VBG,
    ADC_PMU_CH_VTEMP,
};
#else
/* WL82's ADC0 external GPIO channels occupy AD_CH_PA07 through AD_CH_DP. */
#define JIELI_ADC_EXTERNAL_CHANNEL_COUNT 14U
static const uint32_t s_inner_ch[JIELI_ADC_INNER_CHANNEL_COUNT] = {
    AD_CH_VBAT,
    AD_CH_PMU_VBG,
    AD_CH_VTEMP,
};
#endif

#if defined(JIELI_SELECTED_CHIP_WL83)
/* ADC_IO_CH_PD00..ADC_IO_CH_DM in channel order from asm/adc_api.h. */
static const int16_t s_ch_pin[JIELI_ADC_EXTERNAL_CHANNEL_COUNT] = {
    IO_PORTD_00, IO_PORTD_01, IO_PORTD_06, IO_PORTD_07,
    IO_PORTD_08, IO_PORTD_09, IO_PORTD_10, IO_PORTE_04,
    IO_PORTE_05, IO_PORTE_06, IO_PORTE_07, IO_PORTE_08,
    IO_PORTE_09, IO_PORTC_13, -1,          -1,
};
#else
/* AD_CH_PA07..AD_CH_PH03 in channel order, then the two USB pins (DM/DP) which
 * have no GPIO pad to reconfigure. Kept in the vendor's own pin names so the
 * table can be checked against asm/adc_api.h line by line. */
static const int16_t s_ch_pin[JIELI_ADC_EXTERNAL_CHANNEL_COUNT] = {
    IO_PORTA_07, IO_PORTA_08, IO_PORTA_10, IO_PORTB_01, IO_PORTB_06,
    IO_PORTB_07, IO_PORTC_00, IO_PORTC_01, IO_PORTC_09, IO_PORTC_10,
    IO_PORTH_00, IO_PORTH_03, -1,            -1,
};
#endif

/* Put the pad into the analogue function and drop the internal pulls.
 *
 * The vendor key/adc drivers do this (gpio_set_die(pin, 0), input
 * direction, both pulls off when the board supplies the divider's pull-up
 * externally). Without it the ADC samples through the digital gate with the
 * internal pull-up in parallel: a key press only moved the reading from 1023
 * to ~991..1015 instead of the ladder's ~892, i.e. outside the button window.
 */
static void jieli_adc_pin_analog(uint8_t channel)
{
    int16_t pin;

    if (channel >= JIELI_ADC_EXTERNAL_CHANNEL_COUNT) {
        return;
    }
    pin = s_ch_pin[channel];
    if (pin < 0) {
        return;
    }
    (void)gpio_set_die((u32)pin, 0);
    (void)gpio_set_direction((u32)pin, 1);
    (void)gpio_set_pull_down((u32)pin, 0);
    (void)gpio_set_pull_up((u32)pin, 0);
}

static uint16_t s_port_mask[JIELI_ADC_PORT_COUNT];
static TUYA_ADC_TYPE_E s_port_type[JIELI_ADC_PORT_COUNT];
/* How many tkl_adc_init() calls are outstanding on each logical port.
 * See tkl_adc_deinit() for why the mask cannot simply be cleared. */
static uint8_t s_port_users[JIELI_ADC_PORT_COUNT];
static pthread_mutex_t s_adc_mutex;
static volatile int s_adc_mutex_state;

static OPERATE_RET jieli_adc_lock(void)
{
    if (s_adc_mutex_state != 2) {
        if (__sync_bool_compare_and_swap(&s_adc_mutex_state, 0, 1)) {
            if (pthread_mutex_init(&s_adc_mutex, NULL) != 0) {
                s_adc_mutex_state = -1;
                return OPRT_COM_ERROR;
            }
            s_adc_mutex_state = 2;
        } else {
            while (s_adc_mutex_state == 1) {
                (void)tkl_system_sleep(1U);
            }
        }
    }

    if (s_adc_mutex_state != 2 || pthread_mutex_lock(&s_adc_mutex) != 0) {
        return OPRT_COM_ERROR;
    }
    return OPRT_OK;
}

static OPERATE_RET jieli_adc_unlock(void)
{
    return pthread_mutex_unlock(&s_adc_mutex) == 0 ? OPRT_OK : OPRT_COM_ERROR;
}

static uint8_t jieli_adc_channel_count(uint16_t mask)
{
    uint8_t count = 0;

    while (mask != 0U) {
        count += (uint8_t)(mask & 1U);
        mask >>= 1;
    }

    return count;
}

static uint16_t jieli_adc_supported_mask(TUYA_ADC_TYPE_E type)
{
    uint8_t count = (type == TUYA_ADC_INNER_SAMPLE_VOL)
                        ? JIELI_ADC_INNER_CHANNEL_COUNT
                        : JIELI_ADC_EXTERNAL_CHANNEL_COUNT;
    return (uint16_t)((1UL << count) - 1UL);
}

static OPERATE_RET jieli_adc_validate_port(TUYA_ADC_NUM_E port_num)
{
    return (port_num == TUYA_ADC_NUM_0 || port_num == TUYA_ADC_NUM_1) ? OPRT_OK : OPRT_NOT_SUPPORTED;
}

static OPERATE_RET jieli_adc_read_raw(TUYA_ADC_NUM_E port_num, uint8_t ch_id, int32_t *data)
{
    OPERATE_RET ret;
    uint32_t raw;

    if (data == NULL) {
        return OPRT_INVALID_PARM;
    }
    if (OPRT_OK != jieli_adc_validate_port(port_num)) {
        return OPRT_NOT_SUPPORTED;
    }
    if (jieli_adc_lock() != OPRT_OK) {
        return OPRT_COM_ERROR;
    }
    if (s_port_users[port_num] == 0U) {
        ret = OPRT_INVALID_PARM;
    } else if (s_port_type[port_num] == TUYA_ADC_INNER_SAMPLE_VOL) {
        if (ch_id >= JIELI_ADC_INNER_CHANNEL_COUNT ||
            (s_port_mask[port_num] & (uint16_t)(1U << ch_id)) == 0U) {
            ret = OPRT_INVALID_PARM;
        } else {
            raw = adc_get_value(s_inner_ch[ch_id]);
            if (raw > JIELI_ADC_RAW_MAX) {
                ret = OPRT_COM_ERROR;
            } else {
                *data = (int32_t)raw;
                ret = OPRT_OK;
            }
        }
    } else if (ch_id >= JIELI_ADC_EXTERNAL_CHANNEL_COUNT ||
               (s_port_mask[port_num] & (uint16_t)(1U << ch_id)) == 0U) {
        ret = OPRT_INVALID_PARM;
    } else {
        raw = adc_get_value(ch_id);
        if (raw > JIELI_ADC_RAW_MAX) {
            ret = OPRT_COM_ERROR;
        } else {
            *data = (int32_t)raw;
            ret = OPRT_OK;
        }
    }

    if (jieli_adc_unlock() != OPRT_OK) {
        return OPRT_COM_ERROR;
    }
    return ret;
}

OPERATE_RET tkl_adc_init(TUYA_ADC_NUM_E port_num, TUYA_ADC_BASE_CFG_T *cfg)
{
    uint16_t requested_mask;
    uint8_t channel_count;
    uint8_t channel;

    if (cfg == NULL) {
        return OPRT_INVALID_PARM;
    }
    if (OPRT_OK != jieli_adc_validate_port(port_num)) {
        return OPRT_NOT_SUPPORTED;
    }

    /* The TKL contract leaves the sampling mode to the platform: the shared
     * button TDD asks for TUYA_ADC_CONTINUOUS (one channel, sampled
     * repeatedly) while other callers ask for TUYA_ADC_SCAN or
     * TUYA_ADC_SINGLE. All three read from the vendor sampling queue. */
    if ((cfg->ch_list.data & 0xFFFF0000UL) != 0U || cfg->width != 10U ||
        (cfg->type != TUYA_ADC_EXTERNAL_SAMPLE_VOL && cfg->type != TUYA_ADC_INNER_SAMPLE_VOL) ||
        (cfg->mode != TUYA_ADC_SCAN && cfg->mode != TUYA_ADC_CONTINUOUS &&
         cfg->mode != TUYA_ADC_SINGLE)) {
        return OPRT_NOT_SUPPORTED;
    }

    requested_mask = (uint16_t)cfg->ch_list.data;
    channel_count = jieli_adc_channel_count(requested_mask);
    if (requested_mask == 0U || (requested_mask & (uint16_t)~jieli_adc_supported_mask(cfg->type)) != 0U ||
        channel_count == 0U || cfg->ch_nums != channel_count) {
        return OPRT_INVALID_PARM;
    }
    /* The external pin mux has more choices than the vendor sampling queue has
     * slots (WL82: 10, WL83: 8). Reject an impossible batch before adding any
     * channels, which would otherwise leave a known partial queue update. */
    if (channel_count > ADC_MAX_CH) {
        return OPRT_EXCEED_UPPER_LIMIT;
    }

    if (jieli_adc_lock() != OPRT_OK) {
        return OPRT_COM_ERROR;
    }
    /* Do not claim another successful client when the reference count cannot
     * represent it; otherwise 255 deinit calls could clear channels while a
     * 256th successful client is still active. */
    if (s_port_users[port_num] == 0xFFU) {
        (void)jieli_adc_unlock();
        return OPRT_EXCEED_UPPER_LIMIT;
    }
    if (s_port_users[port_num] > 0U && s_port_type[port_num] != cfg->type) {
        (void)jieli_adc_unlock();
        return OPRT_NOT_SUPPORTED;
    }

    for (channel = 0; channel < (cfg->type == TUYA_ADC_INNER_SAMPLE_VOL ? JIELI_ADC_INNER_CHANNEL_COUNT : JIELI_ADC_EXTERNAL_CHANNEL_COUNT); channel++) {
        uint32_t queue_index;
        uint32_t vendor_ch;

        if ((requested_mask & (uint16_t)(1U << channel)) == 0U) {
            continue;
        }

        vendor_ch = (cfg->type == TUYA_ADC_INNER_SAMPLE_VOL) ? s_inner_ch[channel] : channel;
#if defined(JIELI_SELECTED_CHIP_WL83)
        if (cfg->type == TUYA_ADC_EXTERNAL_SAMPLE_VOL) {
            jieli_adc_pin_analog(channel);
        }
#endif
        /* adc_init() belongs to board startup; reinitializing it clears this shared queue.
         *
         * On WL82 the pad is set up *after* the channel is added, matching the
         * vendor key driver; on WL83 adc_test.c configures the pad before adding. */
        queue_index = adc_add_sample_ch(vendor_ch);
#if !defined(JIELI_SELECTED_CHIP_WL83)
        if (cfg->type == TUYA_ADC_EXTERNAL_SAMPLE_VOL) {
            jieli_adc_pin_analog(channel);
        }
#endif
        if (queue_index >= ADC_MAX_CH) {
            (void)jieli_adc_unlock();
            return OPRT_COM_ERROR;
        }
    }

    s_port_type[port_num] = cfg->type;
    s_port_mask[port_num] |= requested_mask;
    s_port_users[port_num]++;
    return jieli_adc_unlock();
}

OPERATE_RET tkl_adc_deinit(TUYA_ADC_NUM_E port_num)
{
    if (OPRT_OK != jieli_adc_validate_port(port_num)) {
        return OPRT_NOT_SUPPORTED;
    }
    if (jieli_adc_lock() != OPRT_OK) {
        return OPRT_COM_ERROR;
    }

    /* Do not remove vendor channels: the process-global queue can be shared.
     *
     * The channel mask is shared too, and the TKL contract's deinit is
     * port-granular while init may be per-channel - tdd_adc_button registers
     * one channel for the K1 ladder from board_register_hardware(), and the
     * joystick, printer and power drivers each register their own. Clearing the
     * mask on the first deinit would make every later read from the surviving
     * consumer fail OPRT_INVALID_PARM, which is how the K1 button would go
     * quietly dead.
     *
     * So the mask is reference-counted: it is released only when the last
     * active user of this port deinitialises. */
    if (s_port_users[port_num] > 0U) {
        s_port_users[port_num]--;
    }
    if (s_port_users[port_num] == 0U) {
        s_port_mask[port_num] = 0U;
        s_port_type[port_num] = TUYA_ADC_EXTERNAL_SAMPLE_VOL;
    }
    return jieli_adc_unlock();
}

uint8_t tkl_adc_width_get(TUYA_ADC_NUM_E port_num)
{
    return (OPRT_OK == jieli_adc_validate_port(port_num)) ? 10U : 0U;
}

uint32_t tkl_adc_ref_voltage_get(TUYA_ADC_NUM_E port_num)
{
    return (OPRT_OK == jieli_adc_validate_port(port_num)) ? JIELI_ADC_REF_MV : 0U;
}

int32_t tkl_adc_temperature_get(void)
{
    return OPRT_NOT_SUPPORTED;
}

static OPERATE_RET jieli_adc_read_list(TUYA_ADC_NUM_E port_num, int32_t *buff, uint16_t len, bool voltage)
{
    OPERATE_RET ret;
    uint8_t channel;
    uint16_t read_count = 0;

    if (buff == NULL || len == 0U) {
        return OPRT_INVALID_PARM;
    }
    if (OPRT_OK != jieli_adc_validate_port(port_num)) {
        return OPRT_NOT_SUPPORTED;
    }
    if (jieli_adc_lock() != OPRT_OK) {
        return OPRT_COM_ERROR;
    }
    {
        uint16_t active_mask = s_port_mask[port_num];
        TUYA_ADC_TYPE_E port_type = s_port_type[port_num];
        uint8_t max_ch = (port_type == TUYA_ADC_INNER_SAMPLE_VOL)
                             ? JIELI_ADC_INNER_CHANNEL_COUNT
                             : JIELI_ADC_EXTERNAL_CHANNEL_COUNT;

        if (s_port_users[port_num] == 0U || active_mask == 0U ||
            len > jieli_adc_channel_count(active_mask)) {
            ret = OPRT_INVALID_PARM;
        } else {
            ret = OPRT_OK;
        }

        for (channel = 0; ret == OPRT_OK && channel < max_ch && read_count < len; channel++) {
            uint32_t sample;
            uint32_t vendor_ch;

            if ((active_mask & (uint16_t)(1U << channel)) == 0U) {
                continue;
            }

            vendor_ch = (port_type == TUYA_ADC_INNER_SAMPLE_VOL) ? s_inner_ch[channel] : channel;
            sample = voltage ? adc_get_voltage(vendor_ch) : adc_get_value(vendor_ch);
            if (!voltage && sample > JIELI_ADC_RAW_MAX) {
                ret = OPRT_COM_ERROR;
                break;
            }
            if (voltage && port_type == TUYA_ADC_INNER_SAMPLE_VOL && channel == 0U) {
                /* VBAT is sampled through a 1/4 internal divider on both WL82 and WL83. */
                sample *= 4U;
            }
            buff[read_count++] = (int32_t)sample;
        }
    }

    if (ret == OPRT_OK && read_count != len) {
        ret = OPRT_COM_ERROR;
    }
    if (jieli_adc_unlock() != OPRT_OK) {
        return OPRT_COM_ERROR;
    }
    return ret;
}

OPERATE_RET tkl_adc_read_data(TUYA_ADC_NUM_E port_num, int32_t *buff, uint16_t len)
{
    return jieli_adc_read_list(port_num, buff, len, false);
}

OPERATE_RET tkl_adc_read_single_channel(TUYA_ADC_NUM_E port_num, uint8_t ch_id, int32_t *data)
{
    return jieli_adc_read_raw(port_num, ch_id, data);
}

OPERATE_RET tkl_adc_read_voltage(TUYA_ADC_NUM_E port_num, int32_t *buff, uint16_t len)
{
    return jieli_adc_read_list(port_num, buff, len, true);
}

OPERATE_RET tkl_adc_ioctl(ADC_IOCTL_CMD_E cmd, void *args)
{
    (void)cmd;
    (void)args;
    return OPRT_NOT_SUPPORTED;
}
