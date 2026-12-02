/**
 * @file tkl_dma2d.c
 * @brief TKL DMA2D adapter for Jieli WL83 (AC792N).
 *
 * Accelerates YUV422 -> RGB565/RGB888 color conversion and 2D memory copies
 * through WL83 hardware JLDMA2D, keeping D-cache coherent across DDR transfers.
 *
 * @copyright Copyright (c) 2021-2026 Tuya Inc. All Rights Reserved.
 */

#include "tkl_dma2d.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#if defined(JIELI_SELECTED_CHIP_WL83)

#include "generic/typedef.h"
#include "asm/dcache.h"
#include "asm/dma2d_driver.h"
#include "tkl_mutex.h"
#include "tkl_system.h"

static TKL_MUTEX_HANDLE  s_dma2d_lock;
static TUYA_DMA2D_IRQ_CB s_irq_cb;
static void             *s_irq_arg;
static bool              s_hw_inited;
static uint8_t           s_yuv422_rbs = 1U;

static void _ensure_lock(void)
{
    if (s_dma2d_lock != NULL) {
        return;
    }

    TKL_MUTEX_HANDLE new_lock = NULL;
    if (tkl_mutex_create_init(&new_lock) != OPRT_OK || new_lock == NULL) {
        return;
    }

    uint32_t irq_mask  = tkl_system_enter_critical();
    bool     installed = false;
    if (s_dma2d_lock == NULL) {
        s_dma2d_lock = new_lock;
        installed    = true;
    }
    tkl_system_exit_critical(irq_mask);

    if (!installed) {
        (void)tkl_mutex_release(new_lock);
    }
}

static int _to_jldma2d_fmt(TUYA_FRAME_FMT_E fmt, uint32_t *out_fmt, uint32_t *out_bpp)
{
    switch (fmt) {
    case TUYA_FRAME_FMT_YUV422:
    case TUYA_FRAME_FMT_YUYV:
        *out_fmt = JLDMA2D_FORMAT_YUV422_BT601;
        *out_bpp = 2U;
        return 0;
    case TUYA_FRAME_FMT_RGB565:
        *out_fmt = JLDMA2D_FORMAT_RGB565;
        *out_bpp = 2U;
        return 0;
    case TUYA_FRAME_FMT_RGB888:
        *out_fmt = JLDMA2D_FORMAT_RGB888;
        *out_bpp = 3U;
        return 0;
    default:
        return -1;
    }
}

static void _dcache_flush(const void *buf, uint32_t len)
{
    if (buf == NULL || len == 0U) {
        return;
    }
    uintptr_t start = (uintptr_t)buf & ~(uintptr_t)31U;
    uint32_t  bytes = (uint32_t)((((uintptr_t)buf + len + 31U) & ~(uintptr_t)31U) - start);
    DcuFlushRegion((u32 *)start, bytes);
}

static void _dcache_inv(void *buf, uint32_t len)
{
    if (buf == NULL || len == 0U) {
        return;
    }
    uintptr_t start = (uintptr_t)buf & ~(uintptr_t)31U;
    uint32_t  bytes = (uint32_t)((((uintptr_t)buf + len + 31U) & ~(uintptr_t)31U) - start);
    DcuFlushinvRegion((u32 *)start, bytes);
}

static void _dcache_flush_rect(const uint8_t *buf, uint32_t row_bytes, uint32_t stride, uint16_t rows)
{
    if (buf == NULL || row_bytes == 0U || rows == 0U) {
        return;
    }
    if (row_bytes == stride) {
        _dcache_flush(buf, (uint32_t)rows * stride);
        return;
    }
    for (uint16_t r = 0U; r < rows; r++) {
        _dcache_flush(buf + (uint32_t)r * stride, row_bytes);
    }
}

static void _dcache_prep_dst_rect(uint8_t *buf, uint32_t row_bytes, uint32_t stride, uint16_t rows)
{
    if (buf == NULL || row_bytes == 0U || rows == 0U) {
        return;
    }
    if (row_bytes == stride) {
        _dcache_inv(buf, (uint32_t)rows * stride);
        return;
    }
    for (uint16_t r = 0U; r < rows; r++) {
        _dcache_inv(buf + (uint32_t)r * stride, row_bytes);
    }
}

static void _dcache_finish_dst_rect(uint8_t *buf, uint32_t row_bytes, uint32_t stride, uint16_t rows)
{
    if (buf == NULL || row_bytes == 0U || rows == 0U) {
        return;
    }
    if (row_bytes == stride && (((uintptr_t)buf | ((uint32_t)rows * stride)) & 31U) == 0U) {
        DcuInvalidRegion((u32 *)buf, (uint32_t)rows * stride);
        return;
    }
    /* For partial rects or unaligned boundaries, only invalidate strictly covered
     * 32-byte cache lines so neighbor writes sharing edge lines or stride gaps are kept. */
    for (uint16_t r = 0U; r < rows; r++) {
        uintptr_t row_addr = (uintptr_t)(buf + (uint32_t)r * stride);
        uintptr_t start    = (row_addr + 31U) & ~(uintptr_t)31U;
        uintptr_t end      = (row_addr + row_bytes) & ~(uintptr_t)31U;
        if (end > start) {
            DcuInvalidRegion((u32 *)start, (uint32_t)(end - start));
        }
    }
}

static void _probe_yuv422_rbs(void)
{
    /* Pure red YUYV pair: Y=82, U=90, Y=82, V=240 */
    static uint8_t  src_test[64] __attribute__((aligned(32)));
    static uint16_t dst_test[32] __attribute__((aligned(32)));

    uint16_t r0 = 0U, r1 = 0U;
    for (uint8_t rbs = 0U; rbs <= 1U; rbs++) {
        memset(src_test, 0, sizeof(src_test));
        memset(dst_test, 0, sizeof(dst_test));
        src_test[0] = 82U;
        src_test[1] = 90U;
        src_test[2] = 82U;
        src_test[3] = 240U;
        _dcache_flush(src_test, sizeof(src_test));
        _dcache_inv(dst_test, sizeof(dst_test));

        dma2d_input_layer_params_t fg = {0};
        fg.data                       = src_test;
        fg.stride                     = 4U;
        fg.format                     = JLDMA2D_FORMAT_YUV422_BT601;
        fg.rbs                        = rbs;

        dma2d_out_layer_params_t out = {0};
        out.data                     = (uint8_t *)dst_test;
        out.stride                   = 4U;
        out.format                   = JLDMA2D_FORMAT_RGB565;
        out.w                        = 2U;
        out.h                        = 1U;
        out.dither_en                = 0U;

        dma2d_reset_all_regs();
        dma2d_create_task();
        dma2d_set_fg_layer(&fg);
        dma2d_set_out_layer(&out);
        dma2d_set_mode(JLDMA2D_M2M_PFC);
        dma2d_run();
        dma2d_wait_done();
        _dcache_inv(dst_test, sizeof(dst_test));

        if (rbs == 0U) {
            r0 = dst_test[0];
        } else {
            r1 = dst_test[0];
        }
    }
    /* High red channel bits (bits 15:11 >= 24) identify the matching YUYV order */
    uint16_t red0 = (uint16_t)((r0 >> 11) & 0x1FU);
    uint16_t red1 = (uint16_t)((r1 >> 11) & 0x1FU);
    s_yuv422_rbs  = (red1 >= red0) ? 1U : 0U;
}

static void _ensure_hw_init_locked(void)
{
    if (!s_hw_inited) {
        dma2d_init();
        s_hw_inited = true;
        _probe_yuv422_rbs();
    }
}

OPERATE_RET tkl_dma2d_init(const TUYA_DMA2D_BASE_CFG_T *cfg)
{
    _ensure_lock();
    if (s_dma2d_lock != NULL) {
        tkl_mutex_lock(s_dma2d_lock);
    }

    _ensure_hw_init_locked();

    if (cfg != NULL) {
        s_irq_cb  = cfg->cb;
        s_irq_arg = cfg->arg;
    } else {
        s_irq_cb  = NULL;
        s_irq_arg = NULL;
    }

    if (s_dma2d_lock != NULL) {
        tkl_mutex_unlock(s_dma2d_lock);
    }
    return OPRT_OK;
}

OPERATE_RET tkl_dma2d_deinit(void)
{
    if (s_dma2d_lock != NULL) {
        tkl_mutex_lock(s_dma2d_lock);
    }
    s_irq_cb  = NULL;
    s_irq_arg = NULL;
    if (s_dma2d_lock != NULL) {
        tkl_mutex_unlock(s_dma2d_lock);
    }
    return OPRT_OK;
}

static OPERATE_RET _run_dma2d_transfer(TKL_DMA2D_FRAME_INFO_T *src, TKL_DMA2D_FRAME_INFO_T *dst, bool force_copy)
{
    if (src == NULL || dst == NULL || src->pbuf == NULL || dst->pbuf == NULL) {
        return OPRT_INVALID_PARM;
    }
    if (src->axis.x_axis >= src->width || src->axis.y_axis >= src->height || dst->axis.x_axis >= dst->width ||
        dst->axis.y_axis >= dst->height) {
        return OPRT_INVALID_PARM;
    }

    uint32_t src_fmt = 0U, src_bpp = 0U;
    uint32_t dst_fmt = 0U, dst_bpp = 0U;
    if (_to_jldma2d_fmt(src->type, &src_fmt, &src_bpp) != 0 || _to_jldma2d_fmt(dst->type, &dst_fmt, &dst_bpp) != 0) {
        return OPRT_NOT_SUPPORTED;
    }

    uint16_t cp_w = (src->width_cp > 0U) ? src->width_cp : src->width;
    uint16_t cp_h = (src->height_cp > 0U) ? src->height_cp : src->height;
    if ((uint32_t)src->axis.x_axis + cp_w > src->width) {
        cp_w = src->width - src->axis.x_axis;
    }
    if ((uint32_t)src->axis.y_axis + cp_h > src->height) {
        cp_h = src->height - src->axis.y_axis;
    }
    if ((uint32_t)dst->axis.x_axis + cp_w > dst->width) {
        cp_w = dst->width - dst->axis.x_axis;
    }
    if ((uint32_t)dst->axis.y_axis + cp_h > dst->height) {
        cp_h = dst->height - dst->axis.y_axis;
    }
    if (cp_w == 0U || cp_h == 0U) {
        return OPRT_INVALID_PARM;
    }

    _ensure_lock();
    if (s_dma2d_lock != NULL) {
        tkl_mutex_lock(s_dma2d_lock);
    }

    _ensure_hw_init_locked();

    uint32_t src_stride    = (uint32_t)src->width * src_bpp;
    uint32_t dst_stride    = (uint32_t)dst->width * dst_bpp;
    uint32_t src_row_bytes = (uint32_t)cp_w * src_bpp;
    uint32_t dst_row_bytes = (uint32_t)cp_w * dst_bpp;
    uint8_t *src_ptr       = src->pbuf + ((uint32_t)src->axis.y_axis * src->width + src->axis.x_axis) * src_bpp;
    uint8_t *dst_ptr       = dst->pbuf + ((uint32_t)dst->axis.y_axis * dst->width + dst->axis.x_axis) * dst_bpp;

    _dcache_flush_rect(src_ptr, src_row_bytes, src_stride, cp_h);
    _dcache_prep_dst_rect(dst_ptr, dst_row_bytes, dst_stride, cp_h);

    dma2d_reset_all_regs();
    dma2d_create_task();

    if (force_copy && src_fmt == dst_fmt) {
        dma2d_copy(dst_ptr, dst_stride, src_ptr, src_stride, dst_fmt, cp_w, cp_h);
    } else {
        dma2d_input_layer_params_t fg = {0};
        fg.data                       = src_ptr;
        fg.stride                     = src_stride;
        fg.format                     = (uint8_t)src_fmt;
        fg.rbs                        = (src_fmt == JLDMA2D_FORMAT_YUV422_BT601) ? s_yuv422_rbs : 0U;

        dma2d_out_layer_params_t out = {0};
        out.data                     = dst_ptr;
        out.stride                   = dst_stride;
        out.format                   = (uint8_t)dst_fmt;
        out.w                        = cp_w;
        out.h                        = cp_h;
        out.endian                   = 0U;
        out.rbs                      = 0U;
        out.dither_en                = 1U;

        dma2d_set_fg_layer(&fg);
        dma2d_set_out_layer(&out);
        dma2d_set_mode((src_fmt == dst_fmt) ? JLDMA2D_M2M : JLDMA2D_M2M_PFC);
    }

    dma2d_run();
    dma2d_wait_done();
    _dcache_finish_dst_rect(dst_ptr, dst_row_bytes, dst_stride, cp_h);

    TUYA_DMA2D_IRQ_CB cb  = s_irq_cb;
    void             *arg = s_irq_arg;
    if (s_dma2d_lock != NULL) {
        tkl_mutex_unlock(s_dma2d_lock);
    }

    if (cb != NULL) {
        cb(TUYA_DMA2D_TRANS_COMPLETE_ISR, arg);
    }
    return OPRT_OK;
}

OPERATE_RET tkl_dma2d_convert(TKL_DMA2D_FRAME_INFO_T *src, TKL_DMA2D_FRAME_INFO_T *dst)
{
    return _run_dma2d_transfer(src, dst, false);
}

OPERATE_RET tkl_dma2d_memcpy(TKL_DMA2D_FRAME_INFO_T *src, TKL_DMA2D_FRAME_INFO_T *dst)
{
    return _run_dma2d_transfer(src, dst, true);
}

#else /* !JIELI_SELECTED_CHIP_WL83 */

OPERATE_RET tkl_dma2d_init(const TUYA_DMA2D_BASE_CFG_T *cfg)
{
    (void)cfg;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_dma2d_deinit(void)
{
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_dma2d_convert(TKL_DMA2D_FRAME_INFO_T *src, TKL_DMA2D_FRAME_INFO_T *dst)
{
    (void)src;
    (void)dst;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_dma2d_memcpy(TKL_DMA2D_FRAME_INFO_T *src, TKL_DMA2D_FRAME_INFO_T *dst)
{
    (void)src;
    (void)dst;
    return OPRT_NOT_SUPPORTED;
}

#endif /* JIELI_SELECTED_CHIP_WL83 */
