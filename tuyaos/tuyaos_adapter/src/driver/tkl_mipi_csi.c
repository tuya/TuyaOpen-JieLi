/**
 * @file tkl_mipi_csi.c
 * @brief TKL MIPI-CSI adapter implementing tools/porting/adapter/mipi/tkl_mipi_csi.h.
 *
 * On WL83 this drives the vendor video0.2 + fb5 ISP/scaler raw capture path for
 * ch1 pull/push streams, invalidating D-cache before CPU reads and returning fb5
 * buffers cleanly via free_cb. ch3 encodes the pulled I420 frame to JPEG with
 * the vendor hardware encoder and pushes it through the output callback.
 *
 * @copyright Copyright (c) 2021-2026 Tuya Inc. All Rights Reserved.
 */

#include "tkl_mipi_csi.h"
#include "tkl_memory.h"
#include "tkl_mutex.h"
#include "tkl_semaphore.h"
#include "tkl_system.h"
#include "tkl_thread.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(JIELI_SELECTED_CHIP_WL83)

#include "generic/typedef.h"
#include "device/device.h"
#include "device/video/fb.h"
#include "device/video/video.h"
#include "device/video/video_ioctl.h"
#include "asm/dcache.h"
#include "asm/jpeg_codec.h"

#define CSI_JPEG_STRIDE_FRAMES 4U
#define CSI_JPEG_BUF_SIZE      (128U * 1024U)
#define CSI_JPEG_QUALITY       8U

typedef struct {
    TUYA_MEDIA_BUF_T   pub;
    struct fb_map_user map;
    uint32_t           gen;
} TKL_CSI_BUF_WRAP_T;

typedef struct {
    TUYA_MEDIA_BUF_T pub;
} TKL_CSI_JPEG_BUF_T;

static TKL_MUTEX_HANDLE        s_csi_lock;
static bool                    s_initialized;
static volatile bool           s_streaming;
static volatile bool           s_ch_cancelled[TUYA_CAMERA_FRAME_CHANNEL_MAX];
static bool                    s_ch1_enabled;
static TUYA_MEDIA_OUTPUT_CFG_T s_ch1_cfg;
static bool                    s_ch3_enabled;
static TUYA_MEDIA_OUTPUT_CFG_T s_ch3_cfg;
static TUYA_CAMERA_FRAME_CFG_T s_sensor_cfg;
static uint8_t                 s_jpeg_buf[CSI_JPEG_BUF_SIZE + 32U] __attribute__((aligned(32)));
static volatile bool           s_jpeg_in_use;
static bool                    s_jpeg_codec_inited;
static uint32_t                s_jpeg_frame_div;
static TUYA_CAMERA_EVENT_CB    s_event_cb;
static void                 *s_event_arg;

static void             *s_video_dev;
static void             *s_fb_dev;
static uint32_t          s_stream_gen;
static TKL_THREAD_HANDLE s_push_thread;
static TKL_SEM_HANDLE    s_push_exit_sem;
static volatile bool     s_push_running;

static void _csi_emit_event(TUYA_CAMERA_EVENT_E ev)
{
    if (s_event_cb != NULL) {
        s_event_cb(ev, s_event_arg);
    }
}

static void _csi_ensure_lock(void)
{
    if (s_csi_lock == NULL) {
        (void)tkl_mutex_create_init(&s_csi_lock);
    }
}

static bool _csi_jpeg_claim(void)
{
    bool     claimed  = false;
    uint32_t irq_mask = tkl_system_enter_critical();

    if (!s_jpeg_in_use) {
        s_jpeg_in_use = true;
        claimed       = true;
    }

    tkl_system_exit_critical(irq_mask);
    return claimed;
}

static void _csi_jpeg_release(void)
{
    uint32_t irq_mask = tkl_system_enter_critical();

    s_jpeg_in_use = false;

    tkl_system_exit_critical(irq_mask);
}

static void _csi_jpeg_buf_free(TUYA_MEDIA_BUF_T *frame)
{
    if (frame == NULL) {
        return;
    }

    _csi_jpeg_release();
    tkl_system_free((TKL_CSI_JPEG_BUF_T *)frame);
}

static void _csi_deliver_jpeg(const uint8_t *src, uint16_t width, uint16_t height)
{
    struct jpeg_encode_req req;
    TKL_CSI_JPEG_BUF_T    *wrap;
    uintptr_t              y_size;

    if (!s_ch3_enabled || s_ch3_cfg.cb == NULL || s_ch_cancelled[TUYA_CAMERA_FRAME_CHANNEL_3]) {
        return;
    }
    if (src == NULL || width == 0U || height == 0U) {
        return;
    }
    if ((s_jpeg_frame_div++ % CSI_JPEG_STRIDE_FRAMES) != 0U) {
        return;
    }
    if (!_csi_jpeg_claim()) {
        return;
    }

    wrap = (TKL_CSI_JPEG_BUF_T *)tkl_system_malloc(sizeof(TKL_CSI_JPEG_BUF_T));
    if (wrap == NULL) {
        _csi_jpeg_release();
        _csi_emit_event(TUYA_CAMERA_EVENT_ERR_ALLOC);
        return;
    }
    memset(wrap, 0, sizeof(*wrap));

    y_size = (uintptr_t)width * (uintptr_t)height;

    DcuFlushinvRegion((u32 *)s_jpeg_buf, CSI_JPEG_BUF_SIZE);

    memset(&req, 0, sizeof(req));
    req.q        = CSI_JPEG_QUALITY;
    req.format   = JPG_SAMP_FMT_YUV420;
    req.data.buf = s_jpeg_buf;
    req.data.len = CSI_JPEG_BUF_SIZE;
    req.width    = width;
    req.height   = height;
    req.y        = (u8 *)src;
    req.u        = (u8 *)(src + y_size);
    req.v        = (u8 *)(src + y_size + y_size / 4U);

    if (jpeg_encode_one_image(&req) != 0 || req.data.len == 0U || req.data.len > CSI_JPEG_BUF_SIZE) {
        tkl_system_free(wrap);
        _csi_jpeg_release();
        _csi_emit_event(TUYA_CAMERA_EVENT_ERR_VENC);
        return;
    }

    DcuFlushinvRegion((u32 *)s_jpeg_buf, (req.data.len + 31U) & ~31U);

    wrap->pub.buffer    = s_jpeg_buf;
    wrap->pub.length    = req.data.len;
    wrap->pub.free_cb   = _csi_jpeg_buf_free;
    wrap->pub.channel   = TUYA_CAMERA_FRAME_CHANNEL_3;
    wrap->pub.format    = TUYA_FRAME_FMT_JPEG;
    wrap->pub.timestamp = (uint64_t)tkl_system_get_millisecond();
    wrap->pub.width     = width;
    wrap->pub.height    = height;
    wrap->pub.priv      = wrap;
    wrap->pub.user_args = s_ch3_cfg.arg;

    s_ch3_cfg.cb(&wrap->pub);
}

static void _csi_media_buf_free(TUYA_MEDIA_BUF_T *frame)
{
    if (frame == NULL) {
        return;
    }

    TKL_CSI_BUF_WRAP_T *wrap = (TKL_CSI_BUF_WRAP_T *)frame;

    if (s_csi_lock != NULL) {
        tkl_mutex_lock(s_csi_lock);
    }
    if (s_fb_dev != NULL && wrap->gen == s_stream_gen && wrap->map.baddr != NULL) {
        dev_ioctl(s_fb_dev, FBIOPUT_FBUFFER_INUSED, (int)&wrap->map);
    }
    if (s_csi_lock != NULL) {
        tkl_mutex_unlock(s_csi_lock);
    }

    tkl_system_free(wrap);
}

static void _csi_stop_hardware_locked(void)
{
    s_streaming = false;
    s_stream_gen++;

    if (s_fb_dev != NULL) {
        dev_close(s_fb_dev);
        s_fb_dev = NULL;
    }
    if (s_video_dev != NULL) {
        dev_ioctl(s_video_dev, VIDIOC_OVERLAY, 0);
        dev_close(s_video_dev);
        s_video_dev = NULL;
    }
}

static OPERATE_RET _csi_pull_one(TUYA_MEDIA_BUF_T **out, uint32_t timeout_ms)
{
    if (out == NULL) {
        return OPRT_INVALID_PARM;
    }
    *out = NULL;

    TKL_CSI_BUF_WRAP_T *wrap = (TKL_CSI_BUF_WRAP_T *)tkl_system_malloc(sizeof(TKL_CSI_BUF_WRAP_T));
    if (wrap == NULL) {
        _csi_emit_event(TUYA_CAMERA_EVENT_ERR_ALLOC);
        return OPRT_MALLOC_FAILED;
    }
    memset(wrap, 0, sizeof(*wrap));

    uint32_t waited_ms = 0U;
    bool     got       = false;
    bool     stopped   = false;

    while (true) {
        if (s_csi_lock != NULL) {
            tkl_mutex_lock(s_csi_lock);
        }
        stopped = (!s_streaming || (s_ch1_enabled && s_ch1_cfg.cb == NULL &&
                                    s_ch_cancelled[TUYA_CAMERA_FRAME_CHANNEL_1]));
        if (!stopped && s_fb_dev != NULL) {
            memset(&wrap->map, 0, sizeof(wrap->map));
            dev_ioctl(s_fb_dev, FBIOGET_FBUFFER_INUSED, (int)&wrap->map);
            wrap->gen = s_stream_gen;
            if ((u32)wrap->map.baddr != 0U) {
                got = true;
            }
        }
        if (s_csi_lock != NULL) {
            tkl_mutex_unlock(s_csi_lock);
        }

        if (got || stopped) {
            break;
        }
        if (timeout_ms == 0U || waited_ms >= timeout_ms) {
            break;
        }
        uint32_t step = (timeout_ms - waited_ms > 1U) ? 1U : (timeout_ms - waited_ms);
        tkl_system_sleep(step);
        waited_ms += step;
    }

    if (!got) {
        tkl_system_free(wrap);
        if (stopped) {
            return OPRT_RESOURCE_NOT_READY;
        }
        return OPRT_TIMEOUT;
    }

    uint16_t w = (wrap->map.width > 0U) ? wrap->map.width
                                        : (s_ch1_enabled ? s_ch1_cfg.width : s_ch3_cfg.width);
    uint16_t h = (wrap->map.height > 0U) ? wrap->map.height
                                         : (s_ch1_enabled ? s_ch1_cfg.height : s_ch3_cfg.height);
    uint32_t len = (uint32_t)w * (uint32_t)h * 3U / 2U;

    if (len > 0U && wrap->map.baddr != NULL) {
        uintptr_t raw_addr     = (uintptr_t)wrap->map.baddr;
        uintptr_t aligned_addr = raw_addr & ~(uintptr_t)31U;
        uint32_t  aligned_len  = (uint32_t)(((raw_addr + len + 31U) & ~(uintptr_t)31U) - aligned_addr);
        DcuInvalidRegion((u32 *)aligned_addr, aligned_len);
    }

    wrap->pub.buffer    = (uint8_t *)wrap->map.baddr;
    wrap->pub.length    = len;
    wrap->pub.free_cb   = _csi_media_buf_free;
    wrap->pub.channel   = TUYA_CAMERA_FRAME_CHANNEL_1;
    wrap->pub.format    = TUYA_FRAME_FMT_YUV420;
    wrap->pub.timestamp = (uint64_t)tkl_system_get_millisecond();
    wrap->pub.width     = w;
    wrap->pub.height    = h;
    wrap->pub.priv      = wrap;
    wrap->pub.user_args = s_ch1_cfg.arg;

    *out = &wrap->pub;
    return OPRT_OK;
}

static void _csi_push_task(void *arg)
{
    (void)arg;
    while (s_push_running) {
        bool              want_ch1;
        bool              want_ch3;
        TUYA_MEDIA_BUF_T *buf = NULL;
        OPERATE_RET       rt;

        if (!s_streaming) {
            tkl_system_sleep(20U);
            continue;
        }

        want_ch1 = s_ch1_enabled && s_ch1_cfg.cb != NULL && !s_ch_cancelled[TUYA_CAMERA_FRAME_CHANNEL_1];
        want_ch3 = s_ch3_enabled && !s_ch_cancelled[TUYA_CAMERA_FRAME_CHANNEL_3];
        if (!want_ch1 && !want_ch3) {
            tkl_system_sleep(20U);
            continue;
        }

        rt = _csi_pull_one(&buf, 200U);
        if (rt != OPRT_OK || buf == NULL) {
            continue;
        }

        if (want_ch3) {
            _csi_deliver_jpeg(buf->buffer, buf->width, buf->height);
        }
        if (want_ch1) {
            s_ch1_cfg.cb(buf);
        } else if (buf->free_cb != NULL) {
            buf->free_cb(buf);
        }
    }

    if (s_push_exit_sem != NULL) {
        tkl_semaphore_post(s_push_exit_sem);
    }
}

OPERATE_RET tkl_mipi_csi_init(const TUYA_MIPI_CSI_BASE_CFG_T *cfg)
{
    if (cfg == NULL || cfg->output_num == 0U || cfg->outputs == NULL) {
        return OPRT_INVALID_PARM;
    }

    /* WL83 wires the sensor through the vendor ISP's static board path: the
     * I2C bus, reset, power and MCLK all come from the board's staged vendor
     * headers, so this adaptor drives none of them. The expected board_cfg is
     * TUYA_MIPI_CSI_BOARD_CFG_INIT_DEFAULT (every pin TUYA_GPIO_NUM_MAX). A
     * board that asks the generic driver to own a pin is rejected instead of
     * silently ignoring it. */
    if (cfg->board_cfg.scl < TUYA_GPIO_NUM_MAX || cfg->board_cfg.sda < TUYA_GPIO_NUM_MAX ||
        cfg->board_cfg.reset.pin < TUYA_GPIO_NUM_MAX || cfg->board_cfg.power_ctrl.pin < TUYA_GPIO_NUM_MAX ||
        cfg->board_cfg.clk < TUYA_GPIO_NUM_MAX) {
        return OPRT_NOT_SUPPORTED;
    }

    bool                    has_ch1 = false;
    bool                    has_ch3 = false;
    TUYA_MEDIA_OUTPUT_CFG_T ch1_cfg;
    TUYA_MEDIA_OUTPUT_CFG_T ch3_cfg;
    memset(&ch1_cfg, 0, sizeof(ch1_cfg));
    memset(&ch3_cfg, 0, sizeof(ch3_cfg));

    for (uint8_t i = 0U; i < cfg->output_num; i++) {
        const TUYA_MEDIA_OUTPUT_CFG_T *o = &cfg->outputs[i];
        if (o->channel == TUYA_CAMERA_FRAME_CHANNEL_0) {
            return OPRT_NOT_SUPPORTED;
        }
        if (o->channel == TUYA_CAMERA_FRAME_CHANNEL_1) {
            if (has_ch1) {
                return OPRT_INVALID_PARM;
            }
            if (o->format != TUYA_FRAME_FMT_YUV420) {
                return OPRT_NOT_SUPPORTED;
            }
            if (o->rotate != TUYA_FRAME_ROTATE_0 || o->gop != 0U || o->level != 0) {
                return OPRT_INVALID_PARM;
            }
            ch1_cfg = *o;
            if (ch1_cfg.width == 0U) {
                ch1_cfg.width = cfg->sensor_cfg.width;
            }
            if (ch1_cfg.height == 0U) {
                ch1_cfg.height = cfg->sensor_cfg.height;
            }
            if (ch1_cfg.width == 0U || ch1_cfg.height == 0U) {
                return OPRT_INVALID_PARM;
            }
            has_ch1 = true;
        } else if (o->channel == TUYA_CAMERA_FRAME_CHANNEL_3) {
            if (has_ch3) {
                return OPRT_INVALID_PARM;
            }
            if (o->format != TUYA_FRAME_FMT_JPEG) {
                return OPRT_NOT_SUPPORTED;
            }
            if (o->rotate != TUYA_FRAME_ROTATE_0 || o->gop != 0U || o->level != 0) {
                return OPRT_INVALID_PARM;
            }
            if (o->cb == NULL) {
                return OPRT_INVALID_PARM;
            }
            ch3_cfg = *o;
            if (ch3_cfg.width == 0U) {
                ch3_cfg.width = cfg->sensor_cfg.width;
            }
            if (ch3_cfg.height == 0U) {
                ch3_cfg.height = cfg->sensor_cfg.height;
            }
            if (ch3_cfg.width == 0U || ch3_cfg.height == 0U) {
                return OPRT_INVALID_PARM;
            }
            has_ch3 = true;
        } else {
            return OPRT_NOT_SUPPORTED;
        }
    }

    if (!has_ch1 && !has_ch3) {
        return OPRT_INVALID_PARM;
    }

    _csi_ensure_lock();
    if (s_initialized) {
        tkl_mipi_csi_deinit();
    }

    tkl_mutex_lock(s_csi_lock);
    s_sensor_cfg     = cfg->sensor_cfg;
    s_ch1_cfg        = ch1_cfg;
    s_ch1_enabled    = has_ch1;
    s_ch3_cfg        = ch3_cfg;
    s_ch3_enabled    = has_ch3;
    s_jpeg_in_use    = false;
    s_jpeg_frame_div = 0;
    s_event_cb       = cfg->event_cb;
    s_event_arg      = cfg->event_arg;
    memset(s_ch_cancelled, 0, sizeof(s_ch_cancelled));
    s_initialized = true;
    tkl_mutex_unlock(s_csi_lock);

    _csi_emit_event(TUYA_CAMERA_EVENT_INIT);
    return OPRT_OK;
}

OPERATE_RET tkl_mipi_csi_start(void)
{
    if (!s_initialized || (!s_ch1_enabled && !s_ch3_enabled)) {
        return OPRT_RESOURCE_NOT_READY;
    }

    _csi_ensure_lock();
    tkl_mutex_lock(s_csi_lock);
    if (s_streaming) {
        tkl_mutex_unlock(s_csi_lock);
        return OPRT_OK;
    }

    if (s_ch3_enabled && !s_jpeg_codec_inited) {
        if (jpeg_codec_init() == 0) {
            s_jpeg_codec_inited = true;
        } else {
            printf("[tkl_mipi_csi] jpeg_codec_init failed\n");
        }
    }

    uint16_t out_w = s_ch1_enabled ? s_ch1_cfg.width : s_ch3_cfg.width;
    uint16_t out_h = s_ch1_enabled ? s_ch1_cfg.height : s_ch3_cfg.height;

    struct video_format f;
    memset(&f, 0, sizeof(f));
    f.type         = VIDEO_BUF_TYPE_VIDEO_OVERLAY;
    f.win.width    = out_w;
    f.win.height   = out_h;
    f.pixelformat  = VIDEO_PIX_FMT_YUV420;
    f.private_data = (void *)"fb5";

    void *video_fd = dev_open("video0.2", NULL);
    if (video_fd == NULL) {
        printf("[tkl_mipi_csi] dev_open(video0.2) failed\n");
        tkl_mutex_unlock(s_csi_lock);
        _csi_emit_event(TUYA_CAMERA_EVENT_ERR_SENSOR);
        return OPRT_COM_ERROR;
    }

    if (dev_ioctl(video_fd, VIDIOC_SET_FMT, (u32)&f) != 0) {
        printf("[tkl_mipi_csi] VIDIOC_SET_FMT %ux%u failed\n", s_ch1_cfg.width, s_ch1_cfg.height);
        dev_close(video_fd);
        tkl_mutex_unlock(s_csi_lock);
        _csi_emit_event(TUYA_CAMERA_EVENT_ERR_CSI);
        return OPRT_COM_ERROR;
    }

    if (dev_ioctl(video_fd, VIDIOC_OVERLAY, 1) != 0) {
        printf("[tkl_mipi_csi] VIDIOC_OVERLAY(1) failed\n");
        dev_close(video_fd);
        tkl_mutex_unlock(s_csi_lock);
        _csi_emit_event(TUYA_CAMERA_EVENT_ERR_CSI);
        return OPRT_COM_ERROR;
    }

    /* Match 791 DVP aspect-preserving center crop before scaling to output window */
    {
        struct video_format cur_f;
        memset(&cur_f, 0, sizeof(cur_f));
        cur_f.type = VIDEO_BUF_TYPE_VIDEO_OVERLAY;
        (void)dev_ioctl(video_fd, VIDIOC_GET_FMT, (u32)&cur_f);
        uint32_t src_w = (cur_f.src_width > 0U) ? cur_f.src_width : s_sensor_cfg.width;
        uint32_t src_h = (cur_f.src_height > 0U) ? cur_f.src_height : s_sensor_cfg.height;
        uint32_t dst_w = s_ch1_enabled ? s_ch1_cfg.width : s_ch3_cfg.width;
        uint32_t dst_h = s_ch1_enabled ? s_ch1_cfg.height : s_ch3_cfg.height;
        if (src_w > 0U && src_h > 0U && dst_w > 0U && dst_h > 0U && (src_w * dst_h != dst_w * src_h)) {
            struct video_source_crop crop;
            memset(&crop, 0, sizeof(crop));
            if (src_w * dst_h > dst_w * src_h) {
                crop.height = (int)(src_h & ~1U);
                crop.width  = (int)(((src_h * dst_w) / dst_h) & ~1U);
            } else {
                crop.width  = (int)(src_w & ~1U);
                crop.height = (int)(((src_w * dst_h) / dst_w) & ~1U);
            }
            if (crop.width > 0 && crop.height > 0) {
                crop.x_offset = (int)(((src_w - (uint32_t)crop.width) / 2U) & ~1U);
                crop.y_offset = (int)(((src_h - (uint32_t)crop.height) / 2U) & ~1U);
                int crop_rc   = dev_ioctl(video_fd, VIDIOC_SET_DIS_CROP, (u32)&crop);
                if (crop_rc != 0) {
                    printf("[tkl_mipi_csi] VIDIOC_SET_DIS_CROP (%d,%d %dx%d) failed: %d\n", crop.x_offset,
                           crop.y_offset, crop.width, crop.height, crop_rc);
                }
            }
        }
    }

    u32   fb_parm = (VIDEO_PIX_FMT_YUV420 << 16) | 0;
    void *fb_fd   = dev_open("fb5", (void *)(uintptr_t)fb_parm);
    if (fb_fd == NULL) {
        printf("[tkl_mipi_csi] dev_open(fb5) failed\n");
        dev_ioctl(video_fd, VIDIOC_OVERLAY, 0);
        dev_close(video_fd);
        tkl_mutex_unlock(s_csi_lock);
        _csi_emit_event(TUYA_CAMERA_EVENT_ERR_START);
        return OPRT_COM_ERROR;
    }

    s_video_dev = video_fd;
    s_fb_dev    = fb_fd;
    s_stream_gen++;
    s_streaming = true;
    tkl_mutex_unlock(s_csi_lock);

    if (s_ch3_enabled || (s_ch1_enabled && s_ch1_cfg.cb != NULL)) {
        if (s_push_exit_sem == NULL) {
            (void)tkl_semaphore_create_init(&s_push_exit_sem, 0, 1);
        }
        s_push_running = true;
        if (tkl_thread_create(&s_push_thread, "tkl_csi_push", 4096, TKL_THREAD_PRI_ABOVE_NORMAL, _csi_push_task,
                              NULL) != OPRT_OK) {
            s_push_running = false;
            tkl_mutex_lock(s_csi_lock);
            _csi_stop_hardware_locked();
            tkl_mutex_unlock(s_csi_lock);
            _csi_emit_event(TUYA_CAMERA_EVENT_ERR_START);
            return OPRT_COM_ERROR;
        }
    }

    _csi_emit_event(TUYA_CAMERA_EVENT_START);
    return OPRT_OK;
}

OPERATE_RET tkl_mipi_csi_stop(void)
{
    if (!s_initialized) {
        return OPRT_OK;
    }

    /* Stop streaming flags first under lock so _csi_pull_one exits within 1 ms
     * instead of waiting out the full pull timeout before joining the push task. */
    _csi_ensure_lock();
    tkl_mutex_lock(s_csi_lock);
    s_streaming    = false;
    s_push_running = false;
    s_stream_gen++;
    tkl_mutex_unlock(s_csi_lock);

    if (s_push_thread != NULL) {
        if (s_push_exit_sem != NULL) {
            /* The push task only signals once it has left its loop and the
             * consumer callback it was in, so OPRT_OK below is the evidence
             * no further push callback can start. A timed-out join leaves the
             * handle intact: the caller retries stop() instead of us reporting
             * a quiescence we do not have. */
            OPERATE_RET join_rt = tkl_semaphore_wait(s_push_exit_sem, 2000U);
            if (join_rt != OPRT_OK) {
                return join_rt;
            }
        }
        (void)tkl_thread_release(s_push_thread);
        s_push_thread = NULL;
    }

    tkl_mutex_lock(s_csi_lock);
    if (s_video_dev != NULL || s_fb_dev != NULL) {
        _csi_stop_hardware_locked();
    }
    tkl_mutex_unlock(s_csi_lock);

    _csi_emit_event(TUYA_CAMERA_EVENT_STOP);
    return OPRT_OK;
}

OPERATE_RET tkl_mipi_csi_deinit(void)
{
    if (!s_initialized) {
        return OPRT_OK;
    }

    (void)tkl_mipi_csi_stop();

    tkl_mutex_lock(s_csi_lock);
    s_initialized    = false;
    s_ch1_enabled    = false;
    s_ch3_enabled    = false;
    s_jpeg_in_use    = false;
    s_jpeg_frame_div = 0;
    memset(&s_ch1_cfg, 0, sizeof(s_ch1_cfg));
    memset(&s_ch3_cfg, 0, sizeof(s_ch3_cfg));
    memset(&s_sensor_cfg, 0, sizeof(s_sensor_cfg));
    memset(s_ch_cancelled, 0, sizeof(s_ch_cancelled));
    tkl_mutex_unlock(s_csi_lock);

    _csi_emit_event(TUYA_CAMERA_EVENT_DEINIT);
    return OPRT_OK;
}

OPERATE_RET tkl_mipi_csi_get_frame(TUYA_CAMERA_FRAME_CHANNEL_E channel, TUYA_MEDIA_BUF_T **out, uint32_t timeout_ms)
{
    OPERATE_RET rt;

    if (out == NULL || channel != TUYA_CAMERA_FRAME_CHANNEL_1) {
        return OPRT_INVALID_PARM;
    }
    if (!s_initialized || !s_ch1_enabled || s_ch1_cfg.cb != NULL) {
        return OPRT_INVALID_PARM;
    }
    if (!s_streaming || s_ch_cancelled[channel]) {
        return OPRT_RESOURCE_NOT_READY;
    }

    rt = _csi_pull_one(out, timeout_ms);
    if (rt == OPRT_OK && *out != NULL) {
        _csi_deliver_jpeg((*out)->buffer, (*out)->width, (*out)->height);
    }

    return rt;
}

OPERATE_RET tkl_mipi_csi_resume_channel(TUYA_CAMERA_FRAME_CHANNEL_E channel)
{
    if (channel == TUYA_CAMERA_FRAME_CHANNEL_1) {
        if (!s_initialized || !s_ch1_enabled) {
            return OPRT_RESOURCE_NOT_READY;
        }
    } else if (channel == TUYA_CAMERA_FRAME_CHANNEL_3) {
        if (!s_initialized || !s_ch3_enabled) {
            return OPRT_RESOURCE_NOT_READY;
        }
    } else {
        return OPRT_NOT_SUPPORTED;
    }

    s_ch_cancelled[channel] = false;
    return OPRT_OK;
}

OPERATE_RET tkl_mipi_csi_cancel_channel(TUYA_CAMERA_FRAME_CHANNEL_E channel)
{
    if (channel == TUYA_CAMERA_FRAME_CHANNEL_1) {
        if (!s_initialized || !s_ch1_enabled) {
            return OPRT_RESOURCE_NOT_READY;
        }
    } else if (channel == TUYA_CAMERA_FRAME_CHANNEL_3) {
        if (!s_initialized || !s_ch3_enabled) {
            return OPRT_RESOURCE_NOT_READY;
        }
    } else {
        return OPRT_NOT_SUPPORTED;
    }

    s_ch_cancelled[channel] = true;
    return OPRT_OK;
}

OPERATE_RET tkl_mipi_csi_set_pp(TUYA_CAMERA_FRAME_CHANNEL_E channel, uint16_t width, uint16_t height)
{
    (void)channel;
    (void)width;
    (void)height;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_csi_set_bitrate(uint32_t bitrate)
{
    (void)bitrate;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_csi_set_gop(uint32_t gop)
{
    (void)gop;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_csi_force_idr(void)
{
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_csi_set_osd(TUYA_CAMERA_FRAME_CHANNEL_E channel, const TUYA_OSD_T *osd)
{
    (void)channel;
    (void)osd;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_csi_set_mirror_flip(BOOL_T hmirror, BOOL_T vflip)
{
    (void)hmirror;
    (void)vflip;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_csi_get_mirror_flip(BOOL_T *hmirror, BOOL_T *vflip)
{
    (void)hmirror;
    (void)vflip;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_csi_get_exposure_luminance(uint32_t *luminance)
{
    (void)luminance;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_csi_set_color_to_gray(BOOL_T enable)
{
    (void)enable;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_mipi_csi_set_night_gamma(BOOL_T enable)
{
    (void)enable;
    return OPRT_NOT_SUPPORTED;
}

#else /* !JIELI_SELECTED_CHIP_WL83 */

OPERATE_RET tkl_mipi_csi_init(const TUYA_MIPI_CSI_BASE_CFG_T *cfg)
{
    (void)cfg;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_start(void)
{
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_stop(void)
{
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_deinit(void)
{
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_set_pp(TUYA_CAMERA_FRAME_CHANNEL_E channel, uint16_t width, uint16_t height)
{
    (void)channel;
    (void)width;
    (void)height;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_set_bitrate(uint32_t bitrate)
{
    (void)bitrate;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_set_gop(uint32_t gop)
{
    (void)gop;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_force_idr(void)
{
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_set_osd(TUYA_CAMERA_FRAME_CHANNEL_E channel, const TUYA_OSD_T *osd)
{
    (void)channel;
    (void)osd;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_get_frame(TUYA_CAMERA_FRAME_CHANNEL_E channel, TUYA_MEDIA_BUF_T **out, uint32_t timeout_ms)
{
    (void)channel;
    (void)out;
    (void)timeout_ms;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_resume_channel(TUYA_CAMERA_FRAME_CHANNEL_E channel)
{
    (void)channel;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_cancel_channel(TUYA_CAMERA_FRAME_CHANNEL_E channel)
{
    (void)channel;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_set_mirror_flip(BOOL_T hmirror, BOOL_T vflip)
{
    (void)hmirror;
    (void)vflip;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_get_mirror_flip(BOOL_T *hmirror, BOOL_T *vflip)
{
    (void)hmirror;
    (void)vflip;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_get_exposure_luminance(uint32_t *luminance)
{
    (void)luminance;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_set_color_to_gray(BOOL_T enable)
{
    (void)enable;
    return OPRT_NOT_SUPPORTED;
}
OPERATE_RET tkl_mipi_csi_set_night_gamma(BOOL_T enable)
{
    (void)enable;
    return OPRT_NOT_SUPPORTED;
}

#endif /* JIELI_SELECTED_CHIP_WL83 */
