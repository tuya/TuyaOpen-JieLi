/**
 * @file tkl_mipi_dsi.c
 * @brief TKL MIPI-DSI adapter implementing tools/porting/adapter/mipi/tkl_mipi_dsi.h.
 *
 * On WL83 this drives the vendor DSI host, DCS packet engine, and DMM scanout
 * directly so tdd_display_mipi owns reset, DCS init commands, and frame swap.
 *
 * @copyright Copyright (c) 2021-2026 Tuya Inc. All Rights Reserved.
 */

#include "tkl_mipi_dsi.h"
#include "tkl_memory.h"
#include "tkl_system.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#if defined(JIELI_SELECTED_CHIP_WL83)

#include "generic/typedef.h"
#include "asm/dcache.h"
#include "asm/dmm.h"
#include "asm/dpi.h"
#include "asm/dsi.h"
#include "asm/dsi_api.h"
#include "asm/dsi_packet.h"
#include "lcd_common.h"

extern void dsi_port_set_isr_en(u8 en);

static bool                       s_initialized;
static bool                       s_started;
static struct mipi_dev            s_mipi_dev;
static uint32_t                   s_frame_bytes;
static volatile uintptr_t         s_next_addr;
static tkl_mipi_dsi_flush_frame_t s_active_frame;

static void *_tkl_mipi_dsi_frame_end_hook(void)
{
    uintptr_t next = s_next_addr;
    if (next == 0U) {
        return NULL;
    }
    s_next_addr = 0U;
    return (void *)next;
}

static uint32_t _tkl_mipi_calc_h_ticks(uint32_t pixels, uint32_t bpp, int subtract)
{
    int32_t val = (int32_t)((bpp * pixels) / 8U) - subtract;
    return (val > 0) ? (uint32_t)val : 0U;
}

/* WL83 PLL4 (DSI link clock) window. The vendor MIPI LCD profiles register
 * 280..414 MHz; below this window the PHY cannot lock and above it the SDK's
 * divider path is out of spec, so an out-of-window request is rejected rather
 * than silently clamped. */
#define TKL_MIPI_DSI_PLL4_MIN_MHZ 100U
#define TKL_MIPI_DSI_PLL4_MAX_MHZ 600U

/* Sync Pulse Video Mode always puts 24-bit RGB888 on the link, whatever the
 * framebuffer layout is (see video_timing.color_mode below). */
#define TKL_MIPI_DSI_LINK_BPP 24U

/* Besides the raw pixel payload the video-mode link carries HS/EoTp packets
 * and BLLP low-power gaps. The vendor's 480x800@60 ST7701S profile pairs a
 * 394.7 Mbps/lane payload with a 414 MHz PLL (~+4.9%); 5% covers it. */
#define TKL_MIPI_DSI_OVERHEAD_PCT 105U

/* The board may pin the derived figure explicitly (0 = derive from PCLK).
 * tuya_kconfig.h emits Kconfig symbols without the CONFIG_ prefix, so accept
 * either spelling. */
#if !defined(CONFIG_JIELI_MIPI_DSI_PLL4_MHZ_OVERRIDE) && defined(JIELI_MIPI_DSI_PLL4_MHZ_OVERRIDE)
#define CONFIG_JIELI_MIPI_DSI_PLL4_MHZ_OVERRIDE JIELI_MIPI_DSI_PLL4_MHZ_OVERRIDE
#endif

/**
 * @brief Derive the WL83 PLL4 / DSI link clock from the panel's PCLK.
 *
 * @param[in]  pclk_hz  pixel clock in Hz (H_total * V_total * fps)
 * @param[in]  n_lanes  active data lanes (1..2)
 * @param[out] out_mhz  derived or overridden PLL4 frequency in MHz
 *
 * @return OPRT_OK, OPRT_INVALID_PARM on bad arguments, or
 *         OPRT_NOT_SUPPORTED when the result leaves the PLL4 window.
 */
static OPERATE_RET _tkl_mipi_dsi_link_clock(uint32_t pclk_hz, uint8_t n_lanes, uint32_t *out_mhz)
{
    uint32_t mhz;

    if (out_mhz == NULL || n_lanes == 0U) {
        return OPRT_INVALID_PARM;
    }

#if defined(CONFIG_JIELI_MIPI_DSI_PLL4_MHZ_OVERRIDE) && (CONFIG_JIELI_MIPI_DSI_PLL4_MHZ_OVERRIDE > 0)
    (void)pclk_hz;

    mhz = (uint32_t)(CONFIG_JIELI_MIPI_DSI_PLL4_MHZ_OVERRIDE);
#else
    uint64_t lane_bps;
    uint64_t link_bps;

    /* Split the 24-bit-per-pixel payload over the active lanes, rounding the
     * split up so a short final beat is still carried, then add the
     * protocol/HS-LP overhead and quantize up to whole MHz:
     *   480x800@60, 2 lanes: PCLK 32,947,200 Hz
     *     lane_bps = 395,366,400 -> +5% = 415,134,720 -> 416 MHz,
     * which matches the vendor's 414 MHz profile within one PLL step. */
    lane_bps = ((uint64_t)pclk_hz * (uint64_t)TKL_MIPI_DSI_LINK_BPP + (uint64_t)n_lanes - 1ULL) / (uint64_t)n_lanes;
    link_bps = (lane_bps * (uint64_t)TKL_MIPI_DSI_OVERHEAD_PCT + 99ULL) / 100ULL;
    mhz      = (uint32_t)((link_bps + 999999ULL) / 1000000ULL);
#endif

    if (mhz < TKL_MIPI_DSI_PLL4_MIN_MHZ || mhz > TKL_MIPI_DSI_PLL4_MAX_MHZ) {
        return OPRT_NOT_SUPPORTED;
    }
    *out_mhz = mhz;
    return OPRT_OK;
}

OPERATE_RET tkl_mipi_dsi_set_input_mode(BOOL_T decompress)
{
    return decompress ? OPRT_NOT_SUPPORTED : OPRT_OK;
}

OPERATE_RET tkl_mipi_dsi_init(const TUYA_MIPI_BASE_CFG_T *base_cfg)
{
    if (base_cfg == NULL || base_cfg->width == 0U || base_cfg->height == 0U || base_cfg->n_lanes == 0U ||
        base_cfg->clk == 0U) {
        return OPRT_INVALID_PARM;
    }
    /* WL83 DSI host carries one or two data lanes. */
    if (base_cfg->n_lanes > 2U) {
        return OPRT_NOT_SUPPORTED;
    }

    uint32_t in_fmt;
    uint32_t bytes_per_pixel;
    switch (base_cfg->pixel_fmt) {
    case TUYA_PIXEL_FMT_RGB565:
    case TUYA_PIXEL_FMT_RGB565_LE:
        in_fmt          = LCD_IN_RGB565;
        bytes_per_pixel = 2U;
        break;
    case TUYA_PIXEL_FMT_RGB888:
        in_fmt          = LCD_IN_RGB888;
        bytes_per_pixel = 3U;
        break;
    default:
        return OPRT_NOT_SUPPORTED;
    }

    uint32_t    pclk_hz  = (base_cfg->clk > 1000U) ? base_cfg->clk : (base_cfg->clk * 1000000U);
    uint32_t    freq_mhz = 0U;
    OPERATE_RET ret      = _tkl_mipi_dsi_link_clock(pclk_hz, base_cfg->n_lanes, &freq_mhz);
    if (ret != OPRT_OK) {
        return ret;
    }

    if (s_initialized) {
        tkl_mipi_dsi_deinit();
    }

    const uint32_t out_bpp = 24U;
    const uint16_t w       = base_cfg->width;
    const uint16_t h       = base_cfg->height;
    const uint16_t hsa     = base_cfg->hsync_pulse_width;
    const uint16_t hbp     = base_cfg->hsync_back_porch;
    const uint16_t hfp     = base_cfg->hsync_front_porch;
    const uint16_t vsa     = base_cfg->vsync_pulse_width;
    const uint16_t vbp     = base_cfg->vsync_back_porch;
    const uint16_t vfp     = base_cfg->vsync_front_porch;

    memset(&s_mipi_dev, 0, sizeof(s_mipi_dev));
    s_mipi_dev.info.test_mode              = false;
    s_mipi_dev.info.xres                   = w;
    s_mipi_dev.info.yres                   = h;
    s_mipi_dev.info.target_xres            = w;
    s_mipi_dev.info.target_yres            = h;
    s_mipi_dev.info.interpolation_en       = 0;
    s_mipi_dev.info.test_mode_color        = 0x0000FF;
    s_mipi_dev.info.bg_color               = 0x000000;
    s_mipi_dev.info.format                 = FORMAT_RGB888;
    s_mipi_dev.info.len                    = LEN_256;
    s_mipi_dev.info.interlaced_mode        = INTERLACED_NONE;
    s_mipi_dev.info.rotate                 = ROTATE_0;
    s_mipi_dev.info.drive_mode             = LCD_MIPI;
    s_mipi_dev.info.adjust.r_gain          = 1.0f;
    s_mipi_dev.info.adjust.g_gain          = 1.0f;
    s_mipi_dev.info.adjust.b_gain          = 1.0f;
    s_mipi_dev.info.adjust.bright_gain     = 1.0f;
    s_mipi_dev.info.adjust.contrast_gain   = 1.0f;
    s_mipi_dev.info.adjust.saturation_gain = 1.0f;
    s_mipi_dev.info.adjust.mean            = 128;
    s_mipi_dev.info.adjust.angle           = 0;
    s_mipi_dev.info.adjust.mode            = 0;
    s_mipi_dev.info.in_rbs                 = false;
    s_mipi_dev.info.out_rbs                = false;
    s_mipi_dev.info.in_fmt                 = in_fmt;
    s_mipi_dev.info.out_fmt                = LCD_OUT_RGB888;
    s_mipi_dev.info.dither_en              = false;
    s_mipi_dev.info.in_bt601               = false;
    s_mipi_dev.info.out_bt601              = false;

    /* AC792N_Develop_Board physical MIPI lane routing: x2=CLK, x4=D0, x3=D1 */
    s_mipi_dev.lane_mapping.x0_lane = MIPI_LANE_DIS;
    s_mipi_dev.lane_mapping.x1_lane = MIPI_LANE_DIS;
    s_mipi_dev.lane_mapping.x2_lane = MIPI_LANE_EN | MIPI_LANE_CLK;
    s_mipi_dev.lane_mapping.x3_lane = (base_cfg->n_lanes >= 2U) ? (MIPI_LANE_EN | MIPI_LANE_D1) : MIPI_LANE_DIS;
    s_mipi_dev.lane_mapping.x4_lane = MIPI_LANE_EN | MIPI_LANE_D0;

    s_mipi_dev.video_timing.video_mode = VIDEO_STREAM_VIDEO;
    s_mipi_dev.video_timing.sync_mode  = SYNC_PULSE_MODE;
    s_mipi_dev.video_timing.color_mode = COLOR_FORMAT_RGB888;
    s_mipi_dev.video_timing.pixel_type = PIXEL_RGB888;
    s_mipi_dev.video_timing.virtual_ch = 0;
    s_mipi_dev.video_timing.hs_eotp_en = true;

    s_mipi_dev.video_timing.dsi_vdo_vsa_v   = vsa;
    s_mipi_dev.video_timing.dsi_vdo_vbp_v   = vbp;
    s_mipi_dev.video_timing.dsi_vdo_vact_v  = h;
    s_mipi_dev.video_timing.dsi_vdo_vfp_v   = vfp;
    s_mipi_dev.video_timing.dsi_vdo_hsa_v   = _tkl_mipi_calc_h_ticks(hsa, out_bpp, 10);
    s_mipi_dev.video_timing.dsi_vdo_hbp_v   = _tkl_mipi_calc_h_ticks(hbp, out_bpp, 10);
    s_mipi_dev.video_timing.dsi_vdo_hact_v  = _tkl_mipi_calc_h_ticks(w, out_bpp, 0);
    s_mipi_dev.video_timing.dsi_vdo_hfp_v   = _tkl_mipi_calc_h_ticks(hfp, out_bpp, 6);
    s_mipi_dev.video_timing.dsi_vdo_bllp0_v = _tkl_mipi_calc_h_ticks(hbp + w + hfp, out_bpp, 10);
    s_mipi_dev.video_timing.dsi_vdo_bllp1_v = _tkl_mipi_calc_h_ticks(w, out_bpp, 0);

    s_mipi_dev.timing.tval_lpx   = ((80U * freq_mhz / 1000U) / 2U - 1U);
    s_mipi_dev.timing.tval_wkup  = ((100000U * freq_mhz / 1000U) / 8U - 1U);
    s_mipi_dev.timing.tval_c_pre = ((40U * freq_mhz / 1000U) / 2U - 1U);
    s_mipi_dev.timing.tval_c_sot = ((300U * freq_mhz / 1000U) / 2U - 1U);
    s_mipi_dev.timing.tval_c_eot = ((100U * freq_mhz / 1000U) / 2U - 1U);
    s_mipi_dev.timing.tval_c_brk = ((150U * freq_mhz / 1000U) / 2U - 1U);
    s_mipi_dev.timing.tval_d_pre = ((60U * freq_mhz / 1000U) / 2U - 1U);
    s_mipi_dev.timing.tval_d_sot = ((160U * freq_mhz / 1000U) / 2U - 1U);
    s_mipi_dev.timing.tval_d_eot = ((100U * freq_mhz / 1000U) / 2U - 1U);
    s_mipi_dev.timing.tval_d_brk = ((150U * freq_mhz / 1000U) / 2U - 1U);
    s_mipi_dev.timing.tval_c_rdy = 400U;

    s_mipi_dev.pll4.pll_freq = freq_mhz;
    s_mipi_dev.debug_mode    = false;

    s_frame_bytes = (uint32_t)w * (uint32_t)h * bytes_per_pixel;
    s_next_addr   = 0U;
    s_started     = false;
    memset(&s_active_frame, 0, sizeof(s_active_frame));

    dsi_dev_init(&s_mipi_dev);
    s_initialized = true;
    return OPRT_OK;
}

OPERATE_RET tkl_mipi_dsi_deinit(void)
{
    if (!s_initialized) {
        return OPRT_OK;
    }

    /* Detach the frame-end ISR and freeze the state with IRQs masked: once
     * mipi_set_isr_cb(0) returns no hook can start or latch another address,
     * so the pending frame below is the only completion left to deliver. */
    uint32_t irq_mask    = tkl_system_enter_critical();
    bool     was_started = s_started;
    s_next_addr          = 0U;
    if (was_started) {
        mipi_set_isr_cb(0U);
    }

    tkl_mipi_dsi_flush_frame_t pending = s_active_frame;
    memset(&s_active_frame, 0, sizeof(s_active_frame));
    s_initialized = false;
    s_started     = false;
    s_frame_bytes = 0U;
    tkl_system_exit_critical(irq_mask);

    /* Stop scanout first, then release the last accepted frame exactly once:
     * the DMA can no longer read it at this point. */
    dsi_dev_deinit();
    if (was_started) {
        dmm_deinit();
    }

    if (pending.free_cb != NULL && pending.buffer != NULL) {
        pending.free_cb(pending.buffer);
    }

    return OPRT_OK;
}

OPERATE_RET tkl_mipi_dsi_tx_cmd(uint8_t cmd, const void *param, uint32_t size)
{
    if (!s_initialized) {
        return OPRT_RESOURCE_NOT_READY;
    }
    if (size > 0U && param == NULL) {
        return OPRT_INVALID_PARM;
    }

    if (size == 0U) {
        dcs_send_short_p0(cmd);
        return OPRT_OK;
    }
    if (size == 1U) {
        dcs_send_short_p1(cmd, ((const uint8_t *)param)[0]);
        return OPRT_OK;
    }
    if (size + 1U > 255U) {
        return OPRT_INVALID_PARM;
    }

    uint8_t  stack_buf[64];
    uint8_t *pkt = stack_buf;
    if (size + 1U > sizeof(stack_buf)) {
        pkt = (uint8_t *)tkl_system_malloc(size + 1U);
        if (pkt == NULL) {
            return OPRT_MALLOC_FAILED;
        }
    }

    pkt[0] = cmd;
    memcpy(&pkt[1], param, size);
    dcs_send_long_packet(pkt, (u8)(size + 1U));

    if (pkt != stack_buf) {
        tkl_system_free(pkt);
    }
    return OPRT_OK;
}

/**
 * @brief Deliver the single completion notification for one consumed frame.
 *
 * A NULL free_cb marks a borrowed frame: the caller keeps it alive and there is
 * nothing to notify.
 */
static void _tkl_mipi_dsi_release(tkl_mipi_dsi_flush_frame_t *frame)
{
    if (frame->free_cb != NULL) {
        frame->free_cb(frame->buffer);
    }
}

OPERATE_RET tkl_mipi_dsi_flush(tkl_mipi_dsi_flush_frame_t *frame)
{
    /* These rejections happen before the frame is consumed: the caller keeps
     * ownership and no free_cb will ever fire for it. */
    if (frame == NULL || frame->buffer == NULL) {
        return OPRT_INVALID_PARM;
    }
    if (!s_initialized) {
        return OPRT_RESOURCE_NOT_READY;
    }

    uintptr_t raw_addr     = (uintptr_t)frame->buffer;
    uintptr_t aligned_addr = raw_addr & ~(uintptr_t)31U;
    uint32_t  aligned_len  = (uint32_t)(((raw_addr + s_frame_bytes + 31U) & ~(uintptr_t)31U) - aligned_addr);
    if (aligned_len > 0U) {
        DcuFlushRegion((u32 *)aligned_addr, aligned_len);
    }

    if (!s_started) {
        s_active_frame = *frame;
        s_next_addr    = 0U;
        s_started      = true;

        dsi_video_kick_start();
        dmm_config(&s_mipi_dev.info);
        mipi_set_isr_cb((u32)(uintptr_t)_tkl_mipi_dsi_frame_end_hook);
        mipi_start_display((u32)(uintptr_t)frame->buffer);
        return OPRT_OK;
    }

    /* From here on the frame is consumed. Every failure path returns
     * OPRT_COM_ERROR (never OPRT_INVALID_PARM / OPRT_RESOURCE_NOT_READY) and
     * delivers exactly one completion, so the caller knows the slot is owed to
     * this call and must not release it itself. */
    tkl_mipi_dsi_flush_frame_t prev = s_active_frame;
    s_next_addr                     = (uintptr_t)frame->buffer;
    __asm__ volatile("" ::: "memory");

    /* Wait until DMM VSYNC ISR latches s_next_addr (allow extra retries under heavy bus load). */
    for (int retry = 0; retry < 5 && s_next_addr != 0U; retry++) {
        mipi_wait_fb_swap_finish(0);
    }

    uint32_t irq_mask  = tkl_system_enter_critical();
    bool     timed_out = (s_next_addr != 0U);
    if (timed_out) {
        /* ISR did not latch the pending buffer: cancel swap atomically while IRQs are masked. */
        s_next_addr = 0U;
    }
    tkl_system_exit_critical(irq_mask);

    if (timed_out) {
        /* Keep prev active because DMM is still scanning it; release the
         * rejected frame through its one completion notification. A buffer
         * aliasing the active frame is not released here - it is still being
         * scanned - and the bus layer rejects such a submission before it
         * reaches this point. */
        if (frame->buffer != prev.buffer) {
            _tkl_mipi_dsi_release(frame);
        }
        return OPRT_COM_ERROR;
    }

    s_active_frame = *frame;
    if (prev.buffer != NULL && prev.buffer != frame->buffer) {
        _tkl_mipi_dsi_release(&prev);
    }

    return OPRT_OK;
}

#else /* !JIELI_SELECTED_CHIP_WL83 */

OPERATE_RET tkl_mipi_dsi_set_input_mode(BOOL_T decompress)
{
    (void)decompress;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_dsi_init(const TUYA_MIPI_BASE_CFG_T *base_cfg)
{
    (void)base_cfg;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_dsi_deinit(void)
{
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_dsi_tx_cmd(uint8_t cmd, const void *param, uint32_t size)
{
    (void)cmd;
    (void)param;
    (void)size;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_dsi_flush(tkl_mipi_dsi_flush_frame_t *frame)
{
    if (frame == NULL || frame->buffer == NULL) {
        return OPRT_INVALID_PARM;
    }
    return OPRT_RESOURCE_NOT_READY;
}

#endif /* JIELI_SELECTED_CHIP_WL83 */
