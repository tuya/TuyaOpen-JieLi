#include "tkl_wifi.h"
#include "tkl_memory.h"
#include "jieli/jieli_wakeup_internal.h"
#include "tkl_system.h"
#include "tkl_thread.h"
#include "tkl_queue.h"
#include "tuya_error_code.h"

#include "asm/sfc_norflash_api.h"
#include "lwip/port/lwip.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static WIFI_EVENT_CB s_wifi_event_cb;
static WF_WK_MD_E s_wifi_mode = WWM_STATION;
static uint8_t s_wifi_mac[6];
static uint8_t s_mac_initialized;

#define JIELI_FLASH_UID_LEN 16U

/*
 * Both SDKs expose the same UID type through this header; only the WL83 call
 * takes a flash index. Keep that small compile-time difference in the Wi-Fi
 * TKL so no private cross-file prototype is needed.
 */
static int jieli_read_flash_uid(uint8_t uid[JIELI_FLASH_UID_LEN])
{
    const uint8_t *sdk_uid;

    if (uid == NULL) {
        return -1;
    }
#if defined(JIELI_SELECTED_CHIP_WL82)
    sdk_uid = get_norflash_uuid();
#elif defined(JIELI_SELECTED_CHIP_WL83)
    sdk_uid = get_norflash_uuid(0);
#else
#error "Jieli Wi-Fi MAC requires a selected chip"
#endif
    if (sdk_uid == NULL) {
        return -1;
    }
    memcpy(uid, sdk_uid, JIELI_FLASH_UID_LEN);
    return 0;
}

static int jieli_bytes_are(const uint8_t *bytes, uint32_t length, uint8_t value)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        if (bytes[i] != value) {
            return 0;
        }
    }
    return 1;
}

static int jieli_mac_is_unicast(const uint8_t mac[6])
{
    return mac != NULL && !jieli_bytes_are(mac, 6, 0x00) && !jieli_bytes_are(mac, 6, 0xFF) &&
           (mac[0] & 0x01U) == 0U;
}

static uint64_t jieli_uid_hash(const uint8_t uid[JIELI_FLASH_UID_LEN])
{
    uint64_t hash = UINT64_C(14695981039346656037);
    uint32_t i;
    static const uint8_t domain[] = "TuyaOpen-JieLi-dev-mac-v1";

    for (i = 0; i < sizeof(domain) - 1U; i++) {
        hash ^= domain[i];
        hash *= UINT64_C(1099511628211);
    }
    for (i = 0; i < JIELI_FLASH_UID_LEN; i++) {
        hash ^= uid[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static int jieli_mac_initialize(void)
{
    uint8_t uid[JIELI_FLASH_UID_LEN];
    uint64_t hash;
    uint32_t i;

    if (s_mac_initialized) {
        return 0;
    }
    if (jieli_read_flash_uid(uid) != 0 || jieli_bytes_are(uid, sizeof(uid), 0x00) ||
        jieli_bytes_are(uid, sizeof(uid), 0xFF)) {
        return -1;
    }

    hash = jieli_uid_hash(uid);
    for (i = 0; i < 6U; i++) {
        s_wifi_mac[i] = (uint8_t)(hash >> (40U - (i * 8U)));
    }
    /* IEEE 802 locally administered unicast address for development Wi-Fi. */
    s_wifi_mac[0] = (uint8_t)((s_wifi_mac[0] & 0xFCU) | 0x02U);
    memset(uid, 0, sizeof(uid));
    s_mac_initialized = 1;
    return 0;
}

static int jieli_mac_get_wifi(uint8_t mac[6])
{
    if (mac == NULL || jieli_mac_initialize() != 0) {
        return -1;
    }
    memcpy(mac, s_wifi_mac, sizeof(s_wifi_mac));
    return 0;
}

#if defined(JIELI_SELECTED_CHIP_WL83)
/* assign_macaddr.c uses this weak hook to initialize the radio and lwIP
 * netif together, before the first association or DHCP request. */
int jieli_chip_mac_get_wifi(uint8_t mac[6])
{
    return jieli_mac_get_wifi(mac);
}
#endif

static int jieli_mac_set_wifi(const uint8_t mac[6])
{
    if (!jieli_mac_is_unicast(mac) || jieli_mac_initialize() != 0) {
        return -1;
    }
    memcpy(s_wifi_mac, mac, sizeof(s_wifi_mac));
    return 0;
}

/*
 * netmgr starts a single 20s watchdog when it calls station_connect, and this
 * adapter only reports WFE_CONNECTED once DHCP has completed, so association
 * and DHCP share that one budget. Keep their sum below 20s, with margin for
 * the events to be delivered: 12 + 5 = 17s. That still leaves the native
 * scan/association enough time to find an intermittently visible AP.
 */
#define JIELI_WIFI_STA_CONNECT_TIMEOUT_SEC 12
#define JIELI_WIFI_DHCP_TIMEOUT_SEC 5

/* wifi_connect.h is not included here because its wifi_def.h uses C++ enum
 * syntax, so declare this C-compatible SDK entry point directly. */
extern void wifi_set_sta_connect_timeout(int sec);

enum jieli_wifi_event {
    JIELI_WIFI_MODULE_INIT,
    JIELI_WIFI_MODULE_START,
    JIELI_WIFI_MODULE_STOP,
    JIELI_WIFI_MODULE_START_ERR,
    JIELI_WIFI_AP_START,
    JIELI_WIFI_AP_STOP,
    JIELI_WIFI_STA_START,
    JIELI_WIFI_STA_STOP,
    JIELI_WIFI_STA_SCAN_COMPLETED,
    JIELI_WIFI_STA_CONNECT_SUCC,
    JIELI_WIFI_STA_CONNECT_NO_SSID,
    JIELI_WIFI_STA_CONNECT_ASSOC_FAIL,
    JIELI_WIFI_STA_CONNECT_ASSOC_TIMEOUT,
    JIELI_WIFI_STA_DISCONNECT,
    JIELI_WIFI_SMP_CFG_START,
    JIELI_WIFI_SMP_CFG_STOP,
    JIELI_WIFI_SMP_CFG_TIMEOUT,
    JIELI_WIFI_SMP_CFG_COMPLETED,
    JIELI_WIFI_DHCP_SUCC,
    JIELI_WIFI_DHCP_TIMEOUT,
};

enum jieli_wifi_auth_mode {
    JIELI_WIFI_AUTH_OPEN,
    JIELI_WIFI_AUTH_WEP,
    JIELI_WIFI_AUTH_WAPI,
    JIELI_WIFI_AUTH_WPA,
    JIELI_WIFI_AUTH_WPA2,
    JIELI_WIFI_AUTH_WPA_WPA2,
    JIELI_WIFI_AUTH_WPA3,
};

struct jieli_wifi_scan_info {
    unsigned char ssid_len;
    char ssid[33];
    unsigned char mac_addr[6];
    char rssi;
    char snr;
    char rssi_db;
    char rssi_rsv;
    char channel_number;
    unsigned char signal_strength;
    unsigned char signal_quality;
    unsigned char supported_rates[16];
    /* wifi_def.h declares WIFI_802_11_AUTH_MODE with an 8-bit underlying
     * type.  Do not use a C enum here: on this toolchain a plain enum is
     * 32-bit and would shift the stride of every result after the first AP. */
    uint8_t auth_mode;
};

struct jieli_wifi_mode_info {
    int mode;
    char *ssid;
    char *pwd;
};

extern void wifi_set_event_callback(int (*cb)(void *, int));
extern int wifi_on(void);
extern int wifi_is_on(void);
extern int wifi_off(void);
extern void wifi_set_connect_sta_block(int block);
extern int wifi_get_mac(unsigned char *mac);
extern int wifi_set_mac(char *mac);
#if defined(JIELI_SELECTED_CHIP_WL83)
extern void set_wireless_netif_macaddr(const char *mac_addr);
#endif
extern unsigned int wifi_get_channel(void);
extern void wifi_set_channel(unsigned char channel);
extern void wifi_get_bssid(unsigned char bssid[6]);
extern void wifi_get_mode_cur_info(struct jieli_wifi_mode_info *info);
extern int wifi_enter_sta_mode(char *ssid, char *password);
extern int wifi_enter_ap_mode(char *ssid, char *password);
extern void wifi_set_sta_connect_best_ssid(unsigned char enable);
#define JIELI_WIFI_MODE_STA 1
#define JIELI_WIFI_MODE_AP  2
struct jieli_wifi_store_info {
    int mode;
    unsigned char pwd[2][64];
#if defined(JIELI_SELECTED_CHIP_WL83)
    unsigned char ssid[3][33];
#else
    unsigned char ssid[2][33];
#endif
    int p2p_role;
    unsigned char sta_cnt;
    unsigned char connect_best_network;
} __attribute__((packed));
extern int wifi_set_default_mode(struct jieli_wifi_store_info *parm, char force, char store);
extern int wifi_scan_req(void);
extern struct jieli_wifi_scan_info *wifi_get_scan_result(unsigned int *count);
extern void wifi_clear_scan_result(void);
extern char wifi_get_rssi(void);
extern int wifi_enter_smp_cfg_mode(void);
extern int wifi_get_sta_connect_state(void);

static OPERATE_RET jieli_result(int result)
{
    return (result == 0) ? OPRT_OK : OPRT_COM_ERROR;
}

static void jieli_set_default_mode(int mode, const char *ssid, const char *pwd)
{
    struct jieli_wifi_store_info info;
    const unsigned slot = (mode == JIELI_WIFI_MODE_AP) ? 1u : 0u;

    memset(&info, 0, sizeof(info));
    info.mode = mode;
    if (ssid != NULL) {
        strncpy((char *)info.ssid[slot], ssid, sizeof(info.ssid[slot]) - 1);
    }
    if (pwd != NULL) {
        strncpy((char *)info.pwd[slot], pwd, sizeof(info.pwd[slot]) - 1);
    }
    wifi_set_default_mode(&info, 1, 0);
}

static int jieli_parse_ipv4(const char *text, uint8_t address[4])
{
    unsigned int a;
    unsigned int b;
    unsigned int c;
    unsigned int d;
    char tail;

    if (!text || !address || sscanf(text, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 || b > 255 ||
        c > 255 || d > 255) {
        return -1;
    }
    address[0] = (uint8_t)a;
    address[1] = (uint8_t)b;
    address[2] = (uint8_t)c;
    address[3] = (uint8_t)d;
    return 0;
}

static int jieli_set_ap_lan_info(const WF_AP_CFG_IF_S *cfg)
{
    uint8_t ip[4];
    uint8_t mask[4];
    uint8_t gateway[4];
    struct lan_setting setting = {0};

    if (jieli_parse_ipv4(cfg->ip.ip, ip) != 0 || jieli_parse_ipv4(cfg->ip.mask, mask) != 0 ||
        jieli_parse_ipv4(cfg->ip.gw, gateway) != 0 || ip[3] == 255) {
        return -1;
    }

    setting.WIRELESS_IP_ADDR0 = ip[0];
    setting.WIRELESS_IP_ADDR1 = ip[1];
    setting.WIRELESS_IP_ADDR2 = ip[2];
    setting.WIRELESS_IP_ADDR3 = ip[3];
    setting.WIRELESS_NETMASK0 = mask[0];
    setting.WIRELESS_NETMASK1 = mask[1];
    setting.WIRELESS_NETMASK2 = mask[2];
    setting.WIRELESS_NETMASK3 = mask[3];
    setting.WIRELESS_GATEWAY0 = gateway[0];
    setting.WIRELESS_GATEWAY1 = gateway[1];
    setting.WIRELESS_GATEWAY2 = gateway[2];
    setting.WIRELESS_GATEWAY3 = gateway[3];
    setting.SERVER_IPADDR1 = ip[0];
    setting.SERVER_IPADDR2 = ip[1];
    setting.SERVER_IPADDR3 = ip[2];
    setting.SERVER_IPADDR4 = ip[3];
    setting.CLIENT_IPADDR1 = ip[0];
    setting.CLIENT_IPADDR2 = ip[1];
    setting.CLIENT_IPADDR3 = ip[2];
    setting.CLIENT_IPADDR4 = (uint8_t)(ip[3] + 1);
    setting.SUB_NET_MASK1 = mask[0];
    setting.SUB_NET_MASK2 = mask[1];
    setting.SUB_NET_MASK3 = mask[2];
    setting.SUB_NET_MASK4 = mask[3];
    return net_set_lan_info(&setting);
}

#if defined(JIELI_SELECTED_CHIP_WL83)
#include "system/spinlock.h"

/* WL83 continues scanning after ASSOC_TIMEOUT. On AC792 the next scan
 * completed at +3820 ms and associated at +5104 ms. Allow one recovery
 * window without restarting STA or resetting netmgr's own watchdog. */
#define JIELI_ASSOC_GRACE_MS 5500u
DEFINE_SPINLOCK(s_assoc_lock);
enum jieli_sta_phase { JL_STA_IDLE, JL_STA_JOINING, JL_STA_GRACE, JL_STA_LINKED };
static enum jieli_sta_phase s_assoc_phase;
static uint32_t s_assoc_timeout_ms;
static uint32_t s_link_up_ms;

static void jieli_sta_set_phase(enum jieli_sta_phase phase)
{
    spin_lock(&s_assoc_lock);
    s_assoc_phase = phase;
    spin_unlock(&s_assoc_lock);
}

static void jieli_sta_assoc_timeout(void)
{
    uint32_t now = (uint32_t)tkl_system_get_millisecond();
    spin_lock(&s_assoc_lock);
    if (s_assoc_phase == JL_STA_JOINING) {
        s_assoc_timeout_ms = now;
        s_assoc_phase = JL_STA_GRACE;
    }
    spin_unlock(&s_assoc_lock);
}

static void jieli_sta_join_poll(void)
{
    uint32_t now = (uint32_t)tkl_system_get_millisecond();
    int failed = 0;
    spin_lock(&s_assoc_lock);
    if (s_assoc_phase == JL_STA_GRACE && (int32_t)(now - s_assoc_timeout_ms) >= (int32_t)JIELI_ASSOC_GRACE_MS) {
        s_assoc_phase = JL_STA_IDLE;
        failed = 1;
    }
    spin_unlock(&s_assoc_lock);
    if (failed && s_wifi_event_cb != NULL) {
        printf("[JIELI][WIFI] association timeout confirmed\n");
        s_wifi_event_cb(WFE_CONNECT_FAILED, NULL);
    }
}
#endif

static int jieli_wifi_event_cb(void *priv, int event);

/* Resident STA worker infrastructure (defined next to
 * tkl_wifi_station_connect); started early from tkl_wifi_init(). */
static OPERATE_RET jieli_wifi_worker_start(void);

static int jieli_wifi_event_cb(void *priv, int event)
{
    (void)priv;
    printf("[JIELI][WIFI] native event:%d\n", event);
    if (!s_wifi_event_cb) {
        return 0;
    }

    switch (event) {
    case JIELI_WIFI_MODULE_INIT:
#if defined(JIELI_SELECTED_CHIP_WL83)
    /* A deferred WL83 start may deliver START without INIT. These setters
     * are idempotent and must run before the first STA scan. */
    case JIELI_WIFI_MODULE_START:
#endif
        wifi_set_connect_sta_block(0);
        wifi_set_sta_connect_best_ssid(0);
        wifi_set_sta_connect_timeout(JIELI_WIFI_STA_CONNECT_TIMEOUT_SEC);
        lwip_set_dhcp_timeout(JIELI_WIFI_DHCP_TIMEOUT_SEC);
        break;
    case JIELI_WIFI_AP_START:
        /* The AP transition is asynchronous and may restore STA auto-connect. */
        wifi_set_sta_connect_best_ssid(0);
        break;
#if defined(JIELI_SELECTED_CHIP_WL83)
    case JIELI_WIFI_STA_CONNECT_SUCC:
        {
            uint32_t now = (uint32_t)tkl_system_get_millisecond();
            spin_lock(&s_assoc_lock);
            s_link_up_ms = now;
            s_assoc_phase = JL_STA_LINKED;
            spin_unlock(&s_assoc_lock);
        }
        break;
    case JIELI_WIFI_STA_CONNECT_ASSOC_TIMEOUT:
        jieli_sta_assoc_timeout();
        break;
#endif
    case JIELI_WIFI_DHCP_SUCC:
        /* Association success only means the link is up. Tuya cloud needs a
         * valid IP/DNS route, so report WFE_CONNECTED only after DHCP. */
#if defined(JIELI_SELECTED_CHIP_WL83)
        jieli_sta_set_phase(JL_STA_LINKED);
#endif
        s_wifi_event_cb(WFE_CONNECTED, NULL);
        break;
    case JIELI_WIFI_STA_CONNECT_NO_SSID:
    case JIELI_WIFI_STA_CONNECT_ASSOC_FAIL:
#if defined(JIELI_SELECTED_CHIP_WL83)
        jieli_sta_set_phase(JL_STA_IDLE);
#else
    case JIELI_WIFI_STA_CONNECT_ASSOC_TIMEOUT:
#endif
        s_wifi_event_cb(WFE_CONNECT_FAILED, NULL);
        break;
    case JIELI_WIFI_STA_DISCONNECT:
    case JIELI_WIFI_DHCP_TIMEOUT:
    case JIELI_WIFI_MODULE_STOP:
#if defined(JIELI_SELECTED_CHIP_WL83)
        jieli_sta_set_phase(JL_STA_IDLE);
#endif
        s_wifi_event_cb(WFE_DISCONNECTED, NULL);
        break;
    default:
        break;
    }
    return 0;
}

static uint8_t jieli_auth_mode(uint8_t mode)
{
    switch (mode) {
    case JIELI_WIFI_AUTH_OPEN:
        return WAAM_OPEN;
    case JIELI_WIFI_AUTH_WEP:
        return WAAM_WEP;
    case JIELI_WIFI_AUTH_WPA:
        return WAAM_WPA_PSK;
    case JIELI_WIFI_AUTH_WPA2:
        return WAAM_WPA2_PSK;
    case JIELI_WIFI_AUTH_WPA_WPA2:
        return WAAM_WPA_WPA2_PSK;
    case JIELI_WIFI_AUTH_WPA3:
        return WAAM_WPA_WPA3_SAE;
    default:
        return WAAM_UNKNOWN;
    }
}

OPERATE_RET tkl_wifi_init(WIFI_EVENT_CB cb)
{
    OPERATE_RET rt;

#if defined(JIELI_SELECTED_CHIP_WL83)
    jieli_sta_set_phase(JL_STA_IDLE);
#endif
    s_wifi_event_cb = cb;
    wifi_set_event_callback(jieli_wifi_event_cb);
    /* Keep the initial WiFi start from reconnecting an empty/stale STA entry
     * while Tuya netcfg is using BLE provisioning.  Starting the native WiFi
     * task here triggers a periodic empty-SSID scan that starves the wl82 BLE
     * controller during the first large provisioning write.  Start WiFi
     * lazily from the STA/AP entry points below. */
    wifi_set_sta_connect_best_ssid(0);
    /* Bring the resident STA worker up in this early, quiet window; creating
     * it later from the BLE workqueue crashed the FreeRTOS list code. */
    rt = jieli_wifi_worker_start();
    if (rt != OPRT_OK) {
        return rt;
    }
    printf("[JIELI][WIFI] init registered, WiFi start is deferred\n");
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_scan_ap(const int8_t *ssid, AP_IF_S **ap_ary, uint32_t *num)
{
    uint32_t count = 0;
    struct jieli_wifi_scan_info *result;
    AP_IF_S *aps;
    uint32_t out_count = 0;

    if (!ap_ary || !num) {
        return OPRT_INVALID_PARM;
    }
    *ap_ary = NULL;
    *num = 0;

    if (wifi_scan_req() != 0) {
        return OPRT_COM_ERROR;
    }
    for (uint32_t retry = 0; retry < 100; ++retry) {
        result = wifi_get_scan_result(&count);
        if (result && count) {
            break;
        }
        tkl_system_delay(100);
    }
    if (!result || count == 0) {
        wifi_clear_scan_result();
        return OPRT_OK;
    }

    aps = (AP_IF_S *)tkl_system_calloc(count, sizeof(AP_IF_S));
    if (!aps) {
        wifi_clear_scan_result();
        return OPRT_MALLOC_FAILED;
    }
    for (uint32_t i = 0; i < count; ++i) {
        /* TuyaOpen reserves one byte for the terminator in WIFI_SSID_LEN. */
        if (result[i].ssid_len > WIFI_SSID_LEN) {
            continue;
        }
        if (ssid && (strlen((const char *)ssid) != result[i].ssid_len ||
                     memcmp(ssid, result[i].ssid, result[i].ssid_len) != 0)) {
            continue;
        }
        aps[out_count].channel = (uint8_t)result[i].channel_number;
        aps[out_count].rssi = result[i].rssi;
        memcpy(aps[out_count].bssid, result[i].mac_addr, sizeof(aps[out_count].bssid));
        aps[out_count].s_len = result[i].ssid_len;
        memcpy(aps[out_count].ssid, result[i].ssid, result[i].ssid_len);
        aps[out_count].ssid[result[i].ssid_len] = '\0';
        aps[out_count].security = jieli_auth_mode(result[i].auth_mode);
        ++out_count;
    }
    wifi_clear_scan_result();
    if (!out_count) {
        tkl_system_free(aps);
        return OPRT_OK;
    }
    *ap_ary = aps;
    *num = out_count;
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_release_ap(AP_IF_S *ap)
{
    tkl_system_free(ap);
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_start_ap(const WF_AP_CFG_IF_S *cfg)
{
    int result;

    if (!cfg) {
        return OPRT_INVALID_PARM;
    }
#if defined(JIELI_SELECTED_CHIP_WL83)
    jieli_sta_set_phase(JL_STA_IDLE);
#endif
    /* NOTE: same caller-context hazard as STA if the AP netcfg path is ever
     * re-enabled (wifi_on() on the caller's task); BLE-only netcfg does not
     * reach this today. Route through a worker thread before turning the
     * AP provisioning module back on. */
    if (!wifi_is_on()) {
        jieli_set_default_mode(JIELI_WIFI_MODE_AP, cfg->ssid, cfg->passwd);
        if (wifi_on() != 0) {
            return OPRT_COM_ERROR;
        }
    }
    /* Do not power down the shared WiFi/LwIP stack here; AP mode performs the
     * native mode transition and the BLE netcfg path runs concurrently. */
    wifi_set_sta_connect_best_ssid(0);
    if (jieli_set_ap_lan_info(cfg) != 0) {
        return OPRT_INVALID_PARM;
    }
    if (cfg->chan) {
        wifi_set_channel(cfg->chan);
    }
    s_wifi_mode = WWM_SOFTAP;
    result = wifi_enter_ap_mode((char *)cfg->ssid, (char *)cfg->passwd);
    /* AP mode reinitialization may restore the SDK default STA auto-connect. */
    wifi_set_sta_connect_best_ssid(0);
    return jieli_result(result);
}

/* The vendor Wi-Fi connect path may retain these pointers after
 * wifi_enter_sta_mode() returns. Keep the credentials in static storage, as
 * the reference ipc_ac7916a adapter does with jl_on_ssid/jl_on_password.
 * Declared up here because tkl_wifi_stop_ap() below also re-enters STA mode. */
static char s_sta_ssid[WIFI_SSID_LEN + 1];
static char s_sta_passwd[WIFI_PASSWD_LEN + 1];

OPERATE_RET tkl_wifi_stop_ap(void)
{
    int result;

    /* The module is not powered, so there is no AP to leave. */
    if (!wifi_is_on()) {
        s_wifi_mode = WWM_STATION;
        return OPRT_OK;
    }

    /* Do NOT power the module down, which is what this used to do. Tuya stops
     * the AP netcfg with ap_netcfg.c's `tal_wifi_ap_stop()` and then goes
     * straight to `tal_wifi_set_work_mode(WWM_STATION)` + the STA connect, so a
     * wifi_off() here is always followed by another wifi_on(). That off/on pair
     * is not symmetric in the vendor release: wifi_off() detaches the netdev
     * (`RtmpOSNetDevDetach(): dev->name=ra0!`) but leaves the lwIP netif
     * registered, so the next wifi_on() runs `Init_LwIP` a second time and
     * netif_add() trips lwIP's "netif already added" assertion in a loop that
     * never recovers. Measured on AC79_DevKitBoard (2026-10-10): two
     * `|Init_LwIP` lines in one boot, 119 assertions within 0.4 s of the
     * second, and the device never reached association.
     *
     * Leaving it at that is not enough either: merely recording the mode leaves
     * the AP beaconing until some later station connect happens, and
     * tkl_wifi_get_work_mode() keeps reporting SoftAP in the meantime. The
     * vendor SDK exposes no AP-stop call and no runtime mode switch other than
     * wifi_enter_sta_mode(), so that is the exit - the same way
     * tkl_wifi_start_ap() above enters AP mode on the caller's task. It is not
     * the wifi_on() bring-up the NOTE there warns about.
     *
     * Credentials: the stored ones, which the STA worker would use next anyway.
     * They are empty before the first provisioning, so that case performs a
     * bare mode switch out of AP. */
    wifi_set_sta_connect_best_ssid(0);
    result = wifi_enter_sta_mode(s_sta_ssid, s_sta_passwd);
    /* The reviewer's point: state only after the switch has been attempted. */
    s_wifi_mode = WWM_STATION;
    return jieli_result(result);
}

OPERATE_RET tkl_wifi_set_cur_channel(const uint8_t chan)
{
    wifi_set_channel(chan);
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_get_cur_channel(uint8_t *chan)
{
    if (!chan) {
        return OPRT_INVALID_PARM;
    }
    *chan = (uint8_t)wifi_get_channel();
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_set_sniffer(const BOOL_T en, const SNIFFER_CALLBACK cb)
{
    (void)en;
    (void)cb;
    return OPRT_NOT_SUPPORTED;
}

static void jieli_ip_to_text(uint32_t value, char *text, size_t text_size)
{
    ip4addr_ntoa_r((const ip4_addr_t *)&value, text, text_size);
}

OPERATE_RET tkl_wifi_get_ip(const WF_IF_E wf, NW_IP_S *ip)
{
    struct netif_info info;
    (void)wf;
    if (!ip) {
        return OPRT_INVALID_PARM;
    }
    memset(ip, 0, sizeof(*ip));
    memset(&info, 0, sizeof(info));
    lwip_get_netif_info(WIFI_NETIF, &info);
    jieli_ip_to_text(info.ip, ip->ip, sizeof(ip->ip));
    jieli_ip_to_text(info.netmask, ip->mask, sizeof(ip->mask));
    jieli_ip_to_text(info.gw, ip->gw, sizeof(ip->gw));
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_get_ipv6(const WF_IF_E wf, NW_IP_TYPE type, NW_IP_S *ip)
{
    (void)wf;
    (void)type;
    if (!ip) {
        return OPRT_INVALID_PARM;
    }
    memset(ip, 0, sizeof(*ip));
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_wifi_set_ip(const WF_IF_E wf, NW_IP_S *ip)
{
    (void)wf;
    (void)ip;
    return OPRT_NOT_SUPPORTED;
}

static int jieli_apply_wifi_mac(const uint8_t mac[6])
{
#if defined(JIELI_SELECTED_CHIP_WL83)
    uint8_t current[6];
    if (wifi_get_mac(current) == 0 && memcmp(current, mac, sizeof(current)) == 0) {
        set_wireless_netif_macaddr((const char *)mac);
        return 0;
    }
#endif
    int result = wifi_set_mac((char *)mac);
#if defined(JIELI_SELECTED_CHIP_WL83)
    if (result == 0) {
        set_wireless_netif_macaddr((const char *)mac);
    }
#endif
    return result;
}

OPERATE_RET tkl_wifi_set_mac(const WF_IF_E wf, const NW_MAC_S *mac)
{
    (void)wf;
    if (!mac) {
        return OPRT_INVALID_PARM;
    }
    if (jieli_mac_set_wifi(mac->mac) != 0) {
        return OPRT_INVALID_PARM;
    }
    if (!wifi_is_on()) {
        return OPRT_OK;
    }
    return jieli_result(jieli_apply_wifi_mac(mac->mac));
}

OPERATE_RET tkl_wifi_get_mac(const WF_IF_E wf, NW_MAC_S *mac)
{
    (void)wf;
    if (!mac) {
        return OPRT_INVALID_PARM;
    }
    return jieli_mac_get_wifi(mac->mac) == 0 ? OPRT_OK : OPRT_COM_ERROR;
}

OPERATE_RET tkl_wifi_set_work_mode(const WF_WK_MD_E mode)
{
    switch (mode) {
    case WWM_POWERDOWN:
        s_wifi_mode = mode;
#if defined(JIELI_SELECTED_CHIP_WL83)
        jieli_sta_set_phase(JL_STA_IDLE);
#endif
        return jieli_result(wifi_off());
    case WWM_STATION:
        /* Record the mode only. This call arrives on the BLE workqueue
         * during netcfg completion; the module power-up runs on the
         * tkl_wifi_station_connect() worker thread instead (see above). */
        s_wifi_mode = mode;
        return OPRT_OK;
    case WWM_SOFTAP:
        /* netcfg supplies the SSID/password in tkl_wifi_start_ap(). */
        s_wifi_mode = mode;
        return OPRT_OK;
    case WWM_SNIFFER:
        s_wifi_mode = mode;
        return jieli_result(wifi_enter_smp_cfg_mode());
    default:
        return OPRT_NOT_SUPPORTED;
    }
}

OPERATE_RET tkl_wifi_get_work_mode(WF_WK_MD_E *mode)
{
    struct jieli_wifi_mode_info info;
    if (!mode) {
        return OPRT_INVALID_PARM;
    }
    memset(&info, 0, sizeof(info));
    wifi_get_mode_cur_info(&info);
    switch (info.mode) {
    case 1:
        *mode = WWM_STATION;
        break;
    case 2:
        *mode = WWM_SOFTAP;
        break;
    case 4:
        *mode = WWM_SNIFFER;
        break;
    default:
        *mode = s_wifi_mode;
        break;
    }
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_get_connected_ap_info(FAST_WF_CONNECTED_AP_INFO_T **fast_ap_info)
{
    if (fast_ap_info) {
        *fast_ap_info = NULL;
    }
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_wifi_get_bssid(uint8_t *mac)
{
    if (!mac) {
        return OPRT_INVALID_PARM;
    }
    wifi_get_bssid(mac);
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_set_country_code(const COUNTRY_CODE_E ccode)
{
    return ccode == COUNTRY_CODE_CN ? OPRT_OK : OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_wifi_set_rf_calibrated(void) { return OPRT_OK; }

/*
 * Wi-Fi station power save.
 *
 * tkl_wifi_set_lp_mode() is the hook tuya_pm/lpmgr use to let the radio doze
 * between beacons, and examples/lowpower/wifi_ps calls it directly. The two
 * SDKs offer different runtime controls, so the mapping is chip-specific:
 *
 *   WL82  low_power_hw_unsleep_lock()/_unlock(), declared in
 *         asm/power_interface.h and defined in cpu/wl82/liba/cpu.a. This is
 *         the SDK's own Wi-Fi sleep gate - apps/common/example/wifi/low_power/
 *         main.c toggles exactly this pair, commented "调用这句话以后开始不允许
 *         WIFI进入休眠" (no Wi-Fi sleep) and "开始允许WIFI进入休眠" (Wi-Fi sleep
 *         allowed). The pair is counted inside the SDK, so it is only called on
 *         a state change.
 *
 *   WL83  has no RF keep-awake symbol at all: the whole cpu/wl83/liba set was
 *         searched with llvm-nm and no low_power_*unsleep* exists. Wi-Fi low
 *         power is decided at build time by TCFG_LOWPOWER_FUNCTION, which
 *         drives config_wifi_lowpower_enable in apps/common/net/wifi_conf.c.
 *         What the SDK does expose at run time is the beacon listening policy,
 *         defined in cpu/wl83/liba/wl_wifi_sta.a, so "awake" is expressed
 *         there as the vendor's highest-priority policy: listen to every TIM
 *         (every beacon) instead of only to DTIM.
 *
 * The listen-policy setters are not declared in any header - the WL82 ones are
 * plain functions in apps/common/net/wifi_conf.c, which this platform stages
 * and compiles (sdk_overlay.py injects it into the staged Makefile), and the
 * WL83 ones are library symbols the vendor documents only in an API comment at
 * sdk/apps/common/net/wifi_conf.c. Both sets are declared here from those two
 * sources; neither signature is guessed.
 *
 * dtim <= 1 uses the SDK DTIM policy. Custom intervals count beacons,
 * not multiples of the AP's DTIM period.
 * A larger dtim (> 1) maps to the SDK's custom beacon listen interval:
 *   WL82  wl_set_custom_listen_interval((u16)dtim) + wl_enabled_listen_custom_intervals()
 *   WL83  wifi_psmode_enable_listen_customized_intervals() when dtim matches
 *         config_wifi_psmode_customized_listen_interval (10); other > 1 values
 *         are refused with OPRT_NOT_SUPPORTED rather than silently rounded.
 */
#if defined(JIELI_SELECTED_CHIP_WL82)
#include "asm/power_interface.h"

extern void wl_enabled_listen_dtim(void);
extern void wl_enabled_listen_each_tim(void);
extern void wl_set_custom_listen_interval(u16 interval);
extern void wl_enabled_listen_custom_intervals(void);
#elif defined(JIELI_SELECTED_CHIP_WL83)
extern void wifi_psmode_enable_listen_dtim(void);
extern void wifi_psmode_disable_listen_dtim(void);
extern void wifi_psmode_enable_listen_customized_intervals(void);
extern void wifi_psmode_disable_listen_customized_intervals(void);
extern void wl_enable_listen_each_tim(void);
extern void wifi_psmode_disable_listen_each_tim(void);
extern const u8 config_wifi_psmode_customized_listen_interval;
#else
#error "Jieli Wi-Fi power save requires a selected chip"
#endif

static TKL_MUTEX_HANDLE s_lp_mutex = NULL;
#if defined(JIELI_SELECTED_CHIP_WL82)
/* Whether this adapter is currently holding the SDK's Wi-Fi sleep gate. FALSE
 * at boot, because the gate starts open: the first request to sleep has
 * nothing to release, and releasing an unheld lock would drive the SDK's
 * counter below zero. */
static BOOL_T s_rf_awake_held = FALSE;
#endif

OPERATE_RET tkl_wifi_set_lp_mode(const BOOL_T enable, const uint8_t dtim)
{
    OPERATE_RET rt;

#if defined(JIELI_SELECTED_CHIP_WL83)
    /* Refused before any state is touched: WL83's customized listen interval is
     * a compile-time const (default 10), so other dtim > 1 values cannot be
     * honoured without changing wifi_conf.c. */
    if (enable && dtim > 1 && dtim != config_wifi_psmode_customized_listen_interval) {
        return OPRT_NOT_SUPPORTED;
    }
#endif

    rt = jieli_pm_lock(&s_lp_mutex);
    if (rt != OPRT_OK) {
        return rt;
    }

#if defined(JIELI_SELECTED_CHIP_WL82)
    if (enable) {
        if (s_rf_awake_held) {
            low_power_hw_unsleep_unlock();
            s_rf_awake_held = FALSE;
        }
        if (dtim > 1) {
            wl_set_custom_listen_interval((u16)dtim);
            wl_enabled_listen_custom_intervals();
        } else {
            wl_enabled_listen_dtim();
        }
    } else {
        if (!s_rf_awake_held) {
            low_power_hw_unsleep_lock();
            s_rf_awake_held = TRUE;
        }
        /* The sleep gate above is what keeps the radio awake on WL82; the
         * listening policy is left where the SDK has it. */
    }
#else
    if (enable) {
        wifi_psmode_disable_listen_each_tim();
        if (dtim > 1) {
            wifi_psmode_disable_listen_dtim();
            wifi_psmode_enable_listen_customized_intervals();
        } else {
            wifi_psmode_disable_listen_customized_intervals();
            wifi_psmode_enable_listen_dtim();
        }
    } else {
        wifi_psmode_disable_listen_dtim();
        wifi_psmode_disable_listen_customized_intervals();
        wl_enable_listen_each_tim();
    }
#endif

    tkl_mutex_unlock(s_lp_mutex);

    return OPRT_OK;
}

OPERATE_RET tkl_wifi_station_fast_connect(const FAST_WF_CONNECTED_AP_INFO_T *fast_ap_info)
{
    (void)fast_ap_info;
    return OPRT_NOT_SUPPORTED;
}

/*
 * STA association worker.
 *
 * tkl_wifi_station_connect() is reached from the BLE workqueue (netcfg
 * completion) and from netmgr retries. Creating a task at runtime from that
 * context (os_task_create) and/or driving the native module bring-up from it
 * repeatedly crashed the system with an AXI fault inside the FreeRTOS list
 * code (2026-09-18 logs, identical with a 5120 and a 11264 byte workqueue
 * stack, so not a plain overflow). The worker therefore runs as a resident
 * task created once during tkl_wifi_init() -- the same early, quiet window
 * the other TAL threads use -- and requests are queued to it. Outcomes reach
 * Tuya through the WFE_* event callbacks.
 */
typedef struct {
    char ssid[WIFI_SSID_LEN + 1];
    char passwd[WIFI_PASSWD_LEN + 1];
} jieli_sta_work_t;

#define JIELI_WIFI_WORK_QUEUE_LEN 4

static TKL_QUEUE_HANDLE s_sta_work_queue;
static TKL_THREAD_HANDLE s_sta_worker_thread;

static void jieli_sta_connect_work(const jieli_sta_work_t *work)
{
    int result;
    int wifi_is_started;
    int mac_result;
    int set_mac_result;

    wifi_is_started = wifi_is_on();
#if defined(JIELI_SELECTED_CHIP_WL83)
    /* netmgr calls disconnect before every retry. The native link may
     * already be up (WL83 state 2) and waiting for its first DHCP lease.
     * Re-entering STA tears it down. Never extend the original DHCP window. */
    if (wifi_is_started && strcmp(work->ssid, s_sta_ssid) == 0 &&
        strcmp(work->passwd, s_sta_passwd) == 0 && wifi_get_sta_connect_state() == 2) {
        spin_lock(&s_assoc_lock);
        uint32_t linked_at = s_link_up_ms;
        spin_unlock(&s_assoc_lock);
        if ((uint32_t)tkl_system_get_millisecond() - linked_at < JIELI_WIFI_DHCP_TIMEOUT_SEC * 1000u) {
            printf("[JIELI][WIFI] STA already associated, waiting for DHCP\n");
            return;
        }
    }
#endif
    memcpy(s_sta_ssid, work->ssid, sizeof(s_sta_ssid));
    memcpy(s_sta_passwd, work->passwd, sizeof(s_sta_passwd));
    printf("[JIELI][WIFI] sta worker begin ssid_len:%u passwd_len:%u\n",
           (unsigned int)strlen(s_sta_ssid), (unsigned int)strlen(s_sta_passwd));
    if (!wifi_is_started) {
        printf("[JIELI][WIFI][TRACE] stage=wifi_on_begin\n");
        jieli_set_default_mode(JIELI_WIFI_MODE_STA, s_sta_ssid, s_sta_passwd);
#if defined(JIELI_SELECTED_CHIP_WL83)
        /* wifi_on starts the forced STA mode and can deliver events inline. */
        jieli_sta_set_phase(JL_STA_JOINING);
#endif
        result = wifi_on();
        printf("[JIELI][WIFI][TRACE] stage=wifi_on_done result:%d\n", result);
        if (result != 0) {
#if defined(JIELI_SELECTED_CHIP_WL83)
            jieli_sta_set_phase(JL_STA_IDLE);
#endif
            printf("[JIELI][WIFI] sta worker wifi_on failed\n");
            if (s_wifi_event_cb != NULL) {
                s_wifi_event_cb(WFE_CONNECT_FAILED, NULL);
            }
            return;
        }
    }

    {
        uint8_t mac[6];
        printf("[JIELI][WIFI][TRACE] stage=wifi_mac_get_begin\n");
        mac_result = jieli_mac_get_wifi(mac);
        printf("[JIELI][WIFI][TRACE] stage=wifi_mac_get_done result:%d\n", mac_result);
        if (mac_result != 0) {
#if defined(JIELI_SELECTED_CHIP_WL83)
            jieli_sta_set_phase(JL_STA_IDLE);
#endif
            printf("[JIELI][WIFI] sta worker MAC setup failed at get\n");
            if (s_wifi_event_cb != NULL) {
                s_wifi_event_cb(WFE_CONNECT_FAILED, NULL);
            }
            return;
        }

        set_mac_result = jieli_apply_wifi_mac(mac);
        if (set_mac_result != 0) {
#if defined(JIELI_SELECTED_CHIP_WL83)
            jieli_sta_set_phase(JL_STA_IDLE);
#endif
            printf("[JIELI][WIFI] sta worker MAC setup failed at set\n");
            if (s_wifi_event_cb != NULL) {
                s_wifi_event_cb(WFE_CONNECT_FAILED, NULL);
            }
            return;
        }

#if defined(JIELI_SELECTED_CHIP_WL83)
        /* Re-entering STA here stops the scan just started by wifi_on().
         * Only an already running radio needs an explicit mode transition. */
        if (!wifi_is_started) {
            return;
        }
#endif
        printf("[JIELI][WIFI][TRACE] stage=wifi_clear_scan_result_begin\n");
        wifi_clear_scan_result();
        printf("[JIELI][WIFI][TRACE] stage=wifi_clear_scan_result_done\n");
        printf("[JIELI][WIFI][TRACE] stage=wifi_set_best_ssid_begin\n");
        wifi_set_sta_connect_best_ssid(0);
        printf("[JIELI][WIFI][TRACE] stage=wifi_set_best_ssid_done\n");
        printf("[JIELI][WIFI][TRACE] stage=wifi_enter_sta_mode_begin\n");
#if defined(JIELI_SELECTED_CHIP_WL83)
        jieli_sta_set_phase(JL_STA_JOINING);
#endif
        result = wifi_enter_sta_mode(s_sta_ssid, s_sta_passwd);
        printf("[JIELI][WIFI][TRACE] stage=wifi_enter_sta_mode_done result:%d\n", result);
        printf("[JIELI][WIFI] station connect ssid_len:%u passwd_len:%u native_result:%d\n",
               (unsigned int)strlen(s_sta_ssid), (unsigned int)strlen(s_sta_passwd), result);
#if defined(JIELI_SELECTED_CHIP_WL83)
        /* A negative return can precede a successful asynchronous event.
         * Bound the wait without undoing an inline association. */
        if (result < 0) jieli_sta_assoc_timeout();
#endif
    }
}

static void jieli_wifi_worker(void *arg)
{
    jieli_sta_work_t work;

    (void)arg;
    for (;;) {
        /* Bounded poll. This was originally a workaround for tkl_queue_fetch()
         * treating a 0 timeout as "do not wait" on one SDK; the fetch path is
         * correct now, but the poll is kept so the worker's wakeup does not
         * depend on os_q_pend()'s vendor-specific blocking behaviour. */
        if (tkl_queue_fetch(s_sta_work_queue, &work, 100) == OPRT_OK) {
            printf("[JIELI][WIFI][TRACE] stage=queue_fetch_done\n");
            jieli_sta_connect_work(&work);
        }
#if defined(JIELI_SELECTED_CHIP_WL83)
        jieli_sta_join_poll();
#endif
    }
}

static OPERATE_RET jieli_wifi_worker_start(void)
{
    OPERATE_RET rt;

    if (s_sta_work_queue == NULL) {
        rt = tkl_queue_create_init(&s_sta_work_queue, sizeof(jieli_sta_work_t), JIELI_WIFI_WORK_QUEUE_LEN);
        if (rt != OPRT_OK) {
            return rt;
        }
    }
    if (s_sta_worker_thread == NULL) {
        rt = tkl_thread_create(&s_sta_worker_thread, "tuya_wifi_sta", 6144, 3, jieli_wifi_worker, NULL);
        if (rt != OPRT_OK) {
            return rt;
        }
        printf("[JIELI][WIFI] sta worker resident\n");
    }
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_station_connect(const int8_t *ssid, const int8_t *passwd)
{
    jieli_sta_work_t work = {0};
    OPERATE_RET rt;
    size_t ssid_len;
    size_t passwd_len;

    if (!ssid || !passwd) {
        return OPRT_INVALID_PARM;
    }
    if (s_sta_work_queue == NULL) {
        return OPRT_COM_ERROR;
    }

    ssid_len = strnlen((const char *)ssid, sizeof(work.ssid));
    passwd_len = strnlen((const char *)passwd, sizeof(work.passwd));
    if (ssid_len == 0 || ssid_len > WIFI_SSID_LEN || passwd_len > WIFI_PASSWD_LEN) {
        printf("[JIELI][WIFI] station connect rejected ssid_len:%u passwd_len:%u\n",
               (unsigned int)ssid_len, (unsigned int)passwd_len);
        return OPRT_INVALID_PARM;
    }
    memcpy(work.ssid, ssid, ssid_len);
    memcpy(work.passwd, passwd, passwd_len);

    s_wifi_mode = WWM_STATION;
    rt = tkl_queue_post(s_sta_work_queue, &work, 0);
    printf("[JIELI][WIFI] station connect queued ssid_len:%u passwd_len:%u rt:%d\n",
           (unsigned int)ssid_len, (unsigned int)passwd_len, rt);
    if (rt != OPRT_OK) {
        return rt;
    }
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_station_disconnect(void)
{
#if defined(JIELI_SELECTED_CHIP_WL83)
    jieli_sta_set_phase(JL_STA_IDLE);
#endif
    /* No-op, matching the ipc_ac7916a adapter. The netmgr connect path calls
     * this before every association while the module may still be powered
     * down (deferred start); driving the vendor wifi_off() sequence from the
     * caller's task against an unpowered module raised the AXI fault in the
     * FreeRTOS list code (2026-09-18 logs). A re-association simply issues a
     * fresh wifi_enter_sta_mode() from the worker. */
    s_wifi_mode = WWM_STATION;
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_station_get_conn_ap_rssi(int8_t *rssi)
{
    if (!rssi) {
        return OPRT_INVALID_PARM;
    }
    *rssi = wifi_get_rssi();
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_station_get_status(WF_STATION_STAT_E *stat)
{
    int sdk_state;

    if (!stat) {
        return OPRT_INVALID_PARM;
    }

    sdk_state = wifi_get_sta_connect_state();
#if defined(JIELI_SELECTED_CHIP_WL82)
    /*
     * AC79's wifi_sta_connect_state values: disconnect=0, success=1,
     * no-SSID=2, association-failed=3, association-timeout=4, DHCP=5.
     */
    switch (sdk_state) {
    case 1:
        *stat = WSS_CONN_SUCCESS;
        break;
    case 2:
        *stat = WSS_NO_AP_FOUND;
        break;
    case 3:
    case 4:
        *stat = WSS_CONN_FAIL;
        break;
    case 5:
        *stat = WSS_GOT_IP;
        break;
    default:
        *stat = WSS_IDLE;
        break;
    }
#elif defined(JIELI_SELECTED_CHIP_WL83)
    /*
     * AC792 adds CONNECTING before success: disconnect=0, connecting=1,
     * success=2, no-SSID=3, association-failed=4, association-timeout=5,
     * DHCP=6.
     */
    switch (sdk_state) {
    case 1:
        *stat = WSS_CONNECTING;
        break;
    case 2:
        *stat = WSS_CONN_SUCCESS;
        break;
    case 3:
        *stat = WSS_NO_AP_FOUND;
        break;
    case 4:
        *stat = WSS_CONN_FAIL;
        break;
    case 5:
        spin_lock(&s_assoc_lock);
        *stat = (s_assoc_phase == JL_STA_GRACE) ? WSS_CONNECTING : WSS_CONN_FAIL;
        spin_unlock(&s_assoc_lock);
        break;
    case 6:
        *stat = WSS_GOT_IP;
        break;
    case 7:
        *stat = WSS_DHCP_FAIL;
        break;
    default:
        *stat = WSS_IDLE;
        break;
    }
#else
#error "Jieli Wi-Fi status mapping requires a selected chip"
#endif
    return OPRT_OK;
}

OPERATE_RET tkl_wifi_send_mgnt(const uint8_t *buf, const uint32_t len)
{
    (void)buf;
    (void)len;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_wifi_register_recv_mgnt_callback(const BOOL_T enable, const WIFI_REV_MGNT_CB recv_cb)
{
    (void)enable;
    (void)recv_cb;
    return OPRT_NOT_SUPPORTED;
}

OPERATE_RET tkl_wifi_ioctl(WF_IOCTL_CMD_E cmd, void *args)
{
    if (cmd == WFI_CONNECT_CMD && args) {
        WF_IOCTL_CONN_T *conn = (WF_IOCTL_CONN_T *)args;
        return tkl_wifi_station_connect((const int8_t *)conn->ssid, (const int8_t *)conn->passwd);
    }
    return OPRT_NOT_SUPPORTED;
}
