/**
 * @file tkl_dvp.c
 * @brief Jieli WL82 camera TKL: vendor video pipeline behind the Tuya DVP TDD.
 *
 * Two board paths share one TKL contract, and the board Kconfig choice picks
 * exactly one of them:
 *
 *   JIELI_BOARD_CAMERA_DVP  J1 24-pin DVP  -> dev_open("video0") + VIDIOC overlay
 *   JIELI_BOARD_CAMERA_SPI  J4 12-pin SPI  -> dev_open("spi2") for the data;
 *                                            the GC0310 is configured by the
 *                                            TDD over IIC1, no video1 device
 *
 * The board has both connectors, but PA2/PA3/PA4 and PH0-PH3 are wired to
 * both, so they cannot run together. On both paths the sensor itself is
 * configured by the board's TDD: the DVP side hands its tables to the vendor
 * ISC through a timing-only descriptor, and the SPI side never opens video1.
 * This file only moves frames and provides the DVP timing the ISC latches.
 *
 * @copyright Copyright (c) 2021-2026 Tuya Inc. All Rights Reserved.
 */

#include "tkl_dvp.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "tkl_memory.h"
#include "tkl_system.h"
#include "tkl_thread.h"
#include "tkl_mutex.h"
#include "tkl_semaphore.h"

#include "device.h"
#include "device/gpio.h"
#include "video/video.h"
#include "video/video_ioctl.h"
#include "video/camera.h"
#include "asm/jpeg_codec.h"

#if defined(JIELI_SELECTED_CHIP_WL82) && ((defined(JIELI_BOARD_CAMERA_DVP) && (JIELI_BOARD_CAMERA_DVP == 1)) ||        \
                                          (defined(JIELI_BOARD_CAMERA_SPI) && (JIELI_BOARD_CAMERA_SPI == 1)))

/* The board names the camera geometry; these are only the fallbacks for a
 * build that did not stage them. */
#if !defined(JIELI_BOARD_CAMERA_WIDTH)
#define JIELI_BOARD_CAMERA_WIDTH 640
#endif
#if !defined(JIELI_BOARD_CAMERA_HEIGHT)
#define JIELI_BOARD_CAMERA_HEIGHT 480
#endif

#define CAM_TAG "camera"

/* common_lib.a has no prototype in the public headers. Both paths read DMA
 * targets from the CPU, so invalidate the lines before touching them. */
extern void flushinv_dcache(void *ptr, int len);

static TUYA_DVP_CFG_T        s_cfg;
static bool                  s_inited;
static bool                  s_started;
static uint16_t              s_width  = JIELI_BOARD_CAMERA_WIDTH;
static uint16_t              s_height = JIELI_BOARD_CAMERA_HEIGHT;
static TKL_MUTEX_HANDLE      s_lock   = NULL;
static TKL_THREAD_HANDLE     s_thread = NULL;
static volatile int          s_running     = 0;
static volatile int          s_stopped     = 1;
static void                 *s_video_dev   = NULL;
static uint32_t              s_frame_id    = 0;
static uint32_t              s_frame_count = 0;
static uint32_t              s_frame_drops = 0;

/* Hand a packed frame to the TDD-owned buffer. A NULL assign means the
 * consumer is behind: refuse the frame rather than reuse one already
 * delivered. */
static void camera_deliver_frame(uint8_t *data, uint32_t len, uint16_t width, uint16_t height, TUYA_FRAME_FMT_E fmt)
{
    TUYA_DVP_FRAME_MANAGE_T *frame;

    if (data == NULL || len == 0U || s_cfg.inter_cfg.assign_cb == NULL) {
        return;
    }

    frame = s_cfg.inter_cfg.assign_cb(fmt, s_cfg.inter_cfg.cb_param);
    if (frame == NULL || frame->data == NULL) {
        s_frame_drops++;
        return;
    }
    if (len > frame->data_len) {
        len = frame->data_len;
    }

    memcpy(frame->data, data, len);
    frame->frame_id          = ++s_frame_id;
    frame->is_frame_complete = 1;
    frame->is_i_frame        = 0;
    frame->frame_fmt         = fmt;
    frame->width             = width;
    frame->height            = height;
    frame->data_len          = len;
    frame->total_frame_len   = len;

    if (s_cfg.inter_cfg.post_cb != NULL) {
        s_cfg.inter_cfg.post_cb(frame, s_cfg.inter_cfg.cb_param);
    }

    if (s_frame_count++ == 0) {
        printf("[%s] first frame: %ux%u fmt=%d len=%u\n", CAM_TAG, (unsigned)width, (unsigned)height, (int)fmt,
               (unsigned)len);
    }
}

/* ------------------------------------------------------------------------- */
/* DVP: J1 / video0                                                          */
/* ------------------------------------------------------------------------- */
#if defined(JIELI_BOARD_CAMERA_DVP) && (JIELI_BOARD_CAMERA_DVP == 1)

/* DVP-only state. The overlay target must be a 32-byte aligned BSS array (the
 * ISP DMA writes it and the vendor demo uses the same storage class), and it
 * must stay inside this guard: on an SPI-only build the array would otherwise
 * reserve 614,400 bytes of SDRAM heap that the SPI frame pool needs. */
static uint8_t          *s_yuv_buf      = NULL;
static uint8_t s_yuv_buf_mem[(uint32_t)JIELI_BOARD_CAMERA_WIDTH * (uint32_t)JIELI_BOARD_CAMERA_HEIGHT * 2U] __attribute__((aligned(32)));
/* The sensor runs at the board geometry (the TDD configures it there) and the
 * TKL decimates to whatever the caller asked for, so keep the two apart. */
#define DVP_SENSOR_WIDTH       ((uint32_t)JIELI_BOARD_CAMERA_WIDTH)
#define DVP_SENSOR_HEIGHT      ((uint32_t)JIELI_BOARD_CAMERA_HEIGHT)
#define DVP_STAGE_NUM          1
#define DVP_JPEG_BUF_SIZE      (128U * 1024U)
#define DVP_JPEG_STRIDE_FRAMES 5U
static uint8_t  s_jpeg_buf[DVP_JPEG_BUF_SIZE] __attribute__((aligned(32)));
static uint8_t  s_stage_mem[(uint32_t)JIELI_BOARD_CAMERA_WIDTH * (uint32_t)JIELI_BOARD_CAMERA_HEIGHT * 2U] __attribute__((aligned(32)));
static uint32_t s_jpeg_frame_div = 0;

/* Timing-only sensor descriptor. The TDD configures the GC2145 over TKL I2C
 * before tkl_dvp_start(), so what the vendor video framework still needs from
 * a "sensor" is the parallel-bus shape and the geometry the ISC should latch.
 * The ops below are deliberately no-ops: touching the sensor here would undo
 * the register table the TDD just wrote. */
static int32_t dvp_timing_sensor_check(uint8_t isp_dev, uint32_t reset_gpio, uint32_t pwdn_gpio)
{
    (void)isp_dev;
    (void)reset_gpio;
    (void)pwdn_gpio;
    return 0;
}

static int32_t dvp_timing_sensor_init(uint8_t isp_dev, uint16_t *width, uint16_t *height, uint8_t *format, uint8_t *frame_freq)
{
    (void)isp_dev;
    (void)format;
    if (width != NULL) {
        *width = (uint16_t)DVP_SENSOR_WIDTH;
    }
    if (height != NULL) {
        *height = (uint16_t)DVP_SENSOR_HEIGHT;
    }
    if (frame_freq != NULL) {
        *frame_freq = (uint8_t)JIELI_BOARD_CAMERA_FPS;
    }
    return 0;
}

static int32_t dvp_timing_sensor_set_size_fps(uint16_t *width, uint16_t *height, uint8_t *freq)
{
    (void)width;
    (void)height;
    (void)freq;
    return 0;
}

REGISTER_CAMERA(GC2145_TIMING) = {
    .logo        = "GC2145",
    .isp_dev     = ISP_DEV_NONE,
    .in_format   = SEN_IN_FORMAT_YUYV,
    .mbus_type   = SEN_MBUS_PARALLEL,
    .mbus_config = SEN_MBUS_DATA_WIDTH_8B | SEN_MBUS_HSYNC_ACTIVE_HIGH | SEN_MBUS_PCLK_SAMPLE_FALLING |
                   SEN_MBUS_VSYNC_ACTIVE_HIGH,
#if defined(JIELI_BOARD_CAMERA_HV_SYNC_SWAP) && (JIELI_BOARD_CAMERA_HV_SYNC_SWAP == 1)
    /* The vendor GC2145 descriptor sets this whenever the vendor config has
     * CONFIG_CAMERA_H_V_EXCHANGE (on for WL82/AC791): SYNC0 is wired to VSYNC
     * and SYNC1 to HSYNC. Without it the ISP only reports "isc line err" and
     * never completes a frame. */
    .sync_config  = SEN_MBUS_SYNC0_VSYNC_SYNC1_HSYNC,
#endif
    .fps          = JIELI_BOARD_CAMERA_FPS,
    .sen_size     = {(uint16_t)DVP_SENSOR_WIDTH, (uint16_t)DVP_SENSOR_HEIGHT},
    .cap_fps      = JIELI_BOARD_CAMERA_FPS,
    .sen_cap_size = {(uint16_t)DVP_SENSOR_WIDTH, (uint16_t)DVP_SENSOR_HEIGHT},
    .ops          = {
        .sensor_check = dvp_timing_sensor_check,
        .init         = dvp_timing_sensor_init,
        .set_size_fps = dvp_timing_sensor_set_size_fps,
    },
};

static uint8_t          *s_stage[DVP_STAGE_NUM];
static uint8_t           s_stage_count   = 0;
static uint8_t           s_stage_tail    = 0;
static TKL_SEM_HANDLE    s_stage_sem     = NULL;
static TKL_THREAD_HANDLE s_proc_thread   = NULL;
static volatile int      s_proc_running  = 0;
static volatile int      s_proc_exited   = 1;
static int               s_first_frame_logged = 0;
static uint8_t          *s_yuv_packed   = NULL;
static uint8_t           s_yuv_packed_mem[(uint32_t)JIELI_BOARD_CAMERA_WIDTH * (uint32_t)JIELI_BOARD_CAMERA_HEIGHT * 2U] __attribute__((aligned(32)));
static uint32_t          s_yuv_buf_size = 0;  /* one sensor frame (overlay + staging) */
static uint32_t          s_yuv_out_size = 0;  /* one delivered frame (cfg geometry)  */

/* Stop and join the conversion thread. A timeout keeps the handle and the
 * buffers: tkl_thread_release only requests deletion, so freeing staging
 * slots or the packed buffer while the task still converts them would be a
 * use-after-free. The caller must keep the whole session alive on failure. */
static OPERATE_RET dvp_proc_join(void)
{
    int waited;

    if (s_proc_thread == NULL) {
        return OPRT_OK;
    }

    s_proc_running = 0;
    if (s_stage_sem != NULL) {
        tkl_semaphore_post(s_stage_sem);
    }
    for (waited = 0; waited < 100 && !s_proc_exited; waited++) {
        tkl_system_sleep(10);
    }
    if (!s_proc_exited) {
        return OPRT_COM_ERROR;
    }

    tkl_thread_release(s_proc_thread);
    s_proc_thread = NULL;
    return OPRT_OK;
}

/* video0 hands back planar YUV422P (Y, then U, then V); TDL's YUV422
 * contract is the packed UYVY group (TUYA_YUV422_UYVY = 0), which is also
 * what the display converter expects by default. Interleave here so every
 * consumer sees one format on both the DVP and SPI paths. */
/* The delivered frame is a 1:1 centre crop of the sensor raster: pixels are
 * copied, never scaled, so a 4:3 sensor on a 2:3 panel loses the outer columns
 * instead of being squeezed. The source pointers are volatile so pi32v2 never
 * folds two samples into a misaligned wide load; the destination is written as
 * one aligned 32-bit word per pixel pair. */
static void yuv422p_crop_to_packed_yuyv(const uint8_t *src, uint8_t *dst, uint32_t in_w, uint32_t in_h,
                                        uint32_t out_w, uint32_t out_h)
{
    size_t              y_size = (size_t)in_w * (size_t)in_h;
    const volatile uint8_t *y_plane = (const volatile uint8_t *)src;
    const volatile uint8_t *u_plane = (const volatile uint8_t *)(src + y_size);
    const volatile uint8_t *v_plane = u_plane + y_size / 2U;
    const uint32_t      x_off  = ((in_w - out_w) / 2U) & ~1U;
    const uint32_t      y_off  = (in_h - out_h) / 2U;

    for (uint32_t row = 0; row < out_h; row++) {
        const volatile uint8_t *y_row  = y_plane + (size_t)(y_off + row) * in_w + x_off;
        const volatile uint8_t *u_row  = u_plane + (size_t)(y_off + row) * (in_w / 2U) + x_off / 2U;
        const volatile uint8_t *v_row  = v_plane + (size_t)(y_off + row) * (in_w / 2U) + x_off / 2U;
        uint32_t          *out    = (uint32_t *)(void *)(dst + (size_t)row * out_w * 2U);

        for (uint32_t col = 0; col < out_w / 2U; col++) {
            uint32_t  word = (uint32_t)u_row[col] | ((uint32_t)y_row[2U * col] << 8) |
                       ((uint32_t)v_row[col] << 16) | ((uint32_t)y_row[2U * col + 1U] << 24);

            out[col] = word;
        }
    }
}

static void yuv422p_crop_to_planar(const uint8_t *src, uint8_t *dst, uint32_t in_w, uint32_t in_h, uint32_t out_w,
                                   uint32_t out_h)
{
    size_t                  in_y_size  = (size_t)in_w * (size_t)in_h;
    size_t                  out_y_size = (size_t)out_w * (size_t)out_h;
    const volatile uint8_t *y_plane    = (const volatile uint8_t *)src;
    const volatile uint8_t *u_plane    = (const volatile uint8_t *)(src + in_y_size);
    const volatile uint8_t *v_plane    = u_plane + in_y_size / 2U;
    uint8_t                *y_dst      = dst;
    uint8_t                *u_dst      = dst + out_y_size;
    uint8_t                *v_dst      = u_dst + out_y_size / 2U;
    const uint32_t          x_off      = ((in_w - out_w) / 2U) & ~1U;
    const uint32_t          y_off      = (in_h - out_h) / 2U;

    for (uint32_t row = 0; row < out_h; row++) {
        const volatile uint8_t *y_row = y_plane + (size_t)(y_off + row) * in_w + x_off;
        const volatile uint8_t *u_row = u_plane + (size_t)(y_off + row) * (in_w / 2U) + x_off / 2U;
        const volatile uint8_t *v_row = v_plane + (size_t)(y_off + row) * (in_w / 2U) + x_off / 2U;
        uint8_t                *yd    = y_dst + (size_t)row * out_w;
        uint8_t                *ud    = u_dst + (size_t)row * (out_w / 2U);
        uint8_t                *vd    = v_dst + (size_t)row * (out_w / 2U);

        for (uint32_t col = 0; col < out_w; col++) {
            yd[col] = y_row[col];
        }
        for (uint32_t col = 0; col < out_w / 2U; col++) {
            ud[col] = u_row[col];
            vd[col] = v_row[col];
        }
    }
}

static void dvp_deliver_jpeg(const uint8_t *src)
{
    struct jpeg_encode_req req;
    const uint8_t         *planar = src;
    size_t                 y_size = (size_t)s_width * (size_t)s_height;

    if ((s_jpeg_frame_div++ % DVP_JPEG_STRIDE_FRAMES) != 0U) {
        return;
    }
    if (s_width != DVP_SENSOR_WIDTH || s_height != DVP_SENSOR_HEIGHT) {
        yuv422p_crop_to_planar(src, s_yuv_packed, DVP_SENSOR_WIDTH, DVP_SENSOR_HEIGHT, s_width, s_height);
        planar = s_yuv_packed;
    }

    flushinv_dcache((void *)planar, (int)(y_size * 2U));
    flushinv_dcache(s_jpeg_buf, (int)DVP_JPEG_BUF_SIZE);

    memset(&req, 0, sizeof(req));
    req.q        = 8;
    req.format   = JPG_SAMP_FMT_YUV422;
    req.data.buf = s_jpeg_buf;
    req.data.len = DVP_JPEG_BUF_SIZE;
    req.width    = s_width;
    req.height   = s_height;
    req.y        = (u8 *)planar;
    req.u        = (u8 *)(planar + y_size);
    req.v        = (u8 *)(planar + y_size + y_size / 2U);

    if (jpeg_encode_one_image(&req) == 0 && req.data.len > 0U && req.data.len <= DVP_JPEG_BUF_SIZE) {
        flushinv_dcache(s_jpeg_buf, (int)req.data.len);
        camera_deliver_frame(s_jpeg_buf, req.data.len, s_width, s_height, TUYA_FRAME_FMT_JPEG);
    }
}

/* Converts and delivers frames on its own task: the capture thread only copies
 * the vendor buffer out and releases it, so it returns to the driver quickly. */
static void dvp_process_thread(void *arg)
{
    (void)arg;

    while (s_proc_running) {
        uint8_t idx;

        if (tkl_semaphore_wait(s_stage_sem, 100) != OPRT_OK) {
            continue;
        }
        if (!s_proc_running) {
            break;
        }
        tkl_mutex_lock(s_lock);
        if (s_stage_count == 0U) {
            tkl_mutex_unlock(s_lock);
            continue;
        }
        idx = s_stage_tail;
        tkl_mutex_unlock(s_lock);

        if (s_cfg.output_mode == TUYA_CAMERA_OUTPUT_JPEG || s_cfg.output_mode == TUYA_CAMERA_OUTPUT_JPEG_YUV422_BOTH) {
            dvp_deliver_jpeg(s_stage[idx]);
        }
        if (s_cfg.output_mode == TUYA_CAMERA_OUTPUT_YUV422 ||
            s_cfg.output_mode == TUYA_CAMERA_OUTPUT_JPEG_YUV422_BOTH) {
            yuv422p_crop_to_packed_yuyv(s_stage[idx], s_yuv_packed, DVP_SENSOR_WIDTH, DVP_SENSOR_HEIGHT, s_width,
                                        s_height);
            camera_deliver_frame(s_yuv_packed, s_yuv_out_size, s_width, s_height, TUYA_FRAME_FMT_YUV422);
        }

        if (!s_first_frame_logged) {
            s_first_frame_logged = 1;
            printf("[%s] first frame delivered\n", CAM_TAG);
        }

        tkl_mutex_lock(s_lock);
        s_stage_tail = (uint8_t)((s_stage_tail + 1U) % DVP_STAGE_NUM);
        s_stage_count--;
        tkl_mutex_unlock(s_lock);
    }
    s_proc_exited = 1;
}

static void dvp_capture_thread(void *arg)
{
    struct video_format fmt;
    struct yuv_image    yuv;
    int                 err;

    (void)arg;

    /* The vendor's DVP examples open the YUV overlay channel as
     * "video0.2"; keep a bare "video0" fallback for profiles that register
     * the node without sub-devices. */
    s_video_dev = dev_open("video0.2", NULL);
    if (s_video_dev == NULL) {
        s_video_dev = dev_open("video0", NULL);
    }
    if (s_video_dev == NULL) {
        printf("[%s] video0 open failed (no DVP sensor?)\n", CAM_TAG);
        s_stopped = 1;
        return;
    }

    {
        char                      logo[16] = {0};
        struct camera_device_info info;

        memset(&info, 0, sizeof(info));
        if (dev_ioctl(s_video_dev, CAMERA_GET_SENSOR_TYPE, (uint32_t)logo) == 0) {
            printf("[%s] sensor: %s\n", CAM_TAG, logo);
        }
        if (dev_ioctl(s_video_dev, CAMERA_GET_SENSOR_INFO, (uint32_t)&info) == 0) {
            printf("[%s] sensor info: %ux%u fps=%u real_fps=%u\n", CAM_TAG, (unsigned)info.width, (unsigned)info.height,
                   (unsigned)info.fps, (unsigned)info.real_fps);
        }
    }

    /* video0's open is what turns the sensor clock on (PH2 is an ISC output
     * channel) and brings the ISP up; the table the TDD wrote before
     * tkl_dvp_start() therefore landed on a sensor without a clock. Ask the
     * board to replay reset + tables now, exactly like the SPI path does after
     * arming SPI2. */
    {
        int r = (s_cfg.inter_cfg.setup_cb != NULL) ? s_cfg.inter_cfg.setup_cb(s_cfg.inter_cfg.cb_param)
                                                   : OPRT_INVALID_PARM;
        printf("[%s] DVP: TDD sensor restart ret=%d\n", CAM_TAG, r);
    }

    /* The vendor DVP example keeps its overlay buffer in BSS (ALIGNE(32)),
     * not on the heap. The ISP writes this buffer from DMA, so match the
     * vendor's storage class before blaming the processing path. */
    memset(&fmt, 0, sizeof(fmt));
    fmt.type        = VIDEO_BUF_TYPE_VIDEO_OVERLAY;
    fmt.pixelformat = VIDEO_PIX_FMT_YUV422;
    fmt.src_width   = (uint16_t)DVP_SENSOR_WIDTH;
    fmt.src_height  = (uint16_t)DVP_SENSOR_HEIGHT;
    fmt.win.width   = (uint16_t)DVP_SENSOR_WIDTH;
    fmt.win.height  = (uint16_t)DVP_SENSOR_HEIGHT;
    fmt.fps         = s_cfg.fps;
    fmt.static_buf  = s_yuv_buf;
    fmt.sbuf_size   = s_yuv_buf_size;

    err = dev_ioctl(s_video_dev, VIDIOC_SET_FMT, (uint32_t)&fmt);
    if (err) {
        printf("[%s] VIDIOC_SET_FMT failed: %d\n", CAM_TAG, err);
        goto out;
    }
    err = dev_ioctl(s_video_dev, VIDIOC_SET_OVERLAY, 0);
    if (err) {
        printf("[%s] VIDIOC_SET_OVERLAY failed: %d\n", CAM_TAG, err);
        goto out;
    }
    printf("[%s] SET_FMT ok, static overlay buf=%p/%u\n", CAM_TAG, (void *)s_yuv_buf, (unsigned)s_yuv_buf_size);

    printf("[%s] DVP capture started\n", CAM_TAG);
    {
        while (s_running) {
            uint32_t len;
            uint8_t slot   = DVP_STAGE_NUM;
            int     dropped = 0;

            /* Hybrid mode: SET_FMT registered the BSS buffer and SET_OVERLAY(0)
             * asks the driver to fill it; GET hands back the same address. The
             * struct is zeroed first so the fallbacks below only trigger for a
             * driver that leaves a field untouched. */
            memset(&yuv, 0, sizeof(yuv));
            err = dev_ioctl(s_video_dev, VIDIOC_GET_OVERLAY, (uint32_t)&yuv);
            if (err) {
                tkl_system_sleep(5);
                continue;
            }
            if (yuv.addr == NULL) {
                yuv.addr = s_yuv_buf;
            }
            if (yuv.size == 0U) {
                yuv.size = s_yuv_buf_size;
            }
            len = (yuv.size < s_yuv_buf_size) ? yuv.size : s_yuv_buf_size;

            /* Pause ISC hardware while reading the overlay buffer, then resume
             * before clearing the overlay so DMA cannot race with CPU reads. */
            (void)slot;
            (void)dropped;
            dev_ioctl(s_video_dev, VIDIOC_SET_HDWARE_STATE, 0);
            flushinv_dcache(yuv.addr, (int)len);
            if (s_cfg.output_mode == TUYA_CAMERA_OUTPUT_JPEG ||
                s_cfg.output_mode == TUYA_CAMERA_OUTPUT_JPEG_YUV422_BOTH) {
                dvp_deliver_jpeg(yuv.addr);
            }
            if (s_cfg.output_mode == TUYA_CAMERA_OUTPUT_YUV422 ||
                s_cfg.output_mode == TUYA_CAMERA_OUTPUT_JPEG_YUV422_BOTH) {
                yuv422p_crop_to_packed_yuyv(yuv.addr, s_yuv_packed, DVP_SENSOR_WIDTH, DVP_SENSOR_HEIGHT, s_width,
                                            s_height);
                camera_deliver_frame(s_yuv_packed, s_yuv_out_size, s_width, s_height, TUYA_FRAME_FMT_YUV422);
            }
            if (!s_first_frame_logged) {
                s_first_frame_logged = 1;
                printf("[%s] first frame delivered\n", CAM_TAG);
            }
            dev_ioctl(s_video_dev, VIDIOC_SET_HDWARE_STATE, 1);
            dev_ioctl(s_video_dev, VIDIOC_CLEAR_OVERLAY, 0);
            tkl_system_sleep(5);
        }
    }

out:
    dev_close(s_video_dev);
    s_video_dev = NULL;
    printf("[%s] DVP capture stopped\n", CAM_TAG);
    s_stopped = 1;
}

static void dvp_release(void);

static OPERATE_RET dvp_prepare(void)
{
    s_yuv_buf_size = DVP_SENSOR_WIDTH * DVP_SENSOR_HEIGHT * 2U;
    s_yuv_out_size = (uint32_t)s_width * (uint32_t)s_height * 2U;
    s_yuv_packed   = s_yuv_packed_mem;
    s_stage[0]     = s_stage_mem;
    if (tkl_semaphore_create_init(&s_stage_sem, 0, DVP_STAGE_NUM) != OPRT_OK) {
        dvp_release();
        return OPRT_COM_ERROR;
    }
    s_jpeg_frame_div = 0;
    s_stage_count    = 0;
    s_stage_tail     = 0;
    s_yuv_buf        = s_yuv_buf_mem;
    return OPRT_OK;
}

static void dvp_release(void)
{
    int i;

    s_yuv_buf = NULL;
    for (i = 0; i < DVP_STAGE_NUM; i++) {
        s_stage[i] = NULL;
    }
    s_stage_count = 0;
    s_stage_tail  = 0;
    if (s_stage_sem != NULL) {
        tkl_semaphore_release(s_stage_sem);
        s_stage_sem = NULL;
    }
    if (s_yuv_packed != NULL) {
        s_yuv_packed = NULL;
    }
}
#endif /* JIELI_BOARD_CAMERA_DVP */

/* ------------------------------------------------------------------------- */
/* SPI: J4 / spi2 + TDD sensor                                              */
/* ------------------------------------------------------------------------- */
#if defined(JIELI_BOARD_CAMERA_SPI) && (JIELI_BOARD_CAMERA_SPI == 1)

#include "asm/spi.h"

/* GC0310 over SPI always streams its native 640x480 YUYV raster: the page-0
 * crop window and the CISCTL output-size registers were both measured to leave
 * the 1288-byte row stride untouched, so a smaller sensor-side mode is not
 * available. Keep the wire geometry fixed to VGA here and decimate to the
 * configured preview size when a frame is complete. */
#define SPI_SENSOR_WIDTH  640U
#define SPI_SENSOR_HEIGHT 480U
#define SPI_LINE_BYTES    (SPI_SENSOR_WIDTH * 2U)
#define SPI_FRAME_BYTES   (SPI_LINE_BYTES * SPI_SENSOR_HEIGHT)
#define SPI_OUT_BYTES     ((uint32_t)JIELI_BOARD_CAMERA_WIDTH * (uint32_t)JIELI_BOARD_CAMERA_HEIGHT * 2U)

static void *s_spi_dev = NULL;
static uint32_t s_dbg_frames;

/* Receive path: one interrupt per wire line, like the vendor
 * Devkitboard_test/spi_camera.c demo. The block API needs a whole 618 KiB frame
 * per READ_DATA and starts losing bytes as soon as the reader is late; the line
 * path re-arms 1.3 KiB every interrupt, so a late reader only costs one line. */
#ifndef ___interrupt
#define ___interrupt __attribute__((interrupt("")))
#endif
#ifndef sec
#define sec(x) __attribute__((section(#x)))
#endif
extern void *ram_malloc(unsigned long size);
extern void ram_free(void *rmem);
extern uint8_t dma_copy_async(void *dst, void *src, int len);

#define SPI_IRQ_LINE_MID    (4U + SPI_LINE_BYTES + 4U)  /* LHEAD + payload + LEND */
#define SPI_IRQ_LINE_FIRST  (4U + SPI_IRQ_LINE_MID)     /* FHEAD + line           */
#define SPI_IRQ_BUF_NUM     8U
#define SPI_IRQ_FRAME_NUM   3U
#define SPI_IRQ_TAG_FHEAD   0xab0000ffU /* little-endian ff0000ab */
#define SPI_IRQ_TAG_LHEAD   0x800000ffU /* little-endian ff000080 */

static uint8_t          *s_irq_lines;
static uint8_t          *s_irq_frames[SPI_IRQ_FRAME_NUM];
static uint8_t          *s_irq_out;
static volatile int      s_irq_active;
static volatile uint32_t s_irq_armed;
static volatile uint32_t s_irq_row;
static volatile uint32_t s_irq_wr;
static volatile uint32_t s_irq_ready; /* completed frame index + 1, 0 = none */
static volatile uint32_t s_irq_lines_done;
static volatile uint32_t s_irq_tag_err;

static ___interrupt void spi_line_isr(void) sec(.volatile_ram_code)
{
    uint32_t row = s_irq_row;
    uint8_t *buf = s_irq_lines + (uint32_t)s_irq_armed * SPI_IRQ_LINE_FIRST;
    uint32_t tag = *(volatile uint32_t *)buf;

    JL_SPI2->CON |= BIT(14); /* clear the line interrupt */

    if (s_irq_active) {
        if (tag == (row == 0U ? SPI_IRQ_TAG_FHEAD : SPI_IRQ_TAG_LHEAD)) {
            /* Copy with the DMA engine, exactly like the vendor ISR: the next
             * line follows within ~100 us at 24 MHz PCLK, and a CPU memcpy of
             * 1280 bytes into the SDRAM frame buffer does not finish in time.
             * Both addresses are 4-byte aligned: the line buffers come from
             * ram_malloc with the head at +4/+8, and each frame row is 1280
             * bytes. Rotating 8 line buffers x SPI_IRQ_FRAME_NUM frames keep
             * the DMA ahead of the re-arm. */
            (void)dma_copy_async((void *)(s_irq_frames[s_irq_wr] + (size_t)row * SPI_LINE_BYTES),
                                 (void *)(buf + (row == 0U ? 8U : 4U)), (int)SPI_LINE_BYTES);
            row++;
            s_irq_lines_done++;
        } else {
            /* Keep the row index; the next line is re-armed for the same slot. */
            s_irq_tag_err++;
        }

        if (row >= SPI_SENSOR_HEIGHT) {
            s_irq_ready = s_irq_wr + 1U;
            s_irq_wr    = (s_irq_wr + 1U) % SPI_IRQ_FRAME_NUM;
            row         = 0U;
        }
        s_irq_row = row;

        s_irq_armed = (s_irq_armed + 1U) % SPI_IRQ_BUF_NUM;
        JL_SPI2->ADR = (uint32_t)(s_irq_lines + (uint32_t)s_irq_armed * SPI_IRQ_LINE_FIRST);
        JL_SPI2->CNT = (row == 0U || row == SPI_SENSOR_HEIGHT - 1U) ? SPI_IRQ_LINE_FIRST : SPI_IRQ_LINE_MID;
    }
}


/* The sensor packs YUYV, TDL's YUV422 contract is UYVY (TUYA_YUV422_UYVY = 0).
 * At 1:1 the frame is delivered in place, so swap the two byte pairs of every
 * pixel group; no preview buffer is needed. */
static void yuyv_to_uyvy_in_place(uint8_t *p, uint32_t bytes)
{
    for (uint32_t i = 0; i + 3U < bytes; i += 4U) {
        uint8_t y0 = p[i], u = p[i + 1U], y1 = p[i + 2U], v = p[i + 3U];

        p[i]      = u;
        p[i + 1U] = y0;
        p[i + 2U] = v;
        p[i + 3U] = y1;
    }
}

/* Nearest-neighbour decimation from the sensor's VGA raster to the configured
 * preview size, plus the byte-order change: the sensor packs YUYV, TDL's
 * YUV422 contract is UYVY (TUYA_YUV422_UYVY = 0). Only integer ratios are
 * supported (this board uses 2:1 in both axes); the caller keeps the 1:1 case
 * out of here because it has no preview buffer. The output quad
 * {U(sx), Y(sx), V(sx), Y(sx+2)} keeps the chroma pair each output pixel
 * shares with its neighbour instead of copying bytes at the wrong phase,
 * which would tint the row. */
static int spi_frame_to_preview(const uint8_t *src, uint8_t *dst)
{
    const uint32_t sw = SPI_SENSOR_WIDTH;
    const uint32_t sh = SPI_SENSOR_HEIGHT;
    const uint32_t dw = (uint32_t)JIELI_BOARD_CAMERA_WIDTH;
    const uint32_t dh = (uint32_t)JIELI_BOARD_CAMERA_HEIGHT;

    if (dw == 0 || dh == 0 || (dw & 1U) || (sw % dw) != 0 || (sh % dh) != 0) {
        /* No integer ratio: report it so the caller drops the frame instead
         * of delivering the previous preview as if it were this one. */
        return 0;
    }
    for (uint32_t y = 0; y < dh; y++) {
        const uint32_t sy   = y * (sh / dh);
        const uint8_t *srow = src + (size_t)sy * SPI_LINE_BYTES;
        uint8_t   *drow = dst + (size_t)y * dw * 2U;

        for (uint32_t x = 0; x < dw; x += 2U) {
            const uint32_t sx = x * (sw / dw);
            const uint8_t *s  = srow + (size_t)sx * 2U;
            uint8_t   *d  = drow + (size_t)x * 2U;

            d[0] = s[1]; /* U(sx)   */
            d[1] = s[0]; /* Y(sx)   */
            d[2] = s[3]; /* V(sx)   */
            d[3] = s[4]; /* Y(sx+2) */
        }
    }
    return 1;
}


/* Mirrors the vendor demo's camera_reinit: one rejected line tag means the
 * fixed-size reads no longer line up, and re-arming the same slot keeps them
 * misaligned forever. Re-arm the receiver at a frame boundary and restart the
 * sensor in the vendor's order (receiver first, then sensor head). */
static void spi_line_resync(void)
{
    JL_SPI2->CON &= ~BIT(13);
    s_irq_row    = 0;
    s_irq_ready  = 0;
    s_irq_wr     = 0;
    s_irq_armed  = 0;
    JL_SPI2->ADR = (uint32_t)s_irq_lines;
    JL_SPI2->CNT = SPI_IRQ_LINE_FIRST;
    tkl_system_sleep(20); /* vendor's settle time between arm and sensor head */
    if (s_cfg.inter_cfg.setup_cb != NULL) {
        (void)s_cfg.inter_cfg.setup_cb(s_cfg.inter_cfg.cb_param);
    }
    JL_SPI2->CON |= BIT(13);
}

static void spi_capture_thread(void *arg)
{
    uint32_t last_ms = 0;

    (void)arg;

    /* The J4 sensor clock is PH2 (shared with the DVP path on purpose). The
     * vendor sensor driver configures its registers over iic1. The vendor's
     * DevKitBoard SPI-camera example drives PH2 with CH1_PLL_24M
     * (apps/common/example/Devkitboard_test/spi_camera.c:255); CH3 is the
     * wifi_camera board's PH8 channel and does not clock this pin. */
    printf("[%s] SPI: output XCLK PH2 (CH1_PLL_24M)\n", CAM_TAG);
    gpio_output_channle(IO_PORTH_02, CH1_PLL_24M);

    /* Bring the sensor up first (open + XCLK re-arm), then arm SPI2 and only
     * then let the sensor restart its stream: the vendor order is video1.0 ->
     * 20 ms -> spi2 -> receive, and arming before the peer sends is mandatory
     * (apps/common/example/peripheral/spi/spi_slave/main.c:64). */
    /* The sensor is configured by the TDD over IIC1 (see board_com_api.c),
     * so SPI2 is the only device this file opens: no vendor video1 device is
     * involved. */

    printf("[%s] SPI: opening spi2\n", CAM_TAG);
    s_spi_dev = dev_open("spi2", NULL);
    if (s_spi_dev == NULL) {
        printf("[%s] spi2 open failed\n", CAM_TAG);
        goto out_sensor;
    }
    printf("[%s] SPI: spi2 ok\n", CAM_TAG);

    dev_ioctl(s_spi_dev, IOCTL_SPI_SET_IRQ_CPU_ID, 1);
    dev_ioctl(s_spi_dev, IOCTL_SPI_SET_IRQ_FUNC, (uint32_t)spi_line_isr);
    printf("[%s] SPI: line-IRQ mode, %u line buffers\n", CAM_TAG, (unsigned)SPI_IRQ_BUF_NUM);

    /* The vendor DevKitBoard SPI-camera demo programs the controller directly
     * after dev_open (spi_camera.c:266-272): clear bits 2/11, then enable the
     * receive direction, IRQ and slave mode. The platform attr alone left the
     * controller silent, so apply the same bits here. */
    JL_SPI2->CON &= ~BIT(2);
    JL_SPI2->CON &= ~BIT(11);
    JL_SPI2->CON |= BIT(10);
    JL_SPI2->CON |= BIT(12);
    JL_SPI2->CON |= BIT(13);
    JL_SPI2->CON |= BIT(1);
    JL_SPI2->CON |= BIT(0);

    s_irq_armed  = 0;
    s_irq_row    = 0;
    s_irq_wr     = 0;
    s_irq_ready  = 0;
    s_irq_active = 1;
    JL_SPI2->ADR = (uint32_t)s_irq_lines;
    JL_SPI2->CNT = SPI_IRQ_LINE_FIRST;

    printf("[%s] SPI capture started (%ux%u, line IRQ, first %u B / line %u B)\n", CAM_TAG, SPI_SENSOR_WIDTH,
           SPI_SENSOR_HEIGHT, (unsigned)SPI_IRQ_LINE_FIRST, (unsigned)SPI_IRQ_LINE_MID);

    /* Ask the TDD to reset and re-run its register table, so the first clock
     * SPI2 sees is a frame head. */
    {
        int r = (s_cfg.inter_cfg.setup_cb != NULL) ? s_cfg.inter_cfg.setup_cb(s_cfg.inter_cfg.cb_param)
                                                   : OPRT_INVALID_PARM;
        printf("[%s] SPI: TDD sensor restart ret=%d\n", CAM_TAG, r);
    }

    while (s_running) {
        if (s_irq_ready) {
            uint32_t idx = s_irq_ready - 1u;

            s_irq_ready = 0;
            /* The SPI DMA fills SDRAM behind the CPU cache; drop any lines
             * this frame buffer kept from an earlier delivery. */
            flushinv_dcache(s_irq_frames[idx], SPI_FRAME_BYTES);
            if (JIELI_BOARD_CAMERA_WIDTH == SPI_SENSOR_WIDTH && JIELI_BOARD_CAMERA_HEIGHT == SPI_SENSOR_HEIGHT) {
                yuyv_to_uyvy_in_place(s_irq_frames[idx], SPI_FRAME_BYTES);
                camera_deliver_frame(s_irq_frames[idx], SPI_FRAME_BYTES, SPI_SENSOR_WIDTH, SPI_SENSOR_HEIGHT,
                                     TUYA_FRAME_FMT_YUV422);
                s_dbg_frames++;
            } else if (spi_frame_to_preview(s_irq_frames[idx], s_irq_out)) {
                camera_deliver_frame(s_irq_out, SPI_OUT_BYTES, JIELI_BOARD_CAMERA_WIDTH, JIELI_BOARD_CAMERA_HEIGHT,
                                     TUYA_FRAME_FMT_YUV422);
                s_dbg_frames++;
            }
        } else {
            tkl_system_sleep(2);
        }
        {
            /* A rejected tag desynchronises the fixed-size reads; the vendor
             * demo restarts the pipeline (camera_reinit) on the same event.
             * Resync at most every 200 ms so a noisy link cannot starve the
             * capture loop. */
            static uint32_t last_tag_err;
            static uint32_t last_resync_ms;
            uint32_t   tag_err = s_irq_tag_err;

            if (tag_err != last_tag_err) {
                uint32_t now = (uint32_t)tkl_system_get_millisecond();

                last_tag_err = tag_err;
                if (now - last_resync_ms >= 200u) {
                    last_resync_ms = now;
                    printf("[%s] SPI: tag error %u, resyncing\n", CAM_TAG, (unsigned)tag_err);
                    spi_line_resync();
                }
            }
        }
        {
            uint32_t now_ms = (uint32_t)tkl_system_get_millisecond();

            if (last_ms == 0) {
                last_ms = now_ms;
            } else if (now_ms - last_ms >= 5000u) {
                printf("[%s] SPI st frames=%u lines=%u tag_err=%u\n", CAM_TAG, (unsigned)s_dbg_frames,
                       (unsigned)s_irq_lines_done, (unsigned)s_irq_tag_err);
                last_ms = now_ms;
            }
        }
    }
    s_irq_active = 0;

    dev_close(s_spi_dev);
    s_spi_dev = NULL;
out_sensor:
    gpio_clear_output_channle(IO_PORTH_02, CH1_PLL_24M);
    printf("[%s] SPI capture stopped\n", CAM_TAG);
    s_stopped = 1;
}

static OPERATE_RET spi_prepare(void)
{
    s_dbg_frames     = 0;

    /* The sensor is configured over IIC1 by the TDD before tkl_dvp_start(),
     * so it needs its MCLK from init() rather than from a vendor video1
     * open. Re-asserting the channel later is harmless. */
    printf("[%s] SPI: output XCLK PH2 early for TDD sensor init\n", CAM_TAG);
    gpio_output_channle(IO_PORTH_02, CH1_PLL_24M);
    tkl_system_sleep(5);

    /* Line buffers must live in internal RAM: the ISR runs from
     * .volatile_ram_code and the vendor warns that SDRAM line buffers
     * occasionally receive corrupt data. */
    s_irq_lines = ram_malloc((unsigned long)SPI_IRQ_BUF_NUM * SPI_IRQ_LINE_FIRST);
    if (s_irq_lines == NULL) {
        printf("[%s] no internal RAM for %u line buffers\n", CAM_TAG,
               (unsigned)(SPI_IRQ_BUF_NUM * SPI_IRQ_LINE_FIRST));
        return OPRT_MALLOC_FAILED;
    }
    for (uint32_t i = 0; i < SPI_IRQ_FRAME_NUM; i++) {
        s_irq_frames[i] = tkl_system_malloc(SPI_FRAME_BYTES);
        if (s_irq_frames[i] == NULL) {
            printf("[%s] no memory for frame %u\n", CAM_TAG, (unsigned)i);
            while (i > 0u) {
                tkl_system_free(s_irq_frames[--i]);
                s_irq_frames[i] = NULL;
            }
            ram_free(s_irq_lines);
            s_irq_lines = NULL;
            return OPRT_MALLOC_FAILED;
        }
    }
    if (JIELI_BOARD_CAMERA_WIDTH != SPI_SENSOR_WIDTH || JIELI_BOARD_CAMERA_HEIGHT != SPI_SENSOR_HEIGHT) {
        s_irq_out = tkl_system_malloc(SPI_OUT_BYTES);
        if (s_irq_out == NULL) {
            printf("[%s] no memory for %u-byte preview frame\n", CAM_TAG, (unsigned)SPI_OUT_BYTES);
            for (uint32_t i = 0; i < SPI_IRQ_FRAME_NUM; i++) {
                tkl_system_free(s_irq_frames[i]);
                s_irq_frames[i] = NULL;
            }
            ram_free(s_irq_lines);
            s_irq_lines = NULL;
            return OPRT_MALLOC_FAILED;
        }
    }
    printf("[%s] SPI buffers: lines=%p (%u B) frames=3x%u B out=%p\n", CAM_TAG, s_irq_lines,
           (unsigned)(SPI_IRQ_BUF_NUM * SPI_IRQ_LINE_FIRST), (unsigned)SPI_FRAME_BYTES, s_irq_out);
    return OPRT_OK;
}

static void spi_release(void)
{
    if (s_irq_out != NULL) {
        tkl_system_free(s_irq_out);
        s_irq_out = NULL;
    }
    for (uint32_t i = 0; i < SPI_IRQ_FRAME_NUM; i++) {
        if (s_irq_frames[i] != NULL) {
            tkl_system_free(s_irq_frames[i]);
            s_irq_frames[i] = NULL;
        }
    }
    if (s_irq_lines != NULL) {
        ram_free(s_irq_lines);
        s_irq_lines = NULL;
    }
}
#endif /* JIELI_BOARD_CAMERA_SPI */

/* ------------------------------------------------------------------------- */
/* TKL entry points                                                          */
/* ------------------------------------------------------------------------- */
OPERATE_RET tkl_dvp_init(TUYA_DVP_CFG_T *cfg)
{
    OPERATE_RET rt;

    if (cfg == NULL || cfg->inter_cfg.assign_cb == NULL) {
        return OPRT_INVALID_PARM;
    }
    if (s_inited) {
        return OPRT_INIT_MORE_THAN_ONCE;
    }
#if defined(JIELI_BOARD_CAMERA_DVP) && (JIELI_BOARD_CAMERA_DVP == 1)
    if (cfg->output_mode != TUYA_CAMERA_OUTPUT_YUV422 && cfg->output_mode != TUYA_CAMERA_OUTPUT_JPEG &&
        cfg->output_mode != TUYA_CAMERA_OUTPUT_JPEG_YUV422_BOTH) {
        return OPRT_NOT_SUPPORTED;
    }
#else
    if (cfg->output_mode != TUYA_CAMERA_OUTPUT_YUV422 && cfg->output_mode != TUYA_CAMERA_OUTPUT_JPEG &&
        cfg->output_mode != TUYA_CAMERA_OUTPUT_JPEG_YUV422_BOTH) {
        return OPRT_NOT_SUPPORTED;
    }
#endif
    if ((unsigned)cfg->sync_polarity > 3U) {
        return OPRT_INVALID_PARM;
    }
    /* The registered descriptor is both-high and static; the H-V exchange is a
     * line mapping (JIELI_BOARD_CAMERA_HV_SYNC_SWAP), not a polarity. */
    if (cfg->sync_polarity != TUYA_DVP_SYNC_MODE_0) {
        return OPRT_NOT_SUPPORTED;
    }
    if (cfg->width == 0U || cfg->height == 0U || cfg->fps == 0U) {
        return OPRT_INVALID_PARM;
    }
    /* Planar YUV422 has no odd-width chroma, and the DVP packer stores one
     * aligned 32-bit word per pixel pair (an odd width would leave every
     * other row's destination 2-byte aligned on pi32v2). */
    if ((cfg->width & 1U) != 0U) {
        return OPRT_NOT_SUPPORTED;
    }
    /* The sensor runs at the board geometry and the conversion thread copies a
     * centre crop of it, so the caller may ask for any window that fits (the
     * 320x480 panel takes 320x480 of a 640x480 raster) but never for more than
     * the sensor produces. */
    if (cfg->width > JIELI_BOARD_CAMERA_WIDTH || cfg->height > JIELI_BOARD_CAMERA_HEIGHT) {
        return OPRT_NOT_SUPPORTED;
    }

    /* The frame buffers belong to the TDD; this side only keeps the config. */
    s_cfg         = *cfg;
    s_width       = cfg->width;
    s_height      = cfg->height;
    s_frame_id    = 0;
    s_frame_count = 0;
    s_frame_drops = 0;

    if (tkl_mutex_create_init(&s_lock) != OPRT_OK) {
        memset(&s_cfg, 0, sizeof(s_cfg));
        return OPRT_COM_ERROR;
    }

#if defined(JIELI_BOARD_CAMERA_DVP) && (JIELI_BOARD_CAMERA_DVP == 1)
    rt = dvp_prepare();
#elif defined(JIELI_BOARD_CAMERA_SPI) && (JIELI_BOARD_CAMERA_SPI == 1)
    rt = spi_prepare();
#else
    rt = OPRT_NOT_SUPPORTED;
#endif
    if (rt != OPRT_OK) {
        tkl_mutex_release(s_lock);
        s_lock = NULL;
        memset(&s_cfg, 0, sizeof(s_cfg));
        return rt;
    }

    s_inited  = true;
    s_started = false;
    return OPRT_OK;
}

OPERATE_RET tkl_dvp_start(void)
{
    if (!s_inited) {
        return OPRT_COM_ERROR;
    }
    if (s_thread != NULL) {
        if (!s_stopped) {
            s_started = true;
            return OPRT_OK; /* already running */
        }
        /* The thread exited on its own (open failure). Release the stale
         * handle so this call can start a fresh session, and make sure the
         * conversion thread of that session is gone before a new one shares
         * the staging ring. */
        tkl_thread_release(s_thread);
        s_thread = NULL;
#if defined(JIELI_BOARD_CAMERA_DVP) && (JIELI_BOARD_CAMERA_DVP == 1)
        if (dvp_proc_join() != OPRT_OK) {
            printf("[%s] previous proc thread still running; start refused\n", CAM_TAG);
            return OPRT_COM_ERROR;
        }
#endif
    }

    s_running = 1;
    s_stopped = 0;

#if defined(JIELI_BOARD_CAMERA_DVP) && (JIELI_BOARD_CAMERA_DVP == 1)
    if (tkl_thread_create(&s_thread, "cam_dvp", 8192, 4, dvp_capture_thread, NULL) != OPRT_OK)
#elif defined(JIELI_BOARD_CAMERA_SPI) && (JIELI_BOARD_CAMERA_SPI == 1)
    if (tkl_thread_create(&s_thread, "cam_spi", 4096, 4, spi_capture_thread, NULL) != OPRT_OK)
#else
    if (1)
#endif
    {
        s_running = 0;
        return OPRT_COM_ERROR;
    }
#if defined(JIELI_BOARD_CAMERA_DVP) && (JIELI_BOARD_CAMERA_DVP == 1)
    /* A stop may leave undelivered frames staged; drop them so a restart
     * starts from a clean queue. */
    tkl_mutex_lock(s_lock);
    s_stage_count = 0;
    s_stage_tail  = 0;
    s_first_frame_logged = 0;
    tkl_mutex_unlock(s_lock);
    s_proc_running = 1;
    s_proc_exited  = 0;
    if (tkl_thread_create(&s_proc_thread, "cam_proc", 8192, 5, dvp_process_thread, NULL) != OPRT_OK) {
        int waited;

        s_proc_running = 0;
        s_proc_exited  = 1;
        s_running      = 0;
        /* tkl_thread_release only requests deletion and frees the argument
         * immediately, so the capture task must have seen s_running = 0 and
         * returned before its handle is released. */
        for (waited = 0; waited < 100 && !s_stopped; waited++) {
            tkl_system_sleep(10);
        }
        if (s_stopped) {
            tkl_thread_release(s_thread);
            s_thread = NULL;
        }
        return OPRT_COM_ERROR;
    }
#endif
    s_started = true;
    return OPRT_OK;
}

OPERATE_RET tkl_dvp_stop(void)
{
    int waited;

    if (!s_inited) {
        return OPRT_COM_ERROR;
    }
    if (s_thread == NULL) {
        s_started = false;
        return OPRT_OK;
    }
    s_running = 0;
    /* The capture thread closes its vendor devices (SPI2 -> sensor -> XCLK,
     * or video0) before it marks itself stopped. Wait for that teardown so a
     * later path switch sees PA2/PA3/PA4 and PH0-PH3 released, not a task that
     * was killed mid-ioctl still holding them. */
    for (waited = 0; waited < 100 && !s_stopped; waited++) {
        tkl_system_sleep(10);
    }
    if (!s_stopped) {
        /* The thread is still inside a vendor ioctl. Freeing the DMA target
         * now would leave it writing into freed memory, so keep the session
         * and report the failure. */
        printf("[%s] capture thread did not stop in 1s; keeping buffers\n", CAM_TAG);
        return OPRT_COM_ERROR;
    }
#if defined(JIELI_BOARD_CAMERA_DVP) && (JIELI_BOARD_CAMERA_DVP == 1)
    /* Join the conversion thread before releasing the capture handle: a
     * failed join must keep the session (and the staging buffers) alive so a
     * retried stop or deinit does not free memory the task still converts. */
    if (dvp_proc_join() != OPRT_OK) {
        printf("[%s] proc thread did not stop in 1s; keeping buffers\n", CAM_TAG);
        return OPRT_COM_ERROR;
    }
#endif
    tkl_thread_release(s_thread);
    s_thread  = NULL;
    s_started = false;
    return OPRT_OK;
}

OPERATE_RET tkl_dvp_deinit(void)
{
    OPERATE_RET rt;

    if (!s_inited) {
        return OPRT_COM_ERROR;
    }
    rt = tkl_dvp_stop();
    if (rt != OPRT_OK) {
        return rt;
    }

#if defined(JIELI_BOARD_CAMERA_DVP) && (JIELI_BOARD_CAMERA_DVP == 1)
    dvp_release();
#elif defined(JIELI_BOARD_CAMERA_SPI) && (JIELI_BOARD_CAMERA_SPI == 1)
    spi_release();
#endif

    memset(&s_cfg, 0, sizeof(s_cfg));
    s_inited  = false;
    s_started = false;
    if (s_lock != NULL) {
        tkl_mutex_release(s_lock);
        s_lock = NULL;
    }
    return OPRT_OK;
}

/* The WL82 video pipeline driven here encodes JPEG/MJPEG; there is no H.264
 * encoder behind it, so the TDD's bitrate knob has nothing to apply to. */
OPERATE_RET tkl_dvp_set_h264_bitrate(uint32_t kbps)
{
    (void)kbps;
    return OPRT_NOT_SUPPORTED;
}

#else /* not a WL82 camera build */

#if defined(JIELI_SELECTED_CHIP_WL83) && defined(ENABLE_DVP) && (ENABLE_DVP == 1)

#include "device/video/fb.h"
#include "asm/dcache.h"
#include "asm/jpeg_codec.h"

#define WL83_DVP_TAG               "tkl_dvp"
#define WL83_DVP_JPEG_STRIDE_FRAMES 4U
#define WL83_DVP_JPEG_BUF_SIZE      (128U * 1024U)
#define WL83_DVP_JPEG_QUALITY       8U

/* WL83 tal_image DMA2D path expects YUYV order; software fallback expects UYVY. */
#if defined(ENABLE_DMA2D) && (ENABLE_DMA2D == 1)
#define WL83_DVP_PACK_PAIR32(y0, y1, u, v) ((y0) | ((u) << 8) | ((y1) << 16) | ((v) << 24))
#define WL83_DVP_STORE_PAIR8(dst, y0, y1, u, v)                                                                        \
    do {                                                                                                               \
        *(dst)++ = (y0);                                                                                               \
        *(dst)++ = (u);                                                                                                \
        *(dst)++ = (y1);                                                                                               \
        *(dst)++ = (v);                                                                                                \
    } while (0)
#else
#define WL83_DVP_PACK_PAIR32(y0, y1, u, v) ((u) | ((y0) << 8) | ((v) << 16) | ((y1) << 24))
#define WL83_DVP_STORE_PAIR8(dst, y0, y1, u, v)                                                                        \
    do {                                                                                                               \
        *(dst)++ = (u);                                                                                                \
        *(dst)++ = (y0);                                                                                               \
        *(dst)++ = (v);                                                                                                \
        *(dst)++ = (y1);                                                                                               \
    } while (0)
#endif

static TUYA_DVP_CFG_T    s_wl83_cfg;
static bool              s_wl83_inited;
static bool              s_wl83_started;
static TKL_MUTEX_HANDLE  s_wl83_lock;
static TKL_THREAD_HANDLE s_wl83_thread;
static TKL_SEM_HANDLE    s_wl83_exit_sem;
static volatile bool     s_wl83_running;
static void             *s_wl83_video_dev;
static void             *s_wl83_fb_dev;
static uint32_t          s_wl83_frame_id;
static uint32_t          s_wl83_frame_count;
static uint32_t          s_wl83_jpeg_div;
static bool              s_wl83_jpeg_codec_inited;
static uint8_t           s_wl83_jpeg_buf[WL83_DVP_JPEG_BUF_SIZE + 32U] __attribute__((aligned(32)));

static void _wl83_yuv420_to_yuv422(const uint8_t *src, uint8_t *dst, uint16_t width, uint16_t height)
{
    uint32_t       y_plane_sz  = (uint32_t)width * (uint32_t)height;
    uint32_t       uv_stride   = (uint32_t)width / 2U;
    uint32_t       uv_plane_sz = uv_stride * ((uint32_t)height / 2U);
    const uint8_t *y_plane     = src;
    const uint8_t *u_plane     = y_plane + y_plane_sz;
    const uint8_t *v_plane     = u_plane + uv_plane_sz;

    if (((uintptr_t)dst & 3U) == 0U && (width & 1U) == 0U) {
        uint32_t *dst32 = (uint32_t *)(void *)dst;
        for (uint16_t row = 0U; row < height; row++) {
            const uint8_t *y_row = y_plane + (uint32_t)row * width;
            const uint8_t *u_row = u_plane + ((uint32_t)row >> 1) * uv_stride;
            const uint8_t *v_row = v_plane + ((uint32_t)row >> 1) * uv_stride;
            for (uint32_t x = 0U; x < uv_stride; x++) {
                uint32_t y0 = y_row[2U * x];
                uint32_t y1 = y_row[2U * x + 1U];
                uint32_t u  = u_row[x];
                uint32_t v  = v_row[x];
                *dst32++    = WL83_DVP_PACK_PAIR32(y0, y1, u, v);
            }
        }
        return;
    }

    for (uint16_t row = 0U; row < height; row++) {
        const uint8_t *y_row = y_plane + (uint32_t)row * width;
        const uint8_t *u_row = u_plane + ((uint32_t)row >> 1) * uv_stride;
        const uint8_t *v_row = v_plane + ((uint32_t)row >> 1) * uv_stride;
        for (uint32_t x = 0U; x < uv_stride; x++) {
            WL83_DVP_STORE_PAIR8(dst, y_row[2U * x], y_row[2U * x + 1U], u_row[x], v_row[x]);
        }
    }
}

static void _wl83_close_hw_locked(void)
{
    if (s_wl83_fb_dev != NULL) {
        dev_close(s_wl83_fb_dev);
        s_wl83_fb_dev = NULL;
    }
    if (s_wl83_video_dev != NULL) {
        dev_ioctl(s_wl83_video_dev, VIDIOC_OVERLAY, 0);
        dev_close(s_wl83_video_dev);
        s_wl83_video_dev = NULL;
    }
}

static void _wl83_apply_aspect_crop(void *video_fd, uint32_t out_w, uint32_t out_h)
{
    struct video_format cur_f;
    memset(&cur_f, 0, sizeof(cur_f));
    cur_f.type = VIDEO_BUF_TYPE_VIDEO_OVERLAY;
    (void)dev_ioctl(video_fd, VIDIOC_GET_FMT, (u32)&cur_f);

    uint32_t src_w = (cur_f.src_width > 0U) ? cur_f.src_width : 1280U;
    uint32_t src_h = (cur_f.src_height > 0U) ? cur_f.src_height : 720U;
    if (src_w == 0U || src_h == 0U || out_w == 0U || out_h == 0U || (src_w * out_h == out_w * src_h)) {
        return;
    }

    struct video_source_crop crop;
    memset(&crop, 0, sizeof(crop));
    if (src_w * out_h > out_w * src_h) {
        crop.height = (int)(src_h & ~1U);
        crop.width  = (int)(((src_h * out_w) / out_h) & ~1U);
    } else {
        crop.width  = (int)(src_w & ~1U);
        crop.height = (int)(((src_w * out_h) / out_w) & ~1U);
    }
    if (crop.width <= 0 || crop.height <= 0) {
        return;
    }

    crop.x_offset = (int)(((src_w - (uint32_t)crop.width) / 2U) & ~1U);
    crop.y_offset = (int)(((src_h - (uint32_t)crop.height) / 2U) & ~1U);
    int crop_rc   = dev_ioctl(video_fd, VIDIOC_SET_DIS_CROP, (u32)&crop);
    if (crop_rc != 0) {
        printf("[%s] VIDIOC_SET_DIS_CROP (%d,%d %dx%d) failed: %d\n", WL83_DVP_TAG, crop.x_offset, crop.y_offset,
               crop.width, crop.height, crop_rc);
    }
}

static void _wl83_dvp_task(void *arg)
{
    (void)arg;
    struct fb_map_user map;

    while (s_wl83_running) {
        bool got = false;

        tkl_mutex_lock(s_wl83_lock);
        if (s_wl83_running && s_wl83_fb_dev != NULL) {
            memset(&map, 0, sizeof(map));
            dev_ioctl(s_wl83_fb_dev, FBIOGET_FBUFFER_INUSED, (int)&map);
            if ((u32)map.baddr != 0U) {
                got = true;
            }
        }
        tkl_mutex_unlock(s_wl83_lock);

        if (!got) {
            tkl_system_sleep(1U);
            continue;
        }

        uint16_t w          = (map.width > 0U) ? map.width : s_wl83_cfg.width;
        uint16_t h          = (map.height > 0U) ? map.height : s_wl83_cfg.height;
        uint32_t yuv420_len = (uint32_t)w * (uint32_t)h * 3U / 2U;
        uint32_t out_len    = (uint32_t)w * (uint32_t)h * 2U;

        if (yuv420_len > 0U) {
            uintptr_t raw_addr     = (uintptr_t)map.baddr;
            uintptr_t aligned_addr = raw_addr & ~(uintptr_t)31U;
            uint32_t  aligned_len  = (uint32_t)(((raw_addr + yuv420_len + 31U) & ~(uintptr_t)31U) - aligned_addr);
            DcuInvalidRegion((u32 *)aligned_addr, aligned_len);
        }

        bool want_raw  = (s_wl83_cfg.output_mode == TUYA_CAMERA_OUTPUT_YUV422 ||
                          s_wl83_cfg.output_mode == TUYA_CAMERA_OUTPUT_JPEG_YUV422_BOTH);
        bool want_jpeg = (s_wl83_cfg.output_mode == TUYA_CAMERA_OUTPUT_JPEG ||
                          s_wl83_cfg.output_mode == TUYA_CAMERA_OUTPUT_JPEG_YUV422_BOTH);

        TUYA_DVP_FRAME_MANAGE_T *frame = NULL;
        if (want_raw && s_wl83_cfg.inter_cfg.assign_cb != NULL) {
            frame = s_wl83_cfg.inter_cfg.assign_cb(TUYA_FRAME_FMT_YUV422, s_wl83_cfg.inter_cfg.cb_param);
        }
        if (frame != NULL) {
            if (frame->data != NULL && frame->data_len >= out_len) {
                _wl83_yuv420_to_yuv422((const uint8_t *)map.baddr, frame->data, w, h);
                frame->frame_id          = ++s_wl83_frame_id;
                frame->is_frame_complete = 1U;
                frame->is_i_frame        = 0U;
                frame->frame_fmt         = TUYA_FRAME_FMT_YUV422;
                frame->width             = w;
                frame->height            = h;
                frame->data_len          = out_len;
                frame->total_frame_len   = out_len;
            } else {
                frame->is_frame_complete = 0U;
                frame->data_len          = 0U;
                frame->total_frame_len   = 0U;
            }
        }

        TUYA_DVP_FRAME_MANAGE_T *jpeg_frame = NULL;
        if (want_jpeg && ((s_wl83_jpeg_div++ % WL83_DVP_JPEG_STRIDE_FRAMES) == 0U) &&
            s_wl83_cfg.inter_cfg.assign_cb != NULL) {
            struct jpeg_encode_req req;
            uintptr_t              y_size = (uintptr_t)w * (uintptr_t)h;

            DcuFlushinvRegion((u32 *)s_wl83_jpeg_buf, WL83_DVP_JPEG_BUF_SIZE);
            memset(&req, 0, sizeof(req));
            req.q        = WL83_DVP_JPEG_QUALITY;
            req.format   = JPG_SAMP_FMT_YUV420;
            req.data.buf = s_wl83_jpeg_buf;
            req.data.len = WL83_DVP_JPEG_BUF_SIZE;
            req.width    = w;
            req.height   = h;
            req.y        = (u8 *)map.baddr;
            req.u        = (u8 *)((const uint8_t *)map.baddr + y_size);
            req.v        = (u8 *)((const uint8_t *)map.baddr + y_size + y_size / 4U);

            if (jpeg_encode_one_image(&req) == 0 && req.data.len > 0U && req.data.len <= WL83_DVP_JPEG_BUF_SIZE) {
                DcuFlushinvRegion((u32 *)s_wl83_jpeg_buf, (req.data.len + 31U) & ~31U);
                jpeg_frame = s_wl83_cfg.inter_cfg.assign_cb(TUYA_FRAME_FMT_JPEG, s_wl83_cfg.inter_cfg.cb_param);
                if (jpeg_frame != NULL) {
                    if (jpeg_frame->data != NULL && jpeg_frame->data_len >= req.data.len) {
                        memcpy(jpeg_frame->data, s_wl83_jpeg_buf, req.data.len);
                        jpeg_frame->frame_id          = ++s_wl83_frame_id;
                        jpeg_frame->is_frame_complete = 1U;
                        jpeg_frame->is_i_frame        = 1U;
                        jpeg_frame->frame_fmt         = TUYA_FRAME_FMT_JPEG;
                        jpeg_frame->width             = w;
                        jpeg_frame->height            = h;
                        jpeg_frame->data_len          = req.data.len;
                        jpeg_frame->total_frame_len   = req.data.len;
                    } else {
                        jpeg_frame->is_frame_complete = 0U;
                        jpeg_frame->data_len          = 0U;
                        jpeg_frame->total_frame_len   = 0U;
                    }
                }
            }
        }

        tkl_mutex_lock(s_wl83_lock);
        if (s_wl83_fb_dev != NULL && map.baddr != NULL) {
            dev_ioctl(s_wl83_fb_dev, FBIOPUT_FBUFFER_INUSED, (int)&map);
        }
        tkl_mutex_unlock(s_wl83_lock);

        if (frame != NULL) {
            if (s_wl83_cfg.inter_cfg.post_cb != NULL) {
                s_wl83_cfg.inter_cfg.post_cb(frame, s_wl83_cfg.inter_cfg.cb_param);
            }
            if (frame->is_frame_complete && s_wl83_frame_count++ == 0U) {
                printf("[%s] first frame: %ux%u len=%u\n", WL83_DVP_TAG, (unsigned)w, (unsigned)h, (unsigned)out_len);
            }
        }
        if (jpeg_frame != NULL && s_wl83_cfg.inter_cfg.post_cb != NULL) {
            s_wl83_cfg.inter_cfg.post_cb(jpeg_frame, s_wl83_cfg.inter_cfg.cb_param);
        }
    }

    if (s_wl83_exit_sem != NULL) {
        tkl_semaphore_post(s_wl83_exit_sem);
    }
}

OPERATE_RET tkl_dvp_init(TUYA_DVP_CFG_T *cfg)
{
    if (cfg == NULL || cfg->width == 0U || cfg->height == 0U || cfg->inter_cfg.assign_cb == NULL ||
        cfg->inter_cfg.post_cb == NULL) {
        return OPRT_INVALID_PARM;
    }
    if (cfg->output_mode != TUYA_CAMERA_OUTPUT_YUV422 && cfg->output_mode != TUYA_CAMERA_OUTPUT_JPEG &&
        cfg->output_mode != TUYA_CAMERA_OUTPUT_JPEG_YUV422_BOTH) {
        return OPRT_NOT_SUPPORTED;
    }
    if (s_wl83_lock == NULL && tkl_mutex_create_init(&s_wl83_lock) != OPRT_OK) {
        return OPRT_COM_ERROR;
    }
    if (s_wl83_inited) {
        OPERATE_RET rt = tkl_dvp_deinit();
        if (rt != OPRT_OK) {
            return rt;
        }
    }

    tkl_mutex_lock(s_wl83_lock);
    s_wl83_cfg         = *cfg;
    s_wl83_frame_id    = 0U;
    s_wl83_frame_count = 0U;
    s_wl83_jpeg_div    = 0U;
    s_wl83_inited      = true;
    tkl_mutex_unlock(s_wl83_lock);
    return OPRT_OK;
}

OPERATE_RET tkl_dvp_start(void)
{
    if (!s_wl83_inited) {
        return OPRT_RESOURCE_NOT_READY;
    }

    tkl_mutex_lock(s_wl83_lock);
    if (s_wl83_started) {
        tkl_mutex_unlock(s_wl83_lock);
        return OPRT_OK;
    }

    if ((s_wl83_cfg.output_mode == TUYA_CAMERA_OUTPUT_JPEG ||
         s_wl83_cfg.output_mode == TUYA_CAMERA_OUTPUT_JPEG_YUV422_BOTH) &&
        !s_wl83_jpeg_codec_inited) {
        if (jpeg_codec_init() == 0) {
            s_wl83_jpeg_codec_inited = true;
        } else {
            printf("[%s] jpeg_codec_init failed\n", WL83_DVP_TAG);
        }
    }

    void *video_fd = dev_open("video0.2", NULL);
    if (video_fd == NULL) {
        printf("[%s] dev_open(video0.2) failed\n", WL83_DVP_TAG);
        tkl_mutex_unlock(s_wl83_lock);
        return OPRT_COM_ERROR;
    }

    struct video_format f;
    memset(&f, 0, sizeof(f));
    f.type         = VIDEO_BUF_TYPE_VIDEO_OVERLAY;
    f.win.width    = s_wl83_cfg.width;
    f.win.height   = s_wl83_cfg.height;
    f.pixelformat  = VIDEO_PIX_FMT_YUV420;
    f.private_data = (void *)"fb5";

    if (dev_ioctl(video_fd, VIDIOC_SET_FMT, (u32)&f) != 0) {
        printf("[%s] VIDIOC_SET_FMT %ux%u failed\n", WL83_DVP_TAG, s_wl83_cfg.width, s_wl83_cfg.height);
        dev_close(video_fd);
        tkl_mutex_unlock(s_wl83_lock);
        return OPRT_COM_ERROR;
    }
    if (dev_ioctl(video_fd, VIDIOC_OVERLAY, 1) != 0) {
        printf("[%s] VIDIOC_OVERLAY(1) failed\n", WL83_DVP_TAG);
        dev_close(video_fd);
        tkl_mutex_unlock(s_wl83_lock);
        return OPRT_COM_ERROR;
    }

    _wl83_apply_aspect_crop(video_fd, s_wl83_cfg.width, s_wl83_cfg.height);

    u32   fb_parm = (VIDEO_PIX_FMT_YUV420 << 16) | 0;
    void *fb_fd   = dev_open("fb5", (void *)(uintptr_t)fb_parm);
    if (fb_fd == NULL) {
        printf("[%s] dev_open(fb5) failed\n", WL83_DVP_TAG);
        dev_ioctl(video_fd, VIDIOC_OVERLAY, 0);
        dev_close(video_fd);
        tkl_mutex_unlock(s_wl83_lock);
        return OPRT_COM_ERROR;
    }

    s_wl83_video_dev = video_fd;
    s_wl83_fb_dev    = fb_fd;
    if (s_wl83_exit_sem == NULL) {
        (void)tkl_semaphore_create_init(&s_wl83_exit_sem, 0, 1);
    } else {
        while (tkl_semaphore_wait(s_wl83_exit_sem, 0U) == OPRT_OK) {
        }
    }
    s_wl83_running = true;
    tkl_mutex_unlock(s_wl83_lock);

    if (tkl_thread_create(&s_wl83_thread, "tkl_dvp_wl83", 4096, TKL_THREAD_PRI_ABOVE_NORMAL, _wl83_dvp_task, NULL) !=
        OPRT_OK) {
        tkl_mutex_lock(s_wl83_lock);
        s_wl83_running = false;
        _wl83_close_hw_locked();
        tkl_mutex_unlock(s_wl83_lock);
        return OPRT_COM_ERROR;
    }

    tkl_mutex_lock(s_wl83_lock);
    s_wl83_started = true;
    tkl_mutex_unlock(s_wl83_lock);
    return OPRT_OK;
}

OPERATE_RET tkl_dvp_stop(void)
{
    if (!s_wl83_inited) {
        return OPRT_RESOURCE_NOT_READY;
    }

    tkl_mutex_lock(s_wl83_lock);
    if (!s_wl83_started) {
        tkl_mutex_unlock(s_wl83_lock);
        return OPRT_OK;
    }
    s_wl83_running = false;
    tkl_mutex_unlock(s_wl83_lock);

    if (s_wl83_thread != NULL) {
        if (s_wl83_exit_sem != NULL && tkl_semaphore_wait(s_wl83_exit_sem, 2000U) != OPRT_OK) {
            printf("[%s] capture thread did not stop in 2s\n", WL83_DVP_TAG);
            return OPRT_COM_ERROR;
        }
        (void)tkl_thread_release(s_wl83_thread);
        s_wl83_thread = NULL;
    }

    tkl_mutex_lock(s_wl83_lock);
    _wl83_close_hw_locked();
    s_wl83_started = false;
    tkl_mutex_unlock(s_wl83_lock);
    return OPRT_OK;
}

OPERATE_RET tkl_dvp_deinit(void)
{
    if (!s_wl83_inited) {
        return OPRT_OK;
    }
    OPERATE_RET rt = tkl_dvp_stop();
    if (rt != OPRT_OK) {
        return rt;
    }
    if (s_wl83_exit_sem != NULL) {
        tkl_semaphore_release(s_wl83_exit_sem);
        s_wl83_exit_sem = NULL;
    }
    tkl_mutex_lock(s_wl83_lock);
    memset(&s_wl83_cfg, 0, sizeof(s_wl83_cfg));
    s_wl83_inited = false;
    tkl_mutex_unlock(s_wl83_lock);
    return OPRT_OK;
}

OPERATE_RET tkl_dvp_set_h264_bitrate(uint32_t kbps)
{
    (void)kbps;
    return OPRT_NOT_SUPPORTED;
}

#else

OPERATE_RET tkl_dvp_init(TUYA_DVP_CFG_T *cfg)
{
    (void)cfg;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_dvp_deinit(void)
{
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_dvp_start(void)
{
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_dvp_stop(void)
{
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_dvp_set_h264_bitrate(uint32_t kbps)
{
    (void)kbps;
    return OPRT_NOT_SUPPORTED;
}

#endif

#endif
