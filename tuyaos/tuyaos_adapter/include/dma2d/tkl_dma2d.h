/**
 * @file tkl_dma2d.h
 * @brief TKL DMA2D adapter interface.
 *
 * @copyright Copyright (c) 2021-2026 Tuya Inc. All Rights Reserved.
 */

#ifndef __TKL_DMA2D_H__
#define __TKL_DMA2D_H__

#include "tuya_cloud_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief dma2d interrupt mode
 */
typedef enum {
    TUYA_DMA2D_TRANS_COMPLETE_ISR,
    TUYA_DMA2D_TRANS_ERROR_ISR,
} TUYA_DMA2D_IRQ_E;

typedef struct {
    uint16_t x_axis;
    uint16_t y_axis;
} TKL_DMA2D_POINT_T;

typedef struct {
    TUYA_FRAME_FMT_E  type;
    uint8_t          *pbuf;
    uint16_t          width;
    uint16_t          height;
    TKL_DMA2D_POINT_T axis;
    uint16_t          width_cp;
    uint16_t          height_cp;
} TKL_DMA2D_FRAME_INFO_T;

typedef void (*TUYA_DMA2D_IRQ_CB)(TUYA_DMA2D_IRQ_E type, void *args);

/**
 * @brief dma2d interrupt config
 */
typedef struct {
    TUYA_DMA2D_IRQ_CB cb;
    void             *arg;
} TUYA_DMA2D_BASE_CFG_T;

/**
 * @brief dma2d init
 */
OPERATE_RET tkl_dma2d_init(const TUYA_DMA2D_BASE_CFG_T *cfg);

/**
 * @brief dma2d deinit
 */
OPERATE_RET tkl_dma2d_deinit(void);

/**
 * @brief codec convert
 */
OPERATE_RET tkl_dma2d_convert(TKL_DMA2D_FRAME_INFO_T *src, TKL_DMA2D_FRAME_INFO_T *dst);

/**
 * @brief hardware memcopy
 */
OPERATE_RET tkl_dma2d_memcpy(TKL_DMA2D_FRAME_INFO_T *src, TKL_DMA2D_FRAME_INFO_T *dst);

#ifdef __cplusplus
}
#endif

#endif /* __TKL_DMA2D_H__ */
