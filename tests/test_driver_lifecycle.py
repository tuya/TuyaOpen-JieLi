"""Exercise actual TKL state machines with a synchronous fake SDK, without a device."""

import sys
import re
import time
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from wl83_fixture import embedded_ug, normal_ug

ADAPTER = Path(__file__).resolve().parents[1] / "tuyaos/tuyaos_adapter"
DRIVER = ADAPTER / "src/driver"
COMMON = r"""
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
#include <string.h>
typedef unsigned u32;
typedef unsigned char u8;
typedef int OPERATE_RET;
enum { OPRT_OK, OPRT_INVALID_PARM, OPRT_RESOURCE_NOT_READY, OPRT_COM_ERROR, OPRT_NOT_FOUND, OPRT_NOT_SUPPORTED };
#define JIELI_SELECTED_CHIP_WL83 1
"""

IO = r"""
#define pthread_mutex_t int
#define pthread_mutex_init(...) 0
#define pthread_mutex_lock(...) 0
#define pthread_mutex_unlock(...) 0
#define tkl_system_sleep(...) ((void)0)
"""
ADC = IO + r"""
typedef int TUYA_ADC_TYPE_E, TUYA_ADC_NUM_E, ADC_IOCTL_CMD_E;
typedef struct {int mode,type,width,ch_nums; struct {u32 data;} ch_list;} TUYA_ADC_BASE_CFG_T;
enum {TUYA_ADC_NUM_0,TUYA_ADC_NUM_1,TUYA_ADC_SINGLE,TUYA_ADC_CONTINUOUS,TUYA_ADC_SCAN,
      TUYA_ADC_EXTERNAL_SAMPLE_VOL,TUYA_ADC_INNER_SAMPLE_VOL,OPRT_EXCEED_UPPER_LIMIT,
      ADC_PMU_CH_VBAT,ADC_PMU_CH_VBG,ADC_PMU_CH_VTEMP};
#define JIELI_BOARD_LOG_UART_RX_PIN "IO_PORTD_01"
enum {IO_PORTD_00=48, IO_PORTD_01, IO_PORTD_06, IO_PORTD_07, IO_PORTD_08, IO_PORTD_09, IO_PORTD_10,
      IO_PORTE_04, IO_PORTE_05, IO_PORTE_06, IO_PORTE_07, IO_PORTE_08, IO_PORTE_09, IO_PORTC_13};
#define ADC_MAX_CH 8
int added, pad, full, err;
#define adc_add_sample_ch(ch) (added++,full ? ADC_MAX_CH : 0)
#define gpio_set_die(...) (pad++,err)
#define gpio_set_direction(...) 0
#define gpio_set_pull_down(...) 0
#define gpio_set_pull_up(...) 0
#define adc_get_value(ch) 512
#define adc_get_voltage(ch) 1650
#include "tkl_adc.c"
int main(void) {
    int value;
    TUYA_ADC_BASE_CFG_T cfg = {TUYA_ADC_CONTINUOUS,TUYA_ADC_EXTERNAL_SAMPLE_VOL,10,1,{1}};
    cfg.ch_nums=2;
    cfg.ch_list.data=3;
    assert(tkl_adc_init(0,&cfg)==OPRT_NOT_SUPPORTED && !added && !pad);
    cfg.ch_nums=1;
    cfg.ch_list.data=1;
    full = 1;
    assert(tkl_adc_init(0,&cfg) && !pad && !s_port_users[0]);
    full = 0;
    err = -1;
    assert(tkl_adc_init(0,&cfg) && !s_port_mask[0]);
    err = 0;
    assert(!tkl_adc_init(0,&cfg) && !tkl_adc_init(0,&cfg) && added==3);
    assert(!tkl_adc_deinit(0));
    assert(!tkl_adc_read_single_channel(0,0,&value) && value==512);
    assert(!tkl_adc_deinit(0) && tkl_adc_read_single_channel(0,0,&value));
    cfg.ch_list.data = 511; cfg.ch_nums = 9;
    assert(tkl_adc_init(0,&cfg) && added==3);
    cfg.type=TUYA_ADC_INNER_SAMPLE_VOL;
    cfg.ch_nums=2;
    cfg.ch_list.data=3;
    assert(!tkl_adc_init(1,&cfg) && added==3);
}
"""
UART_COMMON = IO + r"""
#define JIELI_PINMUX_INTERNAL_H
#define JIELI_BOARD_UART2_TX_PIN 20
#define JIELI_BOARD_UART1_TX_PIN 4
#define JIELI_BOARD_UART1_RX_PIN 5
#define JIELI_BOARD_LOG_UART_PORT 0
#define JIELI_UART_LOG_BAUDRATE 115200
#define JIELI_BOARD_UART2_RX_PIN 21
#define REGISTER_DEVICE(name) struct {char *label; int *ops; void *data;} name
#define jieli_pinmux_uart_apply(port) 0
#define jieli_pinmux_uart_claim(port,tx,rx) 0
#define jieli_pinmux_uart_release(port) ((void)0)
#define TUYA_UART_CLI_PORT 0
typedef int TUYA_UART_NUM_E, BOOL_T, uart_irq_event_t;
enum {IOCTL_UART_SET_CIRCULAR_BUFF_ADDR,IOCTL_UART_SET_CIRCULAR_BUFF_LENTH,IOCTL_UART_SET_RECV_BLOCK,
      IOCTL_UART_SET_BAUDRATE,IOCTL_UART_SET_IRQ_EVENT_CB,IOCTL_UART_START,IOCTL_UART_GET_RECV_CNT};
typedef void *TKL_THREAD_HANDLE, *TKL_SEM_HANDLE;
typedef void (*TUYA_UART_IRQ_CB)(int);
typedef struct {int baudrate,databits,stopbits,parity,flowctrl;} TUYA_UART_BASE_CFG_T;
struct uart_platform_data {
 int irq,flow_ctl_enable,rts_hw_enable,rts_idle_level,cts_idle_level,rx_thresh,disable_tx_irq,
     disable_rx_irq,disable_ot_irq,tx_pin_hd_level,tx_pin,rx_pin,rts_pin,cts_pin,flags,baudrate,
     max_continue_recv_cnt,idle_sys_clk_cnt,parity,input_channel,output_channel,port,clk_src;
};
enum {TUYA_UART_NUM_1=1,TUYA_UART_NUM_2,TUYA_UART_NUM_3,TUYA_UART_NUM_4,TUYA_UART_NUM_MAX,
      TUYA_UART_DATA_LEN_8BIT,TUYA_UART_STOP_LEN_1BIT,TUYA_UART_FLOWCTRL_NONE,TUYA_UART_FLOWCTRL_RTSCTS,
      TUYA_UART_PARITY_TYPE_NONE,TUYA_UART_PARITY_TYPE_ODD,TUYA_UART_PARITY_TYPE_EVEN,
      UART_PARITY_EVEN,UART_PARITY_ODD,UART_PARITY_DISABLE,IRQ_UART1_IDX,IRQ_UART2_IDX,IRQ_UART3_IDX,IRQ_UART4_IDX,
      GPIO_DRIVE_STRENGTH_8p0mA,UART_IRQ_EVENT_RX,UART_IRQ_EVENT_OT,OPRT_OS_ADAPTER_UART_INIT_FAILED,
      OPRT_OS_ADAPTER_UART_READ_FAILED,OPRT_OS_ADAPTER_UART_SEND_FAILED};
int uart_dev_ops, rejected, close_err, task_err;
#define dev_open(...) (&uart_dev_ops)
#define dev_close(...) close_err
#define dev_ioctl(...) rejected
#define dev_read(...) 0
#define tkl_thread_create(p,...) (task_err ? task_err : (*(p)=&uart_dev_ops,0))
#define tkl_semaphore_create_init(p,...) (*(p)=&uart_dev_ops,0)
#define tkl_semaphore_post(...) 0
#define tkl_semaphore_wait(...) 0
"""
UART_WL82 = UART_COMMON + r"""
#undef JIELI_SELECTED_CHIP_WL83
#define JIELI_SELECTED_CHIP_WL82 1
#define JIELI_BOARD_SERVICE_UART_PORT 0
#define ENABLE_UART 1
#define ENABLE_PWM 1
static volatile int jieli_output2_busy;
enum {UART_SET_CIRCULAR_BUFF_ADDR, UART_SET_CIRCULAR_BUFF_LENTH, UART_SET_RECV_BLOCK,
      UART_SET_BAUDRATE, UART_START, UART_GET_RECV_CNT, PORT_REMAP, OUTPUT_CHANNEL2,
      INPUT_CHANNEL2, PLL_48M};
static int bytes, dma;
static char console[8];
#define dev_write(h,p,n) (dma++, (n))
#define putchar(c) (console[bytes++] = (c))
#include "tkl_uart.c"
int main(void) {
    TUYA_UART_BASE_CFG_T cfg = {115200,TUYA_UART_DATA_LEN_8BIT,TUYA_UART_STOP_LEN_1BIT,
                                TUYA_UART_PARITY_TYPE_NONE,TUYA_UART_FLOWCTRL_NONE};
    char cmd[] = "hello";
    assert(!tkl_uart_init(0,&cfg));
    assert(tkl_uart_write(0,cmd,5)==5 && bytes==5 && !strcmp(console,cmd) && !dma);
    assert(tkl_uart_init(2,&cfg)==OPRT_NOT_SUPPORTED);
    jieli_output2_busy=1;
    assert(tkl_uart_init(1,&cfg)==OPRT_RESOURCE_NOT_READY);
    jieli_output2_busy=0;
    assert(!tkl_uart_init(1,&cfg) && jieli_output2_busy);
    assert(tkl_uart_write(1,cmd,5)==5 && bytes==5 && dma==1);
    assert(!tkl_uart_deinit(1) && !jieli_output2_busy);
    assert(!tkl_uart_deinit(0));
    assert(tkl_uart_write(0,cmd,5)!=5 && bytes==5 && dma==1);
}
"""
UART = UART_COMMON + r"""
#define dev_write(...) 0
#include "tkl_uart.c"
void rx(int id) {}
int main(void) {
    TUYA_UART_BASE_CFG_T cfg = {115200,TUYA_UART_DATA_LEN_8BIT,TUYA_UART_STOP_LEN_1BIT,
                                TUYA_UART_PARITY_TYPE_NONE,TUYA_UART_FLOWCTRL_NONE};
    assert(jieli_wl83_uart_pd(1) == &s_uart1_pd);
    assert(jieli_wl83_uart_pd(2) == &s_uart2_pd);
    assert(jieli_wl83_uart_pd(3) == &s_uart3_pd);
    assert(jieli_wl83_uart_pd(4) == &s_uart4_pd);
    assert(!tkl_uart_init(3,&cfg));
    assert(!tkl_uart_deinit(3));
    assert(!tkl_uart_init(4,&cfg));
    assert(!tkl_uart_deinit(4));
    cfg.baudrate = 9600;
    assert(tkl_uart_init(0,&cfg)==OPRT_NOT_SUPPORTED);
    cfg.baudrate = 115200;
    rejected=-1;
    close_err=-1;
    assert(tkl_uart_init(1,&cfg) && s_uart_handles[1] && s_uart_deinit_pending[1]);
    close_err=0;
    assert(!tkl_uart_deinit(1));
    assert(tkl_uart_init(1,&cfg) && !s_uart_handles[1]);
    rejected=0;
    assert(!tkl_uart_init(1,&cfg));
    task_err=-1;
    tkl_uart_rx_irq_cb_reg(1,rx);
    assert(!s_uart_rx_active[1] && !s_uart_rx_cb[1]);
    task_err=0; rejected=-1;
    tkl_uart_rx_irq_cb_reg(1,rx);
    assert(!s_uart_rx_active[1] && !s_uart_rx_cb[1]);
    rejected=0; s_uart_rx_thread[1]=NULL;
    tkl_uart_rx_irq_cb_reg(1,rx);
    assert(s_uart_rx_active[1] && s_uart_rx_cb[1]==rx);
    tkl_uart_rx_irq_cb_reg(1,NULL);
    assert(!s_uart_rx_cb[1]);
    tkl_uart_rx_irq_cb_reg(1,rx);
    assert(jieli_uart_worker_active(1) && s_uart_rx_thread[1]);
    tkl_uart_rx_irq_cb_reg(1,NULL);
    assert(!jieli_uart_worker_active(1) && !s_uart_rx_thread[1]);
    close_err=-1;
    assert(tkl_uart_deinit(1) && s_uart_handles[1]);
    close_err=0;
    assert(!tkl_uart_deinit(1) && !s_uart_handles[1]);
}
"""

SPI = r"""
#undef JIELI_SELECTED_CHIP_WL83
#define JIELI_SELECTED_CHIP_WL82 1
#define JIELI_BOARD_SPI1_GROUP_B 1
#define JIELI_PINMUX_INTERNAL_H
#define jieli_wl82_spi_claim_default(port) 1
#define jieli_wl82_spi_finish_open(...) ((void)0)
#ifndef JIELI_BOARD_SPI2_RESERVED
#define JIELI_BOARD_SPI2_GROUP_C 1
#endif
typedef int TUYA_SPI_NUM_E, TUYA_SPI_IRQ_CB, TUYA_SPI_STATUS_T;
enum { TUYA_SPI_NUM_0, TUYA_SPI_NUM_1, TUYA_SPI_NUM_2, TUYA_SPI_NUM_MAX };
enum { TUYA_SPI_MODE0, TUYA_SPI_ROLE_MASTER, TUYA_SPI_DATA_BIT8, TUYA_SPI_ORDER_LSB2MSB };
enum { SPI_SCLK_L_UPH_SMPH=1, SPI_SCLK_L_UPL_SMPH=2, SPI_BIDIR_MODE=4, IOCTL_SPI_SET_PORT, SPI_MAX_SIZE=65535 };
#define DEFINE_SPINLOCK(name) static int name
#define spin_lock(lock) assert(!(*(lock))++)
#define spin_unlock(lock) assert(--(*(lock)) == 0)
static int source=53333333;
static int clk_get(const char *name) { assert(!strcmp(name,"spi")); return source; }
enum { OPRT_OS_ADAPTER_SPI_BUS_ERR = 8, OPRT_OS_ADAPTER_SPI_INIT_FAILED };
typedef struct {unsigned mode, role, databits, bitorder, freq_hz;} TUYA_SPI_BASE_CFG_T;
struct spi_platform_data {unsigned clk,mode,port,attr;};
#define SPI0_PLATFORM_DATA_BEGIN(name) static const struct spi_platform_data name = {
#define SPI1_PLATFORM_DATA_BEGIN SPI0_PLATFORM_DATA_BEGIN
#define SPI2_PLATFORM_DATA_BEGIN SPI0_PLATFORM_DATA_BEGIN
#define SPI0_PLATFORM_DATA_END() };
#define SPI1_PLATFORM_DATA_END SPI0_PLATFORM_DATA_END
#define SPI2_PLATFORM_DATA_END SPI0_PLATFORM_DATA_END
struct device {char *name; void *ops,*pd;};
static int spi_dev_ops, opens, ioerr, closeerr, transfers;
#define REGISTER_DEVICE(name) static struct device name
#define dev_open(name, arg) (opens++, (void *)&spi_dev_ops)
#define dev_close(h) closeerr
#define dev_ioctl(...) ioerr
static int check_io(unsigned char *buf, unsigned len, int read);
#define dev_write(h,b,n) check_io(b,n,0)
#define dev_read(h,b,n) check_io(b,n,1)
#include "tkl_spi.c"
static int check_busy, io_result;
static unsigned nbytes;
static unsigned char first;
static int check_io(unsigned char *buf, unsigned len, int read) {
    assert(!s_spi_lock);
    if (check_busy) {
        assert(tkl_spi_deinit(0)==OPRT_RESOURCE_NOT_READY);
        assert(tkl_spi_send(0,buf,len)==OPRT_RESOURCE_NOT_READY);
        assert(jieli_wl82_spi_pinmux_select(0,1)==OPRT_RESOURCE_NOT_READY);
        assert(!tkl_spi_deinit(1));
    }
    if (read) memset(buf,0x80,len);
    else first=buf[0];
    nbytes+=len;
    transfers++;
    return io_result;
}
int main(void) {
    TUYA_SPI_BASE_CFG_T cfg={.role=TUYA_SPI_ROLE_MASTER,.databits=TUYA_SPI_DATA_BIT8,.freq_hz=1000000};
    unsigned char data=42;
#if JIELI_SPI2_UNAVAILABLE
    assert(tkl_spi_init(2,&cfg)==OPRT_NOT_SUPPORTED);
    assert(jieli_wl82_spi_pinmux_select(2,2)==OPRT_NOT_SUPPORTED && !opens);
#else
    assert(!strcmp(spi2_node.name,"spi2"));
    assert(s_spi2_pd.attr == (SPI_SCLK_L_UPL_SMPH | SPI_BIDIR_MODE));
    assert(spi2_node.pd==&s_wl82_pd[2]);
    unsigned rates[]={1000000,5000000,10000000,20000000,40000000,53333333,80000000};
    for (unsigned i=0;i<sizeof(rates)/sizeof(rates[0]);i++) {
        cfg.freq_hz=rates[i];
        assert(!tkl_spi_init(2,&cfg));
        unsigned divisor=source/s_wl82_pd[2].clk;
        assert(s_wl82_pd[2].port=='C' && divisor>=1 && divisor<=256);
        assert(source/divisor<=cfg.freq_hz);
        assert(divisor==1 || source/(divisor-1)>cfg.freq_hz);
        assert(!tkl_spi_deinit(2));
    }
    cfg.freq_hz=1000000;
#endif
    assert(s_spi0_pd.attr==(SPI_SCLK_L_UPL_SMPH | SPI_BIDIR_MODE));
    assert(s_spi1_pd.attr==s_spi0_pd.attr);
    assert(spi0_node.pd==&s_wl82_pd[0] && spi1_node.pd==&s_wl82_pd[1]);
    assert(!tkl_spi_init(0,&cfg) && s_wl82_pd[0].clk==53333333/54);
    assert(!tkl_spi_init(0,&cfg));
    cfg.freq_hz=10000000;
    assert(tkl_spi_init(0,&cfg)==OPRT_RESOURCE_NOT_READY);
    assert(s_wl82_pd[0].clk==53333333/54 && !tkl_spi_deinit(0));
    assert(!tkl_spi_init(0,&cfg) && s_wl82_pd[0].clk==53333333/6);
    unsigned char tx[480]={1},rx[480]={0};
    check_busy=1;
    assert(!tkl_spi_transfer(0,tx,rx,480));
    assert(transfers==2 && nbytes==960 && first==1 && rx[479]==0x80);
    io_result=2;
    assert(tkl_spi_transfer(0,tx,rx,480)==OPRT_OS_ADAPTER_SPI_BUS_ERR && transfers==3);
    io_result=-1;
    assert(tkl_spi_recv(0,rx,480)==OPRT_OS_ADAPTER_SPI_BUS_ERR);
    io_result=0;
    assert(!tkl_spi_deinit(0));
    cfg.freq_hz=1;
    assert(tkl_spi_init(0,&cfg)==OPRT_NOT_SUPPORTED);
    cfg.freq_hz=0;
    assert(tkl_spi_init(0,&cfg)==OPRT_INVALID_PARM);
    cfg.freq_hz=20000000;
    cfg.bitorder=TUYA_SPI_ORDER_LSB2MSB;
    assert(!tkl_spi_init(0,&cfg) && s_wl82_pd[0].clk==53333333/3);
    transfers=nbytes=0;
    memset(tx,1,sizeof(tx));
    assert(!tkl_spi_transfer_with_length(0,tx,65,rx,129));
    assert(transfers==3 && nbytes==194 && first==0x80 && tx[64]==1 && rx[128]==1);
    assert(!tkl_spi_deinit(0));
    check_busy=transfers=0;
    cfg.bitorder=0;
    assert(!jieli_wl82_spi_pinmux_select(1,1));
    assert(!tkl_spi_deinit(1) && s_wl82_spi_pin_group[1]==1);
    ioerr=closeerr=-1;
    assert(tkl_spi_init(1,&cfg)==OPRT_OS_ADAPTER_SPI_INIT_FAILED);
    assert(jieli_spi_port_is_open(1) && tkl_spi_init(1,&cfg));
    assert(tkl_spi_send(1,&data,1) && !transfers && tkl_spi_deinit(1));
    closeerr=ioerr=0;
    assert(!tkl_spi_deinit(1) && !jieli_spi_port_is_open(1));
    assert(!tkl_spi_init(1,&cfg) && !tkl_spi_send(1,&data,1) && transfers==1);
    assert(tkl_spi_transfer_with_length(1,&data,1,&data,0) && transfers==1);
    assert(tkl_spi_transfer_with_length(1,&data,1,&data,SPI_MAX_SIZE+1u) && transfers==1);
    assert(!tkl_spi_deinit(1));
}
"""

OTA = r"""
#define CONFIG_DOUBLE_BANK_ENABLE 1
#define JIELI_BOARD_FLASH_MIB 8
#define JIELI_TUYAOPEN_BASE 0x700000
#define JIELI_KV_KEY_SIZE 4096
#define JIELI_KV_DATA_SIZE 65536
#define JIELI_UF_SIZE 524288
#define JIELI_RCD_SIZE 196608
#define JIELI_USER0_SIZE 65536
typedef void *TKL_SEM_HANDLE;
typedef int TUYA_OTA_TYPE_E, TUYA_OTA_PATH_E, TUYA_OTA_FIRMWARE_INFO_T, BOOL_T;
typedef struct { u8 *data; u32 len, offset; } TUYA_OTA_DATA_T;
enum { TUYA_OTA_FULL, TUYA_OTA_PATH_AIR };
static u32 target, written, commits, first, fail_write, valid = 1;
static int fault, exits, releases, posts, worker_alive, exit_error;
#define os_task_get_handle(name) (assert(!strcmp(name,"dw_update")),worker_alive ? buf : NULL)
#define OS_TASK_NOT_EXIST 14
#define Q_USER 0x400000
#define os_taskq_del(name,type) (assert(!strcmp(name,"dw_update") && (type)==(Q_USER | 0x4a4c)), \
                                 worker_alive == 1 ? 23 : worker_alive ? 0 : OS_TASK_NOT_EXIST)
enum { OPEN=1, PROTECT, INIT, CAPACITY, ALLOW, SEM, VERIFY, BURN, CALLBACK, WAIT, LOST, REPEAT, BURN_LOST };
static u8 buf[0x400000], out[sizeof(buf)];
#define norflash_open(...) (fault==OPEN?-1:0)
#define norflash_ioctl(...) (fault==PROTECT?-1:0)
#define tkl_semaphore_create_init(p,...) (fault==SEM?-1:(*(p) = buf, 0))
#define tkl_semaphore_release(...) (releases++,0)
#define tkl_semaphore_post(sem) (assert(sem),posts++,0)
#define tkl_semaphore_wait(...) (fault==WAIT || fault==LOST || (fault==BURN_LOST && s_ota_finish_state==JL_FINISH_BURNING) ? -1:0)
#define tkl_system_sleep(...)
#define tkl_system_reset() assert(0)
#define dual_bank_passive_update_init(crc, size, chunk, priv) (assert((size) == 0 && (chunk) == 4096), written = 0, fault==INIT?-1:0)
#define dual_bank_passive_update_exit(...) (exits++,exit_error)
#define get_dual_bank_passive_update_max_buf() (fault==CAPACITY?128:4096)
#define dual_bank_update_allow_check(size) (assert((size) == 0), fault==ALLOW?-1:0)
#define dual_bank_update_verify(a,b,cb) (fault==VERIFY?-1:fault==LOST?0:fault==REPEAT?(assert(jieli_ota_burn_cb(0)),cb(1),cb(1),0):cb(valid))
#define dual_bank_update_burn_boot_info(cb) (fault==BURN?-1:(fault==REPEAT || fault==BURN_LOST)?(commits++,0):(commits++, cb(fault==CALLBACK?-1:0)))
u32 get_target_udate_addr(void) { return target; }
int dual_bank_update_write(void *data, unsigned len, void *cb) {
    if (fail_write == 1) return -1;
    if (fail_write == 2) return (int)len-1;
    if (fail_write == 3) return (int)len+1;
    assert(len && len <= 4096 && written+len <= sizeof(out));
    if (!written) first = len;
    else assert(!((target+written)&4095));
    memcpy(out+written, data, len);
    written += len;
    return fail_write == 4 ? (int)len : 0;
}
#include "tkl_ota.c"
int feed(unsigned pos, unsigned n) {
    TUYA_OTA_DATA_T pack = { buf+pos, n, pos };
    return tkl_ota_data_process(&pack, NULL);
}
int main(int argc, char **argv) {
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    unsigned n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    unsigned prefix = OTA_PREFIX_SIZE;
    for (unsigned i=0; i<2; i++) {
        fail_write = i ? 4 : 0;
        target = i ? 0x20020 : 0x38b000;
        assert(!tkl_ota_start_notify(n,0,0));
        assert(!feed(0,7) && !feed(5,39));
        assert(!tkl_ota_start_notify(n,0,0));
        for (unsigned p=44; p<n;) {
            unsigned l = n-p > 5031 ? 5031 : n-p;
            assert(!feed(p,l));
            p += l;
        }
        assert(written == n-prefix && !memcmp(out,buf+prefix,written));
        assert(first == (i ? 4064 : 4096));
        assert(!tkl_ota_end_notify(0) && commits == i+1);
    }
    assert(!tkl_ota_start_notify(n,0,0));
    assert(!feed(0,43) && feed(44,8));
    assert(tkl_ota_end_notify(0));
    assert(!tkl_ota_start_notify(n,0,0));
    buf[prefix ? 8 : 16] ^= 1;
    assert(feed(0,n) && !written);
    buf[prefix ? 8 : 16] ^= 1;
    for (unsigned i=0; i<3; i++) {
        unsigned off=prefix+((unsigned[]){40,72,80})[i];
        buf[off] ^= 1;
        assert(!tkl_ota_start_notify(n,0,0) && feed(0,n) && !written && !s_ota_active);
        buf[off] ^= 1;
    }
    for (fail_write=1; fail_write<=3; fail_write++) {
        assert(!tkl_ota_start_notify(n,0,0) && feed(0,n) && !written && !s_ota_active);
    }
    fail_write = 0;
    valid = 0;
    assert(!tkl_ota_start_notify(n,0,0) && !feed(0,n));
    assert(tkl_ota_end_notify(0) && commits == 2);
    valid=1;
    assert(tkl_ota_start_notify(31+prefix,0,0) && tkl_ota_start_notify(n,1,0));
    for (fault=OPEN;fault<=ALLOW;fault++) {
        int old=exits;
        assert(tkl_ota_start_notify(n,0,0) && !s_ota_active);
        assert(exits==old+(fault==CAPACITY || fault==ALLOW));
    }
    fault=0;
    assert(!tkl_ota_start_notify(n,0,0));
    assert(feed(n-1,2) && feed(1,1) && !written);
    assert(!feed(0,n-1) && tkl_ota_end_notify(0) && !s_ota_active);
    fault=REPEAT;
    unsigned old_commits=commits;
    assert(!tkl_ota_start_notify(n,0,0) && !feed(0,n));
    assert(tkl_ota_end_notify(0) && commits==old_commits+1);
    for (fault=SEM;fault<=LOST;fault++) {
        int old=releases;
        assert(!tkl_ota_start_notify(n,0,0) && !feed(0,n));
        assert(tkl_ota_end_notify(1) && !s_ota_active && !s_ota_finish_sem);
        assert(releases==old+(fault!=SEM));
        if (fault==LOST) continue; /* No callback, including during the next start. */
        unsigned count=commits;
        int prior=posts;
        jieli_ota_verify_cb(1);
        jieli_ota_burn_cb(0);
        assert(commits==count && posts==prior);
    }
    fault=0;
    target=0x20fff;
    assert(!tkl_ota_start_notify(n,0,0) && !feed(0,n) && first==1 && !memcmp(out,buf+prefix,written));
    assert(!tkl_ota_end_notify(0));
    target=0x20020;
    assert(!tkl_ota_start_notify(n,0,0));
    assert(!feed(0,4999) && written);
    assert(!feed(0,1) && written==0);
    for (unsigned i=1;i<n;i++) {
        assert(!feed(i,1));
        if (i==16 || i==5000) assert(!feed(i,1));
    }
    assert(written==n-prefix && !memcmp(out,buf+prefix,written));
    assert(!tkl_ota_end_notify(0));
    f = fopen(argv[2], "rb");
    assert(f);
    n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    assert(!tkl_ota_start_notify(n,0,0) && feed(0,n) && !written);
    return 0;
}
"""

LIFECYCLE = r"""
#define BIT(n) (1u<<(n))
#define ___interrupt
typedef int TUYA_TIMER_MODE_E, TUYA_TIMER_NUM_E;
typedef void (*TUYA_TIMER_ISR_CB)(void *);
typedef struct { TUYA_TIMER_MODE_E mode; TUYA_TIMER_ISR_CB cb; void *args; } TUYA_TIMER_BASE_CFG_T;
typedef struct { u32 CON, CNT, PRD; } JL_TIMER_TypeDef;
JL_TIMER_TypeDef regs[2];
static int timer_cpu, irq_depth;
#define current_cpu_id() timer_cpu
#define local_irq_disable() (++irq_depth)
#define local_irq_enable() (--irq_depth)
#define JL_TIMER4 (&regs[0])
#define JL_TIMER5 (&regs[1])
enum { TUYA_TIMER_NUM_0, TUYA_TIMER_NUM_1, TUYA_TIMER_NUM_2, TUYA_TIMER_NUM_MAX };
enum { TUYA_TIMER_MODE_ONCE, TUYA_TIMER_MODE_PERIOD, IRQ_TIMER4_IDX, IRQ_TIMER5_IDX };
u32 local_timer_us_time(void) { return 0; }
#define clk_get(x) 24000000
#define irq_disable(...)
#define irq_enable(...)
#define request_irq(...)
#define sys_usec_timer_del(...)
#define sys_usec_timer_set(...)
#define sys_usec_timer_add(...) 1
#include "tkl_timer.c"
#define TUYA_PWM_NUM_0 0
#define PWMCH0_H 1
#define JIELI_BOARD_PWM0_H_PIN 8
#define TUYA_PWM_NUM_1 1
#define PWMCH1_H 2
#define JIELI_BOARD_PWM1_H_PIN 9
#define TUYA_PWM_NUM_2 2
#define PWMCH2_H 4
#define JIELI_BOARD_PWM2_H_PIN 10
#define TUYA_PWM_NUM_3 3
#define PWMCH3_H 8
#define JIELI_BOARD_PWM3_H_PIN 11
#define TUYA_PWM_NUM_4 4
#define PWMCH0_L 16
#define JIELI_BOARD_PWM0_L_PIN 12
#define TUYA_PWM_NUM_5 5
#define PWMCH1_L 32
#define JIELI_BOARD_PWM1_L_PIN 13
#define TUYA_PWM_NUM_6 6
#define PWMCH2_L 64
#define JIELI_BOARD_PWM2_L_PIN 14
#define TUYA_PWM_NUM_7 7
#define PWMCH3_L 128
#define JIELI_BOARD_PWM3_L_PIN 15
#define TUYA_PWM_NUM_MAX 8

#define JIELI_PINMUX_INTERNAL_H
#define ENABLE_TIMER 1
#define ENABLE_JIELI_PWM6_PIN
#define ENABLE_JIELI_PWM7_PIN
#define JIELI_BOARD_PWM6_PIN 36
#define JIELI_BOARD_PWM7_PIN 37
#define jieli_pinmux_uart_busy(pin) 0
#define jieli_pinmux_wl83_timer_pwm_pin_get(...)
#define REGISTER_DEVICE(name) struct { char *name; int *ops; void *data; } name
enum { PWM_TIMER2_OPCH=16, PWM_TIMER3_OPCH, PWM_TIMER4_OPCH, PWM_TIMER5_OPCH };
int pwm_dev_ops, failure, refuse_open, runs;
enum { FALSE, TRUE, TIME_PWM_MAX=4, MCPWM_MAX_NUM=4, GPIO_DRIVE_STRENGTH_2p5mA, TIME_PWM_OFFSET };
enum { TUYA_PWM_POSITIVE, TUYA_PWM_NEGATIVE, TUYA_PWM_CNT_UP=0, OPRT_OS_ADAPTER_PWM_INIT_FAILED=10, OPRT_OS_ADAPTER_PWM_MODE_ERR };
enum { IOCTL_PWM_SET_ADD_CHANNEL=1, IOCTL_PWM_SET_REMOV_CHANNEL, IOCTL_PWM_SET_RUN, IOCTL_PWM_SET_STOP,
       IOCTL_PWM_SET_FREQ, IOCTL_PWM_SET_REVDIRC, IOCTL_PWM_SET_FORDIRC, IOCTL_PWM_SET_DUTY };
typedef int TUYA_PWM_NUM_E, TUYA_PWM_POLARITY_E, TUYA_PWM_CAP_IRQ_T, BOOL_T;
typedef struct { u32 frequency, duty, cycle, polarity, count_mode; } TUYA_PWM_BASE_CFG_T;
typedef struct { u32 pwm_ch, freq, deathtime; float duty; u8 point_bit; } pwm_config_t;
struct pwm_platform_data { int timer_pwm_port[4], mcpwm_port[8]; pwm_config_t pwm_config; int hd_level; };
#define dev_open(...) (refuse_open ? NULL : &pwm_dev_ops)
#define dev_close(...) 0
int dev_ioctl(void *handle,int op,u32 data) {
    if (op == IOCTL_PWM_SET_RUN && runs && !--runs) return -1;
    return op == failure ? -1 : 0;
}
#include "tkl_pwm.c"

typedef struct { u32 interval_ms; } TUYA_WDOG_BASE_CFG_T;
enum { WDT_1MS=0, WDT_1S=10, WDT_4S=12, WDT_32S=15 };
int feeds, code_saved, called;
#define wdt_init(c) (code_saved=(c))
#define wdt_reset_enable()
#define wdt_enable()
#define p33_or_1byte(...) feeds++
#include "tkl_watchdog.c"
void expired(void *p) {
    called++;
    timer_cpu=1;
    assert(tkl_timer_deinit(called)==OPRT_RESOURCE_NOT_READY);
    timer_cpu=0;
    assert(!tkl_timer_stop(called) && !irq_depth);
}
int main(void) {
    TUYA_TIMER_BASE_CFG_T cfg = { TUYA_TIMER_MODE_ONCE, expired, NULL };
    for (int i=0; i<2; i++) {
        int id = i+1;
        assert(!tkl_timer_init(id,&cfg));
        assert(jieli_slot_take(i,JL_SLOT_PWM));
        assert(tkl_timer_start(id,50));
        assert(!tkl_timer_stop(id) && jieli_timer_owner[i] == JL_SLOT_PWM);
        jieli_slot_drop(i,JL_SLOT_PWM);
        assert(tkl_timer_start(id,UINT32_MAX) && !jieli_timer_owner[i]);
        assert(!tkl_timer_start(id,50));
        assert(!jieli_slot_take(i,JL_SLOT_PWM));
        regs[i].CON = (regs[i].CON & ~BIT(14)) | BIT(15);
        s_timer_busy[i]=1;
        jieli_hw_timer_isr_common(i,id);
        assert((regs[i].CON & BIT(14)) && called==i);
        s_timer_busy[i]=0;
        s_timer_busy[1-i]=1;
        jieli_hw_timer_isr_common(i,id);
        s_timer_busy[1-i]=0;
        assert(called == id && !jieli_timer_owner[i]);
        assert(!tkl_timer_start(id,100));
        assert(!tkl_timer_stop(id) && !tkl_timer_deinit(id));
        assert(!jieli_timer_owner[i]);
    }
    TUYA_PWM_BASE_CFG_T pwm = {1000, 50, 100, 0, 0};
    refuse_open = 1;
    assert(tkl_pwm_init(6,&pwm) && !jieli_timer_owner[0]);
    refuse_open = 0;
    failure = IOCTL_PWM_SET_STOP;
    assert(tkl_pwm_init(6,&pwm) && !jieli_timer_owner[0]);
    failure = 0;
    assert(!tkl_pwm_init(6,&pwm) && !tkl_pwm_start(6));
    assert(!tkl_timer_init(1,&cfg) && tkl_timer_start(1,50));
    failure = IOCTL_PWM_SET_ADD_CHANNEL;
    assert(tkl_pwm_init(7,&pwm) && !jieli_timer_owner[1]);
    failure = 0;
    assert(!tkl_pwm_init(7,&pwm) && !tkl_pwm_start(7));
    int bad[] = {6,TUYA_PWM_NUM_MAX};
    assert(tkl_pwm_multichannel_stop(bad,2)==OPRT_INVALID_PARM && s_pwm_running[6]);
    int ids[] = {6,7};
    assert(!tkl_pwm_multichannel_stop(ids,2));
    runs = 2;
    assert(tkl_pwm_multichannel_start(ids,2) && !s_pwm_running[6] && !s_pwm_running[7]);
    assert(!tkl_pwm_multichannel_start(ids,2));
    failure = IOCTL_PWM_SET_REMOV_CHANNEL;
    assert(tkl_pwm_deinit(6) && tkl_timer_start(1,50));
    failure = 0;
    assert(!tkl_pwm_deinit(6) && !tkl_timer_start(1,50));
    assert(tkl_pwm_init(6,&pwm) && !tkl_timer_stop(1));
    assert(!tkl_pwm_deinit(7));
    assert(tkl_watchdog_refresh() && !tkl_watchdog_deinit() && !feeds);
    wdt_clear();
    assert(feeds == 1);
    TUYA_WDOG_BASE_CFG_T wd = {1001};
    assert(tkl_watchdog_init(&wd)==2000 && code_saved==11);
    wdt_clear();
    assert(feeds==2 && !tkl_watchdog_refresh() && feeds==3);
    assert(!tkl_watchdog_deinit() && code_saved==WDT_4S && feeds==4);
    assert(!tkl_watchdog_deinit() && feeds==4);
    wdt_clear();
    assert(feeds==5);
}
"""


@unittest.skipUnless(shutil.which("gcc"), "requires host gcc")
class Lifecycle(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()

        def cleanup():
            # Windows can retain the executable mapping after process exit.
            for delay in (0.05, 0.1, 0.2, 0.4, 0.8, 1.6, 3.2):
                try:
                    tmp.cleanup()
                    return
                except PermissionError as exc:
                    if getattr(exc, "winerror", None) not in (5, 32):
                        raise
                    time.sleep(delay)
            tmp.cleanup()

        self.addCleanup(cleanup)
        self.root = Path(tmp.name)
        for header in ("tkl_spi asm/WL82 tkl_pinmux asm/iic asm/spi system/spinlock tkl_adc asm/adc_api system/os/pthread system/tkl_system gpio tkl_uart tkl_thread uart "
                       "tkl_sleep tkl_gpio tkl_mutex tuya_cloud_types system/os/os_api asm/power_interface "
                       "asm/power/power_wakeup asm/power/power_api asm/power/power_manage "
                       "tuya_kconfig tkl_timer tkl_watchdog tuya_error_code tkl_ota tkl_semaphore asm/uart system/generic/printf "
                       "tkl_system asm/sfc_norflash_api device/ioctl_cmds generic/typedef ota_impl "
                       "db_updata_api dual_bank_updata_api os/os_api asm/wdt asm/power/p33/p33_sfr device tkl_pwm asm/pwm asm/gpio asm/clock asm/cpu asm/hwi system/timer").split():
            path = self.root / (header + ".h")
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()

    def check(self, source, *args):
        exe = self.root / f"check{len(list(self.root.glob('*.exe')))}.exe"
        proc = subprocess.run(["gcc", "-std=gnu11", "-I", str(self.root), "-I", str(DRIVER),
                               "-I", str(ADAPTER / "include"),
                               "-x", "c", "-", "-o", str(exe)], text=True, input=COMMON+source, capture_output=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        proc = subprocess.run([str(exe), *args], capture_output=True, timeout=15)
        self.assertEqual(proc.returncode, 0, proc.stderr+proc.stdout[-500:])

    def test_sleep_sources(self):
        for chip in (82, 83):
            with self.subTest(chip=chip):
                self.check(("#undef JIELI_SELECTED_CHIP_WL83\n#define JIELI_SELECTED_CHIP_WL82 1\n"
                            if chip == 82 else "") + r"""
typedef int BOOL_T, TUYA_GPIO_NUM_E, TUYA_GPIO_WAKE_TYPE_E, TUYA_CPU_SLEEP_MODE_E;
typedef void *TKL_MUTEX_HANDLE;
typedef struct { void (*pre_sleep_cb)(void), (*post_wakeup_cb)(void); } TUYA_SLEEP_CB_T;
typedef struct { int gpio_num, level; } TUYA_WAKEUP_SOURCE_GPIO_T;
typedef struct {
    int source;
    struct { TUYA_WAKEUP_SOURCE_GPIO_T gpio_param; struct { int mode; u32 ms; } timer_param; } wakeup_para;
} TUYA_WAKEUP_SOURCE_BASE_CFG_T;
enum { FALSE, TRUE, TUYA_WAKEUP_SOURCE_GPIO, TUYA_WAKEUP_SOURCE_TIMER, TUYA_WAKEUP_SOURCE_RTC,
       TUYA_GPIO_WAKEUP_LOW, TUYA_GPIO_WAKEUP_HIGH, TUYA_GPIO_WAKEUP_RISE, TUYA_GPIO_WAKEUP_FALL,
       TUYA_TIMER_MODE_ONCE, TUYA_CPU_SLEEP, TUYA_CPU_DEEP_SLEEP, TUYA_GPIO_NUM_MAX=128 };
#define MAX_WAKEUP_PORT 2
#define ENABLE_WAKEUP 1
static int locked, calls, before, after;
static u32 duration;
int tkl_mutex_create_init(void **h) { *h=h; return 0; }
int tkl_mutex_lock(void *h) { assert(h && !locked); locked=1; return 0; }
int tkl_mutex_unlock(void *h) { assert(locked); locked=0; return 0; }
void tkl_mutex_release(void *h) { assert(0); }
void power_set_soft_poweroff(u32 ms) { assert(!locked); calls++; duration=ms; }
#define os_time_dly(n) ((void)0)
enum { RISING_EDGE, FALLING_EDGE, AUTO_PUPD, BLUETOOTH_RESUME, POWER_SLEEP_WAKEUP, POWER_OFF_WAKEUP, PORT_FLT_1ms };
#ifdef JIELI_SELECTED_CHIP_WL82
struct port_wakeup { u8 edge, attribute, iomap, low_power; };
struct wakeup_param { struct port_wakeup *port[MAX_WAKEUP_PORT]; };
#define power_wakeup_init(x) ((void)0)
#define power_wakeup_index_enable(i) ((void)0)
#define power_wakeup_index_disable(i) ((void)0)
#define low_power_sys_unsleep_lock() ((void)0)
#define low_power_sys_unsleep_unlock() ((void)0)
static void (*enter_hook)(u8);
static void (*exit_hook)(u32);
#define low_power_get_config() 7
void power_set_callback(u8 mode, void (*enter)(u8), void (*exit_cb)(u32), void (*off)(void)) {
    assert(!enter_hook && mode==7 && !off);
    enter_hook=enter;
    exit_hook=exit_cb;
}
#else
typedef struct { u32 gpio, pullup_down_enable, filter, edge; void *callback; } p33_io_wakeup_config_t;
static int unavailable, used=-1;
int p33_get_io_wakeup_port_used(int pin) { return used==pin ? 0 : -1; }
void p33_io_wakeup_port_init(p33_io_wakeup_config_t *cfg) { if (!unavailable) used=cfg->gpio; }
#define p33_io_wakeup_edge(pin,edge) ((void)0)
#define p33_io_wakeup_enable(pin,on) ((void)0)
#define p33_io_wakeup_port_uninit(pin) (used=-1)
#define low_power_enable() ((void)0)
#define low_power_disable() ((void)0)
#define DEEPSLEEP_TARGET_REGISTER(x) struct { char *name; u8 (*enter)(void), (*exit)(void); } x
#endif
#include "tkl_wakeup.c"
#include "../system/tkl_sleep.c"
static TUYA_WAKEUP_SOURCE_BASE_CFG_T wk;
static void pre(void) {
    assert(!locked);
    if (calls==2) { before++; return; }
    assert(tkl_wakeup_source_clear(&wk)==OPRT_RESOURCE_NOT_READY);
    assert(tkl_cpu_sleep_mode_set(TRUE,TUYA_CPU_DEEP_SLEEP)==OPRT_RESOURCE_NOT_READY);
    before++;
}
static void post(void) { after++; }
int main(void) {
    TUYA_SLEEP_CB_T cb={0};
    assert(tkl_cpu_sleep_callback_register(&cb)==OPRT_INVALID_PARM);
    cb.pre_sleep_cb=pre; cb.post_wakeup_cb=post;
    assert(!tkl_cpu_sleep_callback_register(&cb));
    assert(!tkl_cpu_sleep_callback_register(&cb));
    assert(tkl_cpu_sleep_mode_set(TRUE,TUYA_CPU_DEEP_SLEEP)==OPRT_INVALID_PARM);
    wk.source=TUYA_WAKEUP_SOURCE_TIMER;
    assert(tkl_wakeup_source_set(&wk)==OPRT_NOT_SUPPORTED);
    wk.wakeup_para.timer_param.mode=TUYA_TIMER_MODE_ONCE;
    assert(tkl_wakeup_source_set(&wk)==OPRT_INVALID_PARM);
#ifdef JIELI_SELECTED_CHIP_WL83
    wk.wakeup_para.timer_param.ms=20000001;
    assert(tkl_wakeup_source_set(&wk)==OPRT_INVALID_PARM);
#endif
    wk.wakeup_para.timer_param.ms=2000;
    assert(!tkl_wakeup_source_set(&wk));
    assert(tkl_cpu_sleep_mode_set(TRUE,TUYA_CPU_DEEP_SLEEP)==OPRT_COM_ERROR);
    assert(calls==1 && before==1 && duration==2000);
    assert(!tkl_wakeup_source_clear(&wk));
    wk.source=TUYA_WAKEUP_SOURCE_GPIO;
    wk.wakeup_para.gpio_param=(TUYA_WAKEUP_SOURCE_GPIO_T){3,TUYA_GPIO_WAKEUP_LOW};
#ifdef JIELI_SELECTED_CHIP_WL83
    used=3;
    assert(tkl_wakeup_source_set(&wk)==OPRT_RESOURCE_NOT_READY);
    used=-1; unavailable=1;
    assert(tkl_wakeup_source_set(&wk)==OPRT_COM_ERROR);
    assert(tkl_cpu_sleep_mode_set(TRUE,TUYA_CPU_DEEP_SLEEP)==OPRT_INVALID_PARM);
    unavailable=0;
#endif
    assert(!tkl_wakeup_source_set(&wk));
    assert(!tkl_wakeup_source_set(&wk));
    assert(tkl_cpu_sleep_mode_set(TRUE,TUYA_CPU_DEEP_SLEEP)==OPRT_COM_ERROR);
    assert(calls==2 && before==2 && duration==0);
    assert(!tkl_wakeup_source_clear(&wk));
    assert(tkl_cpu_sleep_mode_set(TRUE,TUYA_CPU_DEEP_SLEEP)==OPRT_INVALID_PARM);
#ifdef JIELI_SELECTED_CHIP_WL82
    enter_hook(1);
    enter_hook(2);
    assert(before==3);
    exit_hook(0);
#else
    jieli_tkl_sleep_target.enter();
    assert(before==3);
    jieli_tkl_sleep_target.exit();
#endif
    assert(after==1 && !locked);
}
""")

    def test_ble_disconnect_callback_length(self):
        code = (DRIVER / "tkl_bluetooth.c").read_text(encoding="utf-8")
        start = code.index("case HCI_EVENT_DISCONNECTION_COMPLETE:")
        case = code[start:code.index("case HCI_EVENT_LE_META:", start)]
        self.check(r"""
enum { HCI_EVENT_DISCONNECTION_COMPLETE = 5, TKL_BLE_GAP_EVT_DISCONNECT,
       TKL_BLE_ROLE_SERVER, TKL_BLE_GATT_INVALID_HANDLE = 65535 };
typedef int ble_cmd_ret_e;
typedef struct {
    int type, conn_handle;
    struct { struct { int role, reason; } disconnect; } gap_event;
} Event;
static int s_connection_role = TKL_BLE_ROLE_SERVER, s_client_conn_handle = 0x150;
static int callbacks, releases, reason_reads, reason;
static void s_gap_callback(Event *e) {
    assert(e->type == TKL_BLE_GAP_EVT_DISCONNECT && e->conn_handle == 0x150);
    assert(e->gap_event.disconnect.role == TKL_BLE_ROLE_SERVER);
    reason = e->gap_event.disconnect.reason;
    callbacks++;
}
#define hci_event_disconnection_complete_get_connection_handle(p) ((p)[3] | ((p)[4] << 8))
#define hci_event_disconnection_complete_get_reason(p) (reason_reads++, (p)[5])
#define ble_user_cmd_prepare(...) (releases++,0)
static void dispatch(uint8_t *packet, unsigned size) {
    Event event = {0};
    switch (packet[0]) {
""" + case + r"""
    }
}
int main(void) {
    uint8_t p[] = {5,4,0,0x50,1,0x13};
    dispatch(p,4);
    p[2] = 1;
    dispatch(p,6);
    p[2] = 0;
    p[1] = 3;
    dispatch(p,5);
    assert(!callbacks && !releases && !reason_reads);
    p[1] = 4;
    dispatch(p,5);
    assert(callbacks == 1 && releases == 1 && reason == 0x1f && !reason_reads);
    assert(s_client_conn_handle == TKL_BLE_GATT_INVALID_HANDLE);
    s_client_conn_handle = 0x150;
    dispatch(p,6);
    assert(callbacks == 2 && releases == 2 && reason == 0x13 && reason_reads == 1);
    return 0;
}
""")

    def test_wl83_ble_advertising_address(self):
        code = (DRIVER / "tkl_bluetooth.c").read_text(encoding="utf-8")

        def function(signature):
            start = code.index(signature)
            return code[start:code.index("\n}", start) + 2]

        self.check(r"""
typedef struct { uint8_t mac[6]; } NW_MAC_S;
typedef struct { uint8_t type, addr[6]; } TKL_BLE_GAP_ADDR_T;
typedef struct { uint8_t Own_Address_Type:2, other:6; } hci_ll_param_t;
enum { TKL_BLE_GAP_ADDR_TYPE_PUBLIC, TKL_BLE_GAP_ADDR_TYPE_RANDOM };
static uint8_t s_ble_random_addr[6], s_ble_own_address_type = 1, addr[6];
static int s_ble_stack_ready, s_ble_adv_enabled = 1, calls, fail;
static struct { int adv_type; } s_ble_adv_params;
static hci_ll_param_t cfg = {0, 13};
#define tkl_wifi_get_mac(wf,out) (memcpy((out)->mac,"\x02\x11\x22\x33\x44\x55",6),0)
#define le_controller_set_random_mac(p) (memcpy(addr,p,6),0)
#define le_controller_set_mac(p) 0
#define jieli_ble_adv_type(...) 1
#define ll_hci_param_config_get() (&cfg)
#define ll_hci_set_random_address(p) memcpy(addr,p,6)
#define ll_hci_adv_set_params(...) do { calls++; assert(cfg.Own_Address_Type == s_ble_own_address_type); \
    assert(cfg.other == 13); if (s_ble_own_address_type) assert(!memcmp(addr,s_ble_random_addr,6)); } while(0)
#define s_ble_adv_data_len 0
#define s_ble_scan_rsp_data_len 0
#define ll_hci_adv_set_data(...)
#define ll_hci_adv_scan_response_set_data(...)
#define ll_hci_adv_enable(on) fail
""" + function("static int jieli_ble_set_local_address(")
            + function("OPERATE_RET tkl_ble_gap_addr_set(")
            + function("static OPERATE_RET jieli_ble_apply_advertising(") + r"""
int main(void) {
    assert(!jieli_ble_set_local_address());
    assert(!memcmp(addr,"\x56\x44\x33\x22\x11\xc2",6));
    assert(!jieli_ble_apply_advertising() && !calls);
    memset(addr,0,6);
    s_ble_stack_ready = 1;
    assert(!jieli_ble_apply_advertising() && calls == 1);
    TKL_BLE_GAP_ADDR_T custom = {1,{1,2,3,4,5,0xcc}};
    assert(!tkl_ble_gap_addr_set(&custom));
    assert(!jieli_ble_apply_advertising() && !memcmp(addr,custom.addr,6));
    custom.type = 0;
    assert(!tkl_ble_gap_addr_set(&custom));
    assert(!jieli_ble_apply_advertising() && !cfg.Own_Address_Type);
    fail = 1;
    assert(jieli_ble_apply_advertising() == OPRT_COM_ERROR);
    return 0;
}
""")

    def test_reset_source_mapping(self):
        code = (DRIVER.parent / "system/tkl_system.c").read_text(encoding="utf-8")
        start = code.index("TUYA_RESET_REASON_E tkl_system_get_reset_reason(")
        fn = code[start:code.index("\n}", start)+2]
        symbols = sorted(set(re.findall(r"\b(?:SYS_RST_|MSYS_|P33_|P11_|TUYA_RESET_REASON_)[A-Z0-9_]+", fn)))
        symbols.remove("TUYA_RESET_REASON_E")
        flags = [s for s in symbols if s.startswith("SYS_RST_")]
        symbols = [s for s in symbols if s not in flags] + [f"{s}=1<<{i}" for i, s in enumerate(flags)]
        common = "typedef int TUYA_RESET_REASON_E;\nenum {" + ",".join(symbols) + "};\n"
        self.check(common + """
#define JIELI_SELECTED_CHIP_WL82 1
static int cause;
#define system_reset_reason_get() cause
""" + fn + """
int main(void) {
    char *label;
    cause=SYS_RST_VDDIO_LOW_PWR | SYS_RST_VDDIO_PWR_ON;
    assert(tkl_system_get_reset_reason(&label)==TUYA_RESET_REASON_BROWNOUT && !strcmp(label,"VDDIO LOW"));
    cause=SYS_RST_WDT | SYS_RST_VDDIO_LOW_PWR;
    assert(tkl_system_get_reset_reason(NULL)==TUYA_RESET_REASON_HW_WDOG);
    cause=SYS_RST_SOFT;
    assert(tkl_system_get_reset_reason(NULL)==TUYA_RESET_REASON_SOFTWARE);
    cause=0;
    assert(tkl_system_get_reset_reason(NULL)==TUYA_RESET_REASON_UNKNOWN);
}
""")
        self.check(common + """
static int cause, crash;
#define is_reset_source(flag) (cause==(flag))
#define is_system_reset(flag) crash
""" + fn + """
int main(void) {
    char *label;
    cause=P33_MCLR_RST;
    assert(tkl_system_get_reset_reason(NULL)==TUYA_RESET_REASON_EXTERNAL);
    cause=P33_SOFT_RST; crash=1;
    assert(tkl_system_get_reset_reason(NULL)==TUYA_RESET_REASON_CRASH);
    cause=P33_VDDIO_LVD_RST;
    assert(tkl_system_get_reset_reason(&label)==TUYA_RESET_REASON_UNKNOWN && !strcmp(label,"VDDIO LVD/POR"));
    cause=P33_VDDIO_POR_RST;
    assert(tkl_system_get_reset_reason(NULL)==TUYA_RESET_REASON_POWERON);
}
""")

    def test_csi_stop_timeout_and_retry(self):
        source = (DRIVER / "tkl_mipi_csi.c").read_text(encoding="utf-8")
        start = source.index("OPERATE_RET tkl_mipi_csi_stop(void)\n{")
        end = source.index("OPERATE_RET tkl_mipi_csi_get_frame(", start)
        self.check(r"""
#include <stdbool.h>
static int s_initialized=1,s_stopping,s_streaming=1,s_push_running=1,s_stream_gen;
static int s_ch1_enabled=1,s_ch3_enabled,s_jpeg_in_use,s_jpeg_frame_div;
static int s_ch1_cfg=123,s_ch3_cfg,s_sensor_cfg,locked,timeout=1,closed,released;
static void *s_push_thread=&released,*s_push_exit_sem=&timeout,*s_video_dev=&closed,*s_fb_dev;
#define _csi_ensure_lock() ((void)0)
#define _csi_emit_event(x) assert(!locked)
#define _csi_reset_cancellations() ((void)0)
#define tkl_mutex_lock(x) assert(!locked++)
#define tkl_mutex_unlock(x) assert(!--locked)
#define tkl_thread_release(x) (++released)
#define _csi_stop_hardware_locked() do { assert(locked); closed++; s_video_dev=NULL; } while(0)
OPERATE_RET tkl_mipi_csi_stop(void);
static int tkl_semaphore_wait(void *sem,unsigned ms) {
    assert(!locked && ms==2000 && s_stopping);
    assert(tkl_mipi_csi_stop()==OPRT_RESOURCE_NOT_READY);
    return timeout ? OPRT_COM_ERROR : OPRT_OK;
}
""" + source[start:end] + r"""
int main(void) {
    assert(tkl_mipi_csi_deinit()==OPRT_COM_ERROR);
    assert(!locked && !s_stopping && s_initialized && s_ch1_cfg==123 && s_push_thread);
    assert(!closed && !released);
    timeout=0;
    assert(!tkl_mipi_csi_deinit() && !s_initialized && !s_ch1_cfg && !s_push_thread);
    assert(!tkl_mipi_csi_deinit() && closed==1 && released==1 && !locked);
}
""")

    def test_i2c_failed_close_retry(self):
        source = (DRIVER / "tkl_i2c.c").read_text(encoding="utf-8")
        start = source.index("static OPERATE_RET jieli_i2c_close_locked(")
        end = source.index("\n}", start) + 2
        self.check(r"""
typedef int TUYA_I2C_NUM_E;
static unsigned char s_i2c_close_pending[2];
static int failed = 1, calls;
static void *s_i2c_handles[2] = {NULL, &calls};
static int dev_close(void *handle) { assert(handle == &calls); ++calls; return failed; }
""" + source[start:end] + r"""
int main(void) {
    assert(jieli_i2c_close_locked(1)==OPRT_COM_ERROR && s_i2c_close_pending[1]);
    assert(s_i2c_handles[1]==&calls && !s_i2c_close_pending[0]);
    failed=0;
    assert(!jieli_i2c_close_locked(1) && !s_i2c_handles[1] && !s_i2c_close_pending[1] && calls==2);
}
""")

    def test_wl82_fixed_board_pins(self):
        for enabled in (False, True):
            self.check(r"""
#undef JIELI_SELECTED_CHIP_WL83
#define JIELI_SELECTED_CHIP_WL82 1
#define ENABLE_MCU8080 1
#define JIELI_BOARD_LCD_TE_PIN 32
#define JIELI_BOARD_LCD_DC_PIN 41
#define JIELI_BOARD_LCD_RST_PIN 16
#define JIELI_BOARD_LOG_UART_TX_PIN "IO_PORTB_03"
#define JIELI_BOARD_LOG_UART_RX_PIN ""
#define JIELI_BOARD_HAS_SERVICE_UART 1
#define JIELI_BOARD_SERVICE_UART_TX_PIN "IO_PORTB_06"
#define JIELI_BOARD_SERVICE_UART_RX_PIN "IO_PORTB_07"
""" + ("#define ENABLE_DISPLAY 1\n" if enabled else "") + r"""
#include "jieli/jieli_gpio_map.h"
int main(void) {
    assert(JIELI_PWM_PIN_RESERVED(19) && JIELI_PWM_PIN_RESERVED(22) && JIELI_PWM_PIN_RESERVED(23));
    assert(!JIELI_PWM_PIN_RESERVED(3));
#ifdef ENABLE_DISPLAY
    assert(JIELI_PWM_PIN_RESERVED(41) && JIELI_PWM_PIN_RESERVED(32) && JIELI_PWM_PIN_RESERVED(16));
#else
    assert(!JIELI_PWM_PIN_RESERVED(41) && !JIELI_PWM_PIN_RESERVED(32) && !JIELI_PWM_PIN_RESERVED(16));
#endif
}
""")

    def test_wl82_frame_capacity(self):
        source = (DRIVER / "tkl_dvp.c").read_text(encoding="utf-8")
        start = source.index("static void camera_deliver_frame(")
        end = source.index("\n}", start) + 2
        self.check(r"""
typedef int TUYA_FRAME_FMT_E;
typedef struct {
    uint8_t *data;
    unsigned data_len, total_frame_len, frame_id, is_frame_complete, is_i_frame, frame_fmt, width, height;
} TUYA_DVP_FRAME_MANAGE_T;
static TUYA_DVP_FRAME_MANAGE_T out;
static unsigned posts, s_frame_id, s_frame_count, s_frame_truncated, s_frame_drops;
static TUYA_DVP_FRAME_MANAGE_T *assign(int fmt, void *ctx) {return fmt ? &out : NULL;}
static int post(TUYA_DVP_FRAME_MANAGE_T *f, void *ctx) {assert(f==&out); return ++posts == 3 ? -1 : 0;}
#define CAM_TAG "test"
struct { struct {
    TUYA_DVP_FRAME_MANAGE_T *(*assign_cb)(int,void *);
    int (*post_cb)(TUYA_DVP_FRAME_MANAGE_T *,void *);
    void *cb_param;
} inter_cfg; } s_cfg={{assign,post,NULL}};
""" + source[start:end] + r"""
int main(void) {
    uint8_t input[]={1,2,3,4}, buffer[4]={0};
    out.data=buffer;
    out.data_len=2;
    camera_deliver_frame(input,4,2,1,1);
    assert(posts==1 && !out.is_frame_complete && !out.data_len && !buffer[0] && s_frame_truncated==1);
    camera_deliver_frame(input,4,2,1,0);
    assert(posts==1 && s_frame_drops==1);
    out.data_len=4;
    camera_deliver_frame(input,4,2,1,1);
    assert(posts==2 && out.is_frame_complete && !memcmp(input,buffer,4) && s_frame_count==1);
    camera_deliver_frame(input,4,2,1,1);
    assert(posts==3 && s_frame_count==1 && s_frame_drops==2);
}
""")

    def test_wl82_decoder_stop_recovery(self):
        source = (DRIVER / "tkl_audio.c").read_text(encoding="utf-8")
        start = source.rindex("int jieli_audio_native_ao_start(")
        end = source.rindex("int jieli_audio_native_ao_uninit(")
        guard = source[source.index("static void ao_unlock("):source.rindex("int jieli_audio_native_ao_init(")]
        self.check(r"""
typedef int OS_MUTEX;
static int s_audio_lock_ready=1, s_ao_lock;
#define os_mutex_pend(m,t) ((*(m))++)
#define os_mutex_post(m) (assert(--*(m)==0),0)
""" + guard + r"""
enum { AUDIO_DEC_START=1, AUDIO_DEC_STOP=3, AUDIO_DEC_GET_STATUS, AUDIO_DEC_SET_VOLUME, AUDIO_REQ_DEC };
union audio_req {struct {int cmd,volume,digital_volume,status;} dec;};
static int token, status, query_rc, closes, opens, starts;
static struct {void *server; int initialized,running,draining,read_pos,write_pos,used,volume,data_sem;} s_play;
#define __lock() ((void)0)
#define __unlock() ((void)0)
#define os_sem_post(x) 0
static int __play_open_decoder(void) {return 0;}
static void server_close(void *server) {assert(s_ao_lock==1 && server==&token); closes++;}
static void *server_open(const char *name, const char *kind) {opens++;return &token;}
static int server_request(void *server, int type, union audio_req *req) {
    assert(server==&token);
    if(req->dec.cmd==AUDIO_DEC_STOP) return -1;
    if(req->dec.cmd==AUDIO_DEC_GET_STATUS) {req->dec.status=status;return query_rc;}
    if(req->dec.cmd==AUDIO_DEC_START) starts++;
    return 0;
}
""" + source[start:end] + r"""
int main(void) {
    s_play.server=&token;
    s_play.running=s_play.initialized=1;
    status=AUDIO_DEC_STOP;
    assert(!jieli_audio_native_ao_stop(&s_play) && !closes);
    assert(!jieli_audio_native_ao_start(&s_play) && !opens && starts==1);
    status=AUDIO_DEC_START;
    assert(!jieli_audio_native_ao_stop(&s_play) && closes==1 && !s_play.server);
    assert(!jieli_audio_native_ao_start(&s_play) && opens==1 && starts==2);
    query_rc=-1;
    assert(!jieli_audio_native_ao_stop(&s_play) && closes==2 && !s_play.server);
    assert(!jieli_audio_native_ao_stop(&s_play) && closes==2 && !s_ao_lock);
}
""")

    def test_wl83_playback_backpressure(self):
        source = (DRIVER / "tkl_audio.c").read_text(encoding="utf-8")
        start = source.index("    for (;;) {", source.index("OPERATE_RET tkl_ao_put_frame("))
        loop = source[start:source.index("\n}", start) + 2]
        self.check(r"""
#define __map_native_result(rc) (rc)
#define JIELI_AO_PUT_RETRY_LIMIT 3
#define OPRT_BUFFER_NOT_ENOUGH -31
#define OPRT_TIMEOUT -32
static int writes, ticks, full;
#define jieli_audio_native_ao_write(...) (++writes <= full ? -31 : 0)
static void os_time_dly(int n) { ticks += n; }
static int put(void) {
    struct { int used_size; } f = {8}, *frame = &f;
    int retries = 0, ret;
""" + loop + r"""
int main(void) {
    full = 2;
    assert(!put() && writes == 3 && ticks == 2);
    writes = ticks = 0;
    full = 10;
    assert(put() == OPRT_TIMEOUT && ticks == 3);
}
""")

    def test_wl83_stop_counts_queued_bytes_once_on_retry(self):
        source = (DRIVER / "tkl_audio.c").read_text(encoding="utf-8")
        start = source.index("int jieli_audio_native_ao_stop(void *stream)\n{")
        end = source.index("\n}", start) + 2
        self.check(r"""
static struct {
    int initialized, running, accepting_writes, draining, writer_inflight, channel_open;
    int used, discarded_bytes, read_pos, write_pos;
    void *dac;
} s_play;
static int err, closes, reports;
#define os_mutex_pend(...) 0
#define os_mutex_post(...) 0
#define WL83_PLAY_WRITER_DRAIN_LIMIT 2
#define os_time_dly(n) (s_play.writer_inflight = 0)
#define audio_dac_channel_close(x) (closes++)
#define audio_dac_stop(x) err
#define __play_report(x) (reports++)
""" + source[start:end] + r"""
int main(void) {
    s_play.initialized = s_play.running = s_play.writer_inflight = s_play.channel_open = 1;
    s_play.dac = &s_play;
    s_play.used = 1234;
    err = -1;
    assert(jieli_audio_native_ao_stop(&s_play) && s_play.running && reports == 0);
    assert(s_play.discarded_bytes == 1234 && !s_play.used && !s_play.writer_inflight);
    err = 0;
    assert(!jieli_audio_native_ao_stop(&s_play) && !s_play.running);
    assert(!jieli_audio_native_ao_stop(&s_play) && closes == 1 && reports == 1);
    assert(s_play.discarded_bytes == 1234);
}
""")

    def test_wl83_capture_burst_and_overflow(self):
        src = (DRIVER / "tkl_audio.c").read_text(encoding="utf-8")
        entry = (DRIVER.parents[2] / "entry/jieli_app_entry.c").read_text(encoding="utf-8")
        priority = int(re.search(r"#define WL83_CAPTURE_TASK_PRIORITY\s+(\d+)", src)[1])
        self.assertGreater(priority, 13)
        self.assertIn(f'"tuya_audio_capture", {priority}, 768', entry)
        defs = src[src.index("#define WL83_CAPTURE_DMA_POINTS"):src.index("#define WL83_CAPTURE_CHANNEL_LIMIT")]
        enqueue = src[src.index("static void __capture_queue_write("):src.index("static void __capture_adc_output(")]
        start = src.index("static void __capture_dispatch_task(")
        dispatch = src[start:src.index("\n}", start) + 2]
        self.check(defs + r"""
#include <stdlib.h>
typedef int16_t s16;
typedef void (*JIELI_AUDIO_NATIVE_CAPTURE_CB)(void *, const uint8_t *, size_t, uint64_t);
static struct {
    unsigned running, used, write_pos, read_pos, dropped_frames, callbacks_inflight;
    JIELI_AUDIO_NATIVE_CAPTURE_CB callback;
    void *cookie;
} s_capture;
static uint8_t s_capture_queue[WL83_CAPTURE_QUEUE_SIZE];
static int s_capture_sem_ready = 1, locked, wakes, received, reports;
#define media_irq_disable() assert(!locked++)
#define media_irq_enable() assert(!--locked)
#define os_sem_post(sem) (assert(!locked), ++wakes)
#define os_sem_pend(sem,ms) wait_once()
static int wait_once(void) {
    if (!wakes) {
        assert(!locked && received == 24 && reports == 1);
        assert(!s_capture.used && !s_capture.dropped_frames && !s_capture.callbacks_inflight);
        exit(0);
    }
    return --wakes;
}
#define tkl_system_get_millisecond() 0
#define printf(fmt,ms,dropped,peak,drain) do { assert(!locked && received == 24 && dropped == 1 && peak == 15360); ++reports; } while (0)
static void consume(void *cookie, const uint8_t *frame, size_t n, uint64_t pts) {
    assert(!locked && n == 640 && frame[0] == received && frame[639] == received);
    ++received;
}
""" + enqueue + dispatch + r"""
int main(void) {
    uint8_t data[640];
    s_capture.running = 1;
    s_capture.callback = consume;
    for (int i = 0; i < 25; ++i) {
        memset(data, i, sizeof(data));
        __capture_queue_write(data, sizeof(data));
    }
    assert(wakes == 1 && s_capture.dropped_frames == 1);
    __capture_dispatch_task(NULL);
    return 1;
}
""")

    def test_wl83_keepalive_idle_units(self):
        src = (DRIVER / "tkl_network.c").read_text(encoding="utf-8")
        start = src.index("OPERATE_RET tkl_net_set_keepalive(")
        self.check(r"""
#include <limits.h>
#define JIELI_SELECTED_CHIP_WL83 1
#define LWIP_TCP_KEEPALIVE 0
#define TCP_KEEPALIVE 2
enum {SOL_SOCKET=1, SO_KEEPALIVE=8, IPPROTO_TCP=6};
typedef int BOOL_T;
static int calls, fail;
static int tkl_net_setsockopt(int fd, int level, int option, const void *value, int n) {
    assert(n == sizeof(int));
    if (level == IPPROTO_TCP) {
        assert(option == TCP_KEEPALIVE && *(const int *)value == 33000);
    } else {
        assert(level == SOL_SOCKET && option == SO_KEEPALIVE);
    }
    calls++;
    return fail;
}
""" + src[start:src.index("\n}", start) + 2] + r"""
int main(void) {
    tkl_net_set_keepalive(1, 1, 33, 8, 3);
    assert(calls == 2);
    tkl_net_set_keepalive(1, 0, 33, 8, 3);
    tkl_net_set_keepalive(1, 1, UINT32_MAX, 8, 3);
    tkl_net_set_keepalive(1, 1, 0, 8, 3);
    fail = -1;
    tkl_net_set_keepalive(1, 1, 33, 8, 3);
    assert(calls == 6);
}
""")

    def test_wl83_capture_wakes_on_complete_frame(self):
        source = (DRIVER / "tkl_audio.c").read_text(encoding="utf-8")
        start = source.index("static void __capture_queue_write(")
        end = source.index("static void __capture_adc_output(", start)
        self.check(r"""
#define WL83_CAPTURE_QUEUE_SIZE 8
#define WL83_CAPTURE_FRAME_SIZE 4
static struct { unsigned running, used, write_pos, dropped_frames; } s_capture;
static uint8_t s_capture_queue[8];
static int s_capture_sem_ready = 1, locked, wakes;
#define media_irq_disable() assert(!locked++)
#define media_irq_enable() assert(!--locked)
#define os_sem_post(sem) (assert(!locked), ++wakes)
""" + source[start:end] + r"""
int main(void) {
    uint8_t data[] = {1,2,3,4,5,6,7,8};
    __capture_queue_write(data, 4);
    assert(!wakes && !s_capture.used);
    s_capture.running = 1;
    __capture_queue_write(data, 2);
    assert(!wakes);
    __capture_queue_write(data + 2, 2);
    assert(wakes == 1);
    __capture_queue_write(data + 4, 4);
    __capture_queue_write(data, 4);
    assert(wakes == 1 && s_capture.dropped_frames == 1);
    assert(s_capture.used == 8 && !memcmp(data, s_capture_queue, 8));
    s_capture.used = 0;
    __capture_queue_write(data, 4);
    assert(wakes == 2 && !locked);
}
""")

    def test_wl82_audio_drain_and_backpressure(self):
        source = (DRIVER / "tkl_audio.c").read_text(encoding="utf-8")
        start = source.rindex("int jieli_audio_native_ao_write(")
        end = source.index("\n#endif", source.rindex("int jieli_audio_native_ao_flush("))
        self.check(r"""
#define JIELI_SELECTED_CHIP_WL82 1
#define ENABLE_TAL_AUDIO 1
#define JIELI_AUDIO_PLAY_QUEUE_SIZE 8
#define JIELI_AUDIO_PLAY_FLUSH_LIMIT 3
#define JIELI_AO_TAIL_SETTLE_TICKS 15
#define OPRT_TIMEOUT -91
static struct {unsigned used, write_pos, running, draining, data_sem; unsigned char queue[8];} s_play;
static int locked, aec, consume, tail;
#define __lock() assert(!locked++)
#define __unlock() assert(!--locked)
#define os_sem_post(x) 0
#define tuya_audio_aec_ref_write(p,n) (aec+=(n))
static void os_time_dly(int ticks) {
    assert(!locked);
    if(ticks==15) tail++;
    if(consume) s_play.used=0;
}
""" + source[start:end] + r"""
int main(void) {
    unsigned char bytes[8]={0};
    s_play.running=1;
    assert(!jieli_audio_native_ao_write(&s_play,bytes,8));
    assert(jieli_audio_native_ao_write(&s_play,bytes,2)==-31 && aec==4);
    assert(jieli_audio_native_ao_flush(&s_play)==OPRT_TIMEOUT);
    assert(s_play.used==8 && s_play.draining && !tail);
    assert(jieli_audio_native_ao_write(&s_play,bytes,2)==-4 && aec==4);
    consume=1;
    assert(!jieli_audio_native_ao_flush(&s_play) && tail==1 && !s_play.used && !locked);
}
""")

    def test_board_pa_boot_sequence(self):
        platform = Path(__file__).resolve().parents[1]
        boards = platform.parents[1] / "boards/JIELI"
        if not (boards / "AC79_DevKitBoard/audio_config.h").exists():
            self.skipTest("requires TuyaOpen board headers")
        header = (platform / "tuyaos/entry/jieli_board_init.h").read_text(encoding="utf-8")
        # Compile the startup functions with real board settings and instrumented GPIO.
        startup = header[header.index("static inline void jieli_finish_pa_init"):]
        for board, chip, events in (("AC79_DevKitBoard", "WL82", "MDIM"),
                                    ("AC792N_Develop_Board", "WL83", "MIDSR")):
            with self.subTest(board=board):
                audio = (boards / board / "audio_config.h").read_text(encoding="utf-8")
                self.check(f"""
#undef JIELI_SELECTED_CHIP_WL83
#define JIELI_SELECTED_CHIP_{chip} 1
#define ENABLE_AUDIO 1
#define IO_PORTB_02 18
#define IO_PORTE_15 79
{audio}
static char events[16];
static int count;
static void gpio_direction_output(int pin, int level) {{
    assert(pin == JIELI_AUDIO_PA_MUTE_PORT);
    events[count++] = level ? 'R' : 'M';
}}
static void msleep(int delay) {{ assert(delay == 300); events[count++] = 'S'; }}
#define devices_init() (events[count++] = 'I')
#define dac_early_init(...) (events[count++] = 'D')
#ifndef JIELI_BOARD_INIT_H
#ifdef ENABLE_AUDIO
{startup}
int main(void) {{
    jieli_devices_init();
    jieli_board_startup();
    assert(!strcmp(events, "{events}"));
    return 0;
}}
""")

    def test_spi2_ownership_and_close_retry(self):
        self.check(SPI)
        self.check("#define JIELI_BOARD_SPI2_RESERVED 1\n"+SPI)

    def test_adc(self):
        self.check(ADC)

    def test_uart(self):
        self.check(UART)

    def test_wl83_independent_uart1_cli(self):
        self.check(UART_COMMON + r"""
#undef TUYA_UART_CLI_PORT
#define TUYA_UART_CLI_PORT 1
#undef jieli_pinmux_uart_claim
#define jieli_pinmux_uart_claim(...) OPRT_INVALID_PARM
#define dev_write(...) 0
#include "tkl_uart.c"
int main(void) {
    TUYA_UART_BASE_CFG_T cfg = {115200,TUYA_UART_DATA_LEN_8BIT,TUYA_UART_STOP_LEN_1BIT,
                                TUYA_UART_PARITY_TYPE_NONE,TUYA_UART_FLOWCTRL_NONE};
    assert(!tkl_uart_init(1,&cfg));
    assert(!tkl_uart_deinit(1));
}
""")

    def test_wl83_independent_uart3_cli(self):
        self.check(UART_COMMON + r"""
#undef TUYA_UART_CLI_PORT
#define TUYA_UART_CLI_PORT 3
#define JIELI_BOARD_CLI_TX_PIN 18
#define JIELI_BOARD_CLI_RX_PIN 19
#undef jieli_pinmux_uart_claim
#define jieli_pinmux_uart_claim(...) OPRT_INVALID_PARM
#define dev_write(...) 0
#include "tkl_uart.c"
int main(void) {
    TUYA_UART_BASE_CFG_T cfg = {115200,TUYA_UART_DATA_LEN_8BIT,TUYA_UART_STOP_LEN_1BIT,
                                TUYA_UART_PARITY_TYPE_NONE,TUYA_UART_FLOWCTRL_NONE};
    assert(!tkl_uart_init(3,&cfg));
    assert(s_uart3_pd.tx_pin == 18 && s_uart3_pd.rx_pin == 19);
    assert(jieli_console_pin(18) && jieli_console_pin(19));
    assert(!tkl_uart_deinit(3));
}
""")

    def test_wl83_j26_shared_console(self):
        self.check(UART_COMMON + r"""
#undef TUYA_UART_CLI_PORT
#define TUYA_UART_CLI_PORT 2
#undef JIELI_BOARD_LOG_UART_PORT
#define JIELI_BOARD_LOG_UART_PORT 2
#undef JIELI_BOARD_UART2_TX_PIN
#undef JIELI_BOARD_UART2_RX_PIN
#define TUYA_UART_NUM_0 0
#define IRQ_UART0_IDX 0
#undef dev_open
#define dev_open(name, ...) (!strcmp((name), "uart2") ? &uart_dev_ops : NULL)
#define dev_write(h,p,n) (n)
#include "tkl_uart.c"
int main(void) {
    TUYA_UART_BASE_CFG_T cfg = {115200,TUYA_UART_DATA_LEN_8BIT,TUYA_UART_STOP_LEN_1BIT,
                                TUYA_UART_PARITY_TYPE_NONE,TUYA_UART_FLOWCTRL_NONE};
    assert(!jieli_wl83_uart_pd(TUYA_UART_NUM_2));
    assert(!tkl_uart_init(TUYA_UART_NUM_2,&cfg));
    assert(tkl_uart_write(TUYA_UART_NUM_2,"hello",5) == 5);
    cfg.baudrate = 9600;
    assert(tkl_uart_init(TUYA_UART_NUM_2,&cfg) == OPRT_NOT_SUPPORTED);
    assert(!tkl_uart_deinit(TUYA_UART_NUM_2));
}
""")

    def test_wl82_uart_device_numbers(self):
        self.check(UART_WL82.split('#include "tkl_uart.c"')[0] + r"""
#define PORTH_2_3 1
#define IO_PORTH_02 114
#define IO_PORTH_03 115
#define ENABLE_JIELI_UART2 1
#undef JIELI_BOARD_UART2_TX_PIN
#undef JIELI_BOARD_UART2_RX_PIN
#define JIELI_BOARD_UART2_TX_PIN IO_PORTH_02
#define JIELI_BOARD_UART2_RX_PIN IO_PORTH_03
static const char *expected;
#undef dev_open
#define dev_open(name, ...) (!strcmp(name, expected) ? &uart_dev_ops : NULL)
#include "tkl_uart.c"
int main(void) {
    TUYA_UART_BASE_CFG_T cfg = {115200,TUYA_UART_DATA_LEN_8BIT,TUYA_UART_STOP_LEN_1BIT,
                                TUYA_UART_PARITY_TYPE_NONE,TUYA_UART_FLOWCTRL_NONE};
    const char *names[] = {"uart0", "uart1", "uart2"};
    for (int i = 0; i < 3; i++) {
        expected = names[i];
        assert(!tkl_uart_init(i, &cfg));
        assert(!tkl_uart_deinit(i));
    }
    assert(tkl_uart_init(3, &cfg) == OPRT_INVALID_PARM);
}
""")

    def test_wl82_shared_uart_tx(self):
        self.check(UART_WL82)

    def test_wl82_shared_uart1_and_application_uart0(self):
        self.check(UART_WL82.split('#include "tkl_uart.c"')[0] + r"""
#undef JIELI_BOARD_SERVICE_UART_PORT
#undef JIELI_BOARD_UART1_TX_PIN
#undef JIELI_BOARD_UART1_RX_PIN
#undef JIELI_BOARD_LOG_UART_PORT
#define JIELI_BOARD_LOG_UART_PORT 1
#define IRQ_UART0_IDX 0
#define TUYA_UART_NUM_0 0
#define PORT_MIN_NUM 0x10000
static int group = -1;
#define jieli_wl82_uart0_release() ((void)0)
static int jieli_wl82_uart0_claim(int *tx, int *rx) { *tx=5; *rx=6; return group; }
#include "tkl_uart.c"
int main(void) {
    TUYA_UART_BASE_CFG_T cfg = {115200,TUYA_UART_DATA_LEN_8BIT,TUYA_UART_STOP_LEN_1BIT,
                                TUYA_UART_PARITY_TYPE_NONE,TUYA_UART_FLOWCTRL_NONE};
    assert(!tkl_uart_init(1,&cfg));
    assert(tkl_uart_write(1,"hello",5)==5 && bytes==5 && !dma);
    assert(tkl_uart_init(0,&cfg)==OPRT_INVALID_PARM);
    group=0;
    assert(!tkl_uart_init(0,&cfg));
    assert(s_uart0_pd.port==PORT_MIN_NUM && s_uart0_pd.tx_pin==5 && s_uart0_pd.rx_pin==6);
    assert(tkl_uart_write(0,"hello",5)==5 && bytes==5 && dma==1);
    assert(!tkl_uart_deinit(0) && !tkl_uart_deinit(1));
    cfg.baudrate=9600;
    assert(tkl_uart_init(1,&cfg)==OPRT_NOT_SUPPORTED);
}
""")

    def test_wl82_console_without_auxiliary_pins(self):
        self.check(UART_WL82.split('#include "tkl_uart.c"')[0] + r"""
#undef JIELI_BOARD_SERVICE_UART_PORT
#undef JIELI_BOARD_UART1_TX_PIN
#undef JIELI_BOARD_UART1_RX_PIN
#include "tkl_uart.c"
int main(void) {
    TUYA_UART_BASE_CFG_T cfg = {115200,TUYA_UART_DATA_LEN_8BIT,TUYA_UART_STOP_LEN_1BIT,
                                TUYA_UART_PARITY_TYPE_NONE,TUYA_UART_FLOWCTRL_NONE};
    assert(tkl_uart_init(1,&cfg)==OPRT_NOT_SUPPORTED);
    assert(!tkl_uart_init(0,&cfg));
    assert(tkl_uart_write(0,"hello",5)==5 && bytes==5 && !dma);
    assert(tkl_uart_init(2,&cfg)==OPRT_NOT_SUPPORTED);
    assert(!tkl_uart_deinit(0));
}
""")

    def test_timer_watchdog(self):
        self.check(LIFECYCLE)

    def test_concurrent_timer_pwm(self):
        # CDLL releases the GIL around each C call. Isolate the DLL in a child
        # so Windows can release the file before TemporaryDirectory cleanup.
        source = COMMON + LIFECYCLE + r"""
int race(int side) {
    TUYA_PWM_BASE_CFG_T pwm = {1000, 50, 100, 0, 0};
    return side ? tkl_pwm_init(6,&pwm) : tkl_timer_start(1,50);
}
void reset_pair(void) {
    TUYA_TIMER_BASE_CFG_T cfg = { TUYA_TIMER_MODE_ONCE, expired, NULL };
    tkl_pwm_deinit(6);
    tkl_timer_init(1,&cfg);
}
"""
        dll = self.root / "drivers.dll"
        subprocess.run(["gcc", "-std=gnu11", "-shared", "-fPIC", "-I", str(self.root),
                        "-I", str(DRIVER), "-I", str(ADAPTER / "include"),
                        "-x", "c", "-", "-o", str(dll)], text=True,
                       input=source, check=True, capture_output=True)
        subprocess.run([sys.executable, "-c", """
import ctypes, sys, threading
from concurrent.futures import ThreadPoolExecutor
drivers = ctypes.CDLL(sys.argv[1])
start = threading.Barrier(2)
def race(side):
    start.wait()
    return drivers.race(side)
with ThreadPoolExecutor(2) as pool:
    for _ in range(100):
        drivers.reset_pair()
        assert list(pool.map(race, (0, 1))).count(0) == 1
""", str(dll)], check=True, timeout=30)

    def test_batch_pinmux_preflight(self):
        # Use the platform's actual UART signal IDs, including the gaps for RTS/CTS.
        header = DRIVER.parents[1] / "include/utilities/include/tuya_cloud_types.h"
        signals = "\n".join(re.findall(r"^#define\s+TUYA_UART\d+_(?:TX|RX)\s+0x\w+", header.read_text(), re.M))
        self.assertEqual(len(signals.splitlines()), 10)
        names = set(re.findall(r"\b(?:GPIO_FUNC_|TUYA_)[A-Z0-9_]+", (DRIVER / "tkl_pinmux.c").read_text()))
        values = sorted(n for n in names if not n.endswith(("_T", "_E")) and not n.startswith("TUYA_UART"))
        self.check("enum {" + ",".join(values) + "};\n" + signals + r"""
enum {TUYA_UART_NUM_0, TUYA_UART_NUM_1, TUYA_UART_NUM_2, TUYA_UART_NUM_3, TUYA_UART_NUM_4, TUYA_UART_NUM_MAX};
enum {IO_PORTB_02 = 18, IO_PORTB_03 = 19, IO_PORTB_06 = 22, IO_PORTB_07 = 23};
#define JIELI_BOARD_LOG_UART_PORT 2
#define JIELI_BOARD_LOG_UART_TX_PIN "IO_PORTB_04"
#define JIELI_BOARD_LOG_UART_RX_PIN "IO_PORTB_05"
#define JIELI_BOARD_UART1_TX_PIN 4
#define JIELI_BOARD_UART1_RX_PIN 5
#define JIELI_BOARD_UART2_TX_PIN 12
#define JIELI_BOARD_UART2_RX_PIN 13
#define JIELI_PINMUX_INTERNAL_H
#define IO_MAX_NUM 128
#define DEFINE_SPINLOCK(name) static int name
#define spin_lock(lock) assert(!(*(lock))++)
#define spin_unlock(lock) assert(--(*(lock)) == 0)
typedef int gpio_function_t, TUYA_PIN_NAME_E, TUYA_PIN_FUNC_E, TUYA_SPI_NUM_E;
typedef int TUYA_PWM_NUM_E, TUYA_UART_NUM_E, TUYA_I2C_NUM_E, TUYA_PIN_TYPE_E;
typedef struct { int pin, pin_func; } TUYA_MUL_PIN_CFG_T;
static int writes, applied[128];
int jieli_pin_exists(uint32_t pin) { return pin < 128; }
int gpio_enable_function(unsigned pin, int fn, int on) { applied[pin]=fn; writes++; return 0; }
int gpio_disable_function(unsigned pin, int fn, int on) { writes++; return 0; }
#include "tkl_pinmux.c"
int main(void) {
    int a, b;
    assert(!jieli_pinmux_uart_claim(2,&a,&b) && a==12 && b==13);
    assert(tkl_io_pinmux_config(12,TUYA_UART3_TX)==OPRT_INVALID_PARM);
    jieli_pinmux_uart_release(2);
    assert(!jieli_pinmux_uart_busy(12) && !jieli_pinmux_uart_busy(13));
    assert(jieli_pinmux_uart_claim(0,&a,&b)==OPRT_INVALID_PARM);
    assert(!tkl_io_pinmux_config(6,TUYA_UART0_TX));
    assert(jieli_pinmux_uart_claim(0,&a,&b)==OPRT_INVALID_PARM);
    assert(!tkl_io_pinmux_config(7,TUYA_UART0_RX));
    assert(!jieli_pinmux_uart_claim(0,&a,&b) && a==6 && b==7);
    assert(tkl_io_pinmux_config(6,TUYA_GPIO)==OPRT_INVALID_PARM);
    jieli_pinmux_uart_release(0);
    assert(!tkl_io_pinmux_config(6,TUYA_GPIO));
    assert(!tkl_io_pinmux_config(7,TUYA_GPIO));
    assert(!jieli_pinmux_uart_claim(1,&a,&b) && a==4 && b==5);
    assert(tkl_io_pinmux_config(4,TUYA_UART3_TX)==OPRT_INVALID_PARM);
    jieli_pinmux_uart_release(1);
    assert(!tkl_io_pinmux_config(4,TUYA_UART3_TX));
    assert(!jieli_pinmux_uart_claim(3,&a,&b));
    assert(jieli_pinmux_uart_claim(1,&a,&b)==OPRT_INVALID_PARM);
    jieli_pinmux_uart_release(3);
    assert(!tkl_io_pinmux_config(4,TUYA_GPIO));
    writes=0;
    TUYA_MUL_PIN_CFG_T bad[] = {{1,TUYA_UART1_TX},{2,TUYA_SPI0_CLK},{2,TUYA_UART1_RX}};
    assert(tkl_multi_io_pinmux_config(bad,3) == OPRT_INVALID_PARM);
    assert(!writes && !s_pinmux_lock);
    TUYA_MUL_PIN_CFG_T good[] = {{1,TUYA_UART1_RX},{2,TUYA_UART1_TX}};
    assert(!tkl_multi_io_pinmux_config(good,2) && writes == 2);
    TUYA_MUL_PIN_CFG_T release[] = {{1,TUYA_GPIO},{200,TUYA_GPIO}};
    assert(tkl_multi_io_pinmux_config(release,2) == OPRT_INVALID_PARM);
    assert(writes == 2 && tkl_io_pinmux_config(1,TUYA_SPI0_CLK) == OPRT_INVALID_PARM);
    assert(!tkl_io_pinmux_config(1,TUYA_GPIO) && writes == 3);
    assert(!tkl_io_pinmux_config(1,TUYA_SPI0_CLK));
    assert(tkl_io_pinmux_config(6,TUYA_UART2_TX) == OPRT_NOT_SUPPORTED);
    assert(tkl_io_pinmux_config(7,TUYA_UART2_RX) == OPRT_NOT_SUPPORTED);
    int tx, rx;
    assert(!jieli_pinmux_uart_claim(3,&tx,&rx) && tx==18 && rx==19);
    assert(!jieli_pinmux_uart_claim(4,&tx,&rx) && tx==22 && rx==23);
    assert(tkl_io_pinmux_config(20,TUYA_UART0_TX)==OPRT_INVALID_PARM);
    assert(tkl_io_pinmux_config(21,TUYA_SPI0_CLK)==OPRT_INVALID_PARM);
    assert(tkl_io_pinmux_config(22,TUYA_SPI1_MISO)==OPRT_INVALID_PARM);
    assert(tkl_io_pinmux_config(8,TUYA_UART4_TX)==OPRT_INVALID_PARM);
    assert(jieli_pinmux_uart_busy(22) && jieli_pinmux_uart_busy(23));
    jieli_pinmux_uart_release(4);
    assert(!jieli_pinmux_uart_busy(22) && !jieli_pinmux_uart_busy(23));
    assert(!tkl_io_pinmux_config(22,TUYA_SPI1_MISO));
    assert(jieli_pinmux_uart_claim(4,&tx,&rx)==OPRT_INVALID_PARM);
    assert(!tkl_io_pinmux_config(8,TUYA_UART4_TX));
    assert(!jieli_pinmux_uart_claim(4,&tx,&rx) && tx==8 && rx==23);
    jieli_pinmux_uart_release(4);
    assert(!tkl_io_pinmux_config(9,TUYA_UART4_RX));
    memset(applied,0,sizeof(applied));
    assert(!jieli_pinmux_uart_apply(TUYA_UART_NUM_4));
    assert(applied[8] == GPIO_FUNC_UART4_TX && applied[9] == GPIO_FUNC_UART4_RX);
    assert(!applied[2]);
    assert(!jieli_pinmux_uart_apply(TUYA_UART_NUM_1));
    assert(applied[2] == GPIO_FUNC_UART1_TX);
    assert(!jieli_pinmux_uart_claim(4,&tx,&rx) && tx==8 && rx==9);
    jieli_pinmux_uart_release(4);
    assert(!tkl_io_pinmux_config(22,TUYA_GPIO));
    assert(!tkl_io_pinmux_config(8,TUYA_GPIO));
    assert(!tkl_io_pinmux_config(9,TUYA_GPIO));
    assert(!jieli_pinmux_uart_claim(4,&tx,&rx) && tx==22 && rx==23);
    return 0;
}
""")

    def test_wl82_conflicting_uart_pair(self):
        names = set(re.findall(r"\b(?:IO_PORT|TUYA_)[A-Z0-9_]+", (DRIVER / "tkl_pinmux.c").read_text()))
        values = sorted(n for n in names if not n.endswith(("_T", "_E")) and n != "TUYA_IO_PIN_MAX")
        self.check("enum {" + ",".join(values) + "};\n" + r"""
#undef JIELI_SELECTED_CHIP_WL83
#define JIELI_SELECTED_CHIP_WL82 1
#define JIELI_PINMUX_INTERNAL_H
#define IO_PORTA_07 7
#define IO_PORTA_08 8
#define IO_PORTC_01 33
#define IO_PORTC_02 34
#define IO_PORT_USB_DPA 128
#define IO_PORT_USB_DMA 129
#define IO_PORTH_00 112
#define IO_PORTH_01 113
#define JIELI_BOARD_IIC1_SCL_PIN 112
#define JIELI_BOARD_IIC1_SDA_PIN 113
#define TUYA_IO_PIN_MAX 256
#define JIELI_BOARD_SPI2_RESERVED 1
#define JIELI_BOARD_LOG_UART_TX_PIN "IO_PORTB_06"
#define JIELI_BOARD_LOG_UART_RX_PIN ""
#define ENABLE_I2C 1
#define DEFINE_SPINLOCK(name) static int name
#define spin_lock(lock) assert(!(*(lock))++)
#define spin_unlock(lock) assert(--(*(lock)) == 0)
#define BIT(n) (1u << (n))
#define JL_IOMAP (&iomap)
#define usb_iomode(...) ((void)0)
#define gpio_direction_output(...) 0
#define gpio_set_pull_up(...) 0
#define gpio_set_pull_down(...) 0
#define gpio_set_hd(...) 0
#define gpio_set_die(...) 0
struct { unsigned CON1; } iomap;
typedef int TUYA_PIN_NAME_E, TUYA_PIN_FUNC_E, TUYA_SPI_NUM_E;
typedef int TUYA_PWM_NUM_E, TUYA_UART_NUM_E, TUYA_I2C_NUM_E, TUYA_PIN_TYPE_E;
typedef struct { int pin, pin_func; } TUYA_MUL_PIN_CFG_T;
static int writes;
int jieli_pin_exists(uint32_t pin) { return pin < 256; }
int gpio_set_uart0(unsigned channel) { writes++; return 0; }
#include "tkl_pinmux.c"
int main(void) {
    assert(jieli_wl82_fixed_pin(22) && !jieli_wl82_fixed_pin(23));
    assert(jieli_wl82_other_bus_pin(112) && jieli_wl82_other_bus_pin(113));
    TUYA_MUL_PIN_CFG_T sensor[] = {{112,TUYA_IIC1_SCL},{113,TUYA_IIC1_SDA}};
    assert(!tkl_multi_io_pinmux_config(sensor,2));
    assert(tkl_io_pinmux_config(IO_PORTA_07,TUYA_IIC1_SCL)==OPRT_NOT_SUPPORTED);
    assert(!iomap.CON1 && s_routes.wl82_iic1_pin_group < 0);
    assert(!jieli_wl82_spi_claim_default(2));
    assert(jieli_wl82_spi_claim_default(0) && jieli_wl82_spi_claim_default(1));
    assert(jieli_wl82_pin_used_by_route(IO_PORTC_03));
    jieli_wl82_spi_finish_open(0, 1, 0);
    jieli_wl82_spi_finish_open(1, 0, 0);
    assert(jieli_wl82_pin_used_by_route(IO_PORTC_03) && !jieli_wl82_pin_used_by_route(IO_PORTC_09));
    jieli_wl82_spi_finish_open(0, 0, 1);
    assert(!jieli_wl82_pin_used_by_route(IO_PORTC_03));
    TUYA_MUL_PIN_CFG_T conflict[] = {{IO_PORTB_01,TUYA_UART0_TX},{IO_PORTA_03,TUYA_SPI2_CLK}};
    assert(tkl_multi_io_pinmux_config(conflict,2) == OPRT_NOT_SUPPORTED);
    assert(!writes && !s_pinmux_lock);
    TUYA_MUL_PIN_CFG_T pair[] = {{IO_PORTA_05,TUYA_UART0_TX},{IO_PORTB_02,TUYA_UART0_RX}};
    assert(tkl_multi_io_pinmux_config(pair,2) == OPRT_INVALID_PARM);
    assert(!writes && !s_pinmux_lock);
    int tx, rx;
    assert(jieli_wl82_uart0_claim(&tx,&rx)==-1);
    pair[0].pin = IO_PORTB_01;
    assert(!tkl_multi_io_pinmux_config(pair,2) && writes == 2);
    assert(jieli_wl82_uart0_claim(&tx,&rx)==1 && tx==IO_PORTB_01 && rx==IO_PORTB_02);
    assert(tkl_io_pinmux_config(IO_PORTB_01,TUYA_GPIO)==OPRT_COM_ERROR);
    jieli_wl82_uart0_release();
    assert(!tkl_io_pinmux_config(IO_PORTB_01,TUYA_GPIO));
    assert(!tkl_io_pinmux_config(IO_PORTB_01,TUYA_UART0_TX));
    assert(jieli_wl82_uart0_claim(&tx,&rx)==-1);
    return 0;
}
""")

    def test_upgrade_engine_headers(self):
        source = (DRIVER / "tkl_ota.c").read_text()
        check = source[source.index("static int jieli_ota_check_head"):source.index("static OPERATE_RET jieli_ota_write")]
        for wl83 in (False, True):
            self.check(("" if wl83 else "#undef JIELI_SELECTED_CHIP_WL83\n") + """
static uint32_t s_ota_payload_len, s_ota_payload_off;
static uint16_t s_ota_payload_hdr_crc;
""" + check + """
int main(void) {
    uint8_t buf[96] = {0};
    memcpy(buf + 16, "update_data", 12);
    memcpy(buf + 48, "app_core", 9);
    buf[4]=32; buf[8]=128; buf[36]=64; buf[40]=64;
    assert(!jieli_ota_check_head(buf,64,128));
    assert(!jieli_ota_check_head(buf,96,129));
    int normal = jieli_ota_check_head(buf,96,128);
    memcpy(buf + 80, "app_core", 9);
    buf[68]=64; buf[72]=32;
    int nested = jieli_ota_check_head(buf,96,128);
#ifdef JIELI_SELECTED_CHIP_WL83
    assert(!normal && nested);
#else
    assert(normal && !nested && s_ota_payload_off==64 && s_ota_payload_len==64);
#endif
    return 0;
}
""")

    def test_ota_timeout_while_callback_posts(self):
        # Model the waiter preempting the callback during semaphore_post.
        source = OTA.split("static int feed(")[0].split("int main(")[0]
        source = source.replace("#define tkl_system_sleep(...)", "#define tkl_system_sleep(...) finish_post()")
        self.check("#define JIELI_VM_KIB 40\nstatic void finish_post(void);\n" + source + r"""
static int slept;
static void finish_post(void) {
    assert(!slept++ && !exits && !releases && s_ota_finish_sem);
    assert(s_ota_finish_state == JL_FINISH_POSTING);
    s_ota_finish_state=JL_FINISH_DONE;
}
int main(void) {
    fault=WAIT;
    s_ota_finish_sem=buf;
    s_ota_finish_state=JL_FINISH_POSTING;
    assert(!jieli_ota_wait(JL_FINISH_BURNING,0) && slept);
    jieli_ota_cleanup();
    assert(releases==1 && exits==1);
    s_ota_finish_state=JL_FINISH_BURNING;
    assert(!jieli_ota_wait(JL_FINISH_BURNING,0));
    jieli_ota_cleanup();
    worker_alive=1;
    assert(tkl_ota_start_notify(4096,0,0)==OPRT_RESOURCE_NOT_READY);
    assert(!jieli_ota_verify_cb(1) && !jieli_ota_burn_cb(0) && !posts);
    assert(tkl_ota_start_notify(4096,0,0)==OPRT_RESOURCE_NOT_READY);
    worker_alive=0;
    assert(!tkl_ota_start_notify(4096,0,0));
    s_ota_busy=1;
    assert(tkl_ota_end_notify(0)==OPRT_RESOURCE_NOT_READY);
    assert(tkl_ota_data_process(NULL,NULL)==OPRT_RESOURCE_NOT_READY);
}
""")

    def test_ota_retry_after_worker_exit(self):
        for wl83 in (False, True):
            with self.subTest(wl83=wl83):
                image = self.root / "retry.bin"
                image.write_bytes(embedded_ug() if wl83 else normal_ug())
                source = "#define JIELI_VM_KIB 32\n" + OTA.split("int main(")[0]
                if not wl83:
                    source = """
#undef JIELI_SELECTED_CHIP_WL83
#define JIELI_SELECTED_CHIP_WL82 1
#define norflash_origin_read(...) 0
#define dual_bank_update_read_data(off,dst,n) (memcpy(dst,out+64+(off),n),n)
""" + source.replace("(size) == 0", "(size) > 0")
                self.check(source + r"""
int main(int argc, char **argv) {
    FILE *file=fopen(argv[1],"rb");
    assert(file);
    unsigned n=fread(buf,1,sizeof(buf),file);
    fclose(file);
    for(int i=0;i<8;i++) {
        fault=BURN_LOST;
        assert(!tkl_ota_start_notify(n,0,0) && !feed(0,n));
        assert(tkl_ota_end_notify(1)==OPRT_COM_ERROR && !s_ota_finish_sem);
        fault=0;
        /* The SDK killed the worker without ever calling burn_cb. */
        assert(!tkl_ota_start_notify(n,0,0) && !feed(0,n));
        assert(!tkl_ota_end_notify(0));
    }
    exit_error=-1;
    worker_alive=1;
    assert(!tkl_ota_start_notify(n,0,0));
    assert(tkl_ota_start_notify(n+1,0,0)==OPRT_RESOURCE_NOT_READY);
    assert(tkl_ota_start_notify(n,0,0)==OPRT_RESOURCE_NOT_READY);
    worker_alive=2; /* A successful queue operation also means the task exists. */
    assert(tkl_ota_start_notify(n,0,0)==OPRT_RESOURCE_NOT_READY);
    worker_alive=exit_error=0;
    assert(!tkl_ota_start_notify(n,0,0) && !feed(0,n));
    assert(!tkl_ota_end_notify(0));
}
""", image)

    def test_wl83_upgrade(self):
        import struct
        raw = embedded_ug()
        hdr = struct.pack("<4sHH6I", b"TJL1", 8, 40, 0x700000, 4096, 65536, 524288, 196608, 65536)
        for vm, data in [(32, raw), (40, hdr+raw)]:
            (self.root / str(vm)).write_bytes(data)
        for vm in [32, 40]:
            with self.subTest(vm=vm):
                self.check(f"#define JIELI_VM_KIB {vm}\n"+OTA, self.root / str(vm), self.root / str(72-vm))
        custom = OTA.replace("JIELI_UF_SIZE 524288", "JIELI_UF_SIZE 458752").replace(
            "JIELI_RCD_SIZE 196608", "JIELI_RCD_SIZE 262144")
        header = struct.pack("<4sHH6I", b"TJL1", 8, 32, 0x700000, 4096, 65536, 458752, 262144, 65536)
        image = self.root / "custom"
        image.write_bytes(header + raw)
        self.check("#define JIELI_VM_KIB 32\n" + custom, image, self.root / "32")
        self.check("#define JIELI_VM_KIB 32\n" + OTA, self.root / "32", image)
