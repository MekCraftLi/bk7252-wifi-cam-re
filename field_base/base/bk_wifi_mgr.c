#include "bk_wifi_mgr.h"
#include "bk_config.h"
#include "bk_log_sink.h"
#include <stdio.h>
#include <string.h>

#include "include.h"
#include "rtos_pub.h"
#include "wlan_ui_pub.h"
#include "rw_msg_pub.h"
#include "param_config.h"

extern void wifi_get_mac_address(char *mac, u8 type);

static volatile uint8_t  s_sta_got_ip = 0;
static volatile uint8_t  s_sta_fail = 0;
static volatile uint32_t s_last_evt = 0;
static volatile uint8_t  s_reconnect_req = 0;

static uint8_t  s_mode = BK_WIFI_MODE_IDLE;
static uint32_t s_mode_start_ms = 0;
static uint32_t s_retry_count = 0;
static uint8_t  s_mac[6];
static char     s_active_ssid[33];

static int sta_has_ip_now(void)
{
    IPStatusTypedef ip;
    if (mhdr_get_station_status() == RW_EVT_STA_GOT_IP)
        return 1;
    memset(&ip, 0, sizeof(ip));
    if (bk_wlan_get_ip_status(&ip, BK_STATION) == kNoErr &&
        ip.ip[0] != '\0' && strcmp(ip.ip, "0.0.0.0") != 0)
        return 1;
    return 0;
}

static void wifi_event_cb(void *arg)
{
    rw_evt_type evt = RW_EVT_STA_IDLE;
    if (arg)
        evt = *(rw_evt_type *)arg;
    s_last_evt = (uint32_t)evt;
    if (evt == RW_EVT_STA_GOT_IP) {
        s_sta_got_ip = 1;
        s_sta_fail = 0;
    } else if (evt == RW_EVT_STA_PASSWORD_WRONG ||
               evt == RW_EVT_STA_NO_AP_FOUND ||
               evt == RW_EVT_STA_ASSOC_FAILED ||
               evt == RW_EVT_STA_AUTH_FAILED ||
               evt == RW_EVT_STA_DISASSOC ||
               evt == RW_EVT_STA_DEAUTH ||
               evt == RW_EVT_STA_BEACON_LOSE) {
        s_sta_got_ip = 0;
        s_sta_fail = 1;
    }
}

static void start_sta(const bk_config_t *cfg)
{
    network_InitTypeDef_st wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    wcfg.wifi_mode = BK_STATION;
    wcfg.dhcp_mode = DHCP_CLIENT;
    wcfg.wifi_retry_interval = 1000;
    strncpy(wcfg.wifi_ssid, cfg->sta_ssid, sizeof(wcfg.wifi_ssid) - 1);
    strncpy(wcfg.wifi_key, cfg->sta_psk, sizeof(wcfg.wifi_key) - 1);
#if CFG_STA_AUTO_RECONNECT
    wcfg.auto_reconnect_count = 0; /* keep trying while active */
#endif
    s_sta_got_ip = 0;
    s_sta_fail = 0;
    s_mode = BK_WIFI_MODE_STA;
    s_mode_start_ms = rtos_get_time();
    strncpy(s_active_ssid, cfg->sta_ssid, sizeof(s_active_ssid) - 1);
    s_active_ssid[32] = '\0';

    bk_log_sink_printf(BK_LOG_INFO, "[wifi] STA connect SSID=%s\r\n", s_active_ssid);
    bk_wlan_start_sta(&wcfg);
}

static void start_softap(const bk_config_t *cfg)
{
    network_InitTypeDef_st apcfg;
    char ap_ssid[33];

    memset(&apcfg, 0, sizeof(apcfg));
    snprintf(ap_ssid, sizeof(ap_ssid), "BKR1-%02X%02X", s_mac[4], s_mac[5]);
    apcfg.wifi_mode = BK_SOFT_AP;
    apcfg.dhcp_mode = DHCP_SERVER;
    strncpy(apcfg.wifi_ssid, ap_ssid, sizeof(apcfg.wifi_ssid) - 1);
    if (cfg->softap_psk[0] != '\0')
        strncpy(apcfg.wifi_key, cfg->softap_psk, sizeof(apcfg.wifi_key) - 1);
    strncpy(apcfg.local_ip_addr, "192.168.4.1", sizeof(apcfg.local_ip_addr) - 1);
    strncpy(apcfg.net_mask, "255.255.255.0", sizeof(apcfg.net_mask) - 1);
    strncpy(apcfg.gateway_ip_addr, "192.168.4.1", sizeof(apcfg.gateway_ip_addr) - 1);
    strncpy(apcfg.dns_server_ip_addr, "192.168.4.1", sizeof(apcfg.dns_server_ip_addr) - 1);

    s_mode = BK_WIFI_MODE_SOFTAP;
    s_mode_start_ms = rtos_get_time();
    strncpy(s_active_ssid, ap_ssid, sizeof(s_active_ssid) - 1);
    s_active_ssid[32] = '\0';

    bk_log_sink_printf(BK_LOG_WARN, "[wifi] Fallback SoftAP %s (192.168.4.1)\r\n", s_active_ssid);
    bk_wlan_start_ap(&apcfg);
}

void bk_wifi_mgr_start(void)
{
    bk_config_t *cfg = bk_config_get();
    memset(s_mac, 0, sizeof(s_mac));
    wifi_get_mac_address((char *)s_mac, CONFIG_ROLE_STA);
    bk_wlan_status_register_cb(wifi_event_cb);

    bk_log_sink_printf(BK_LOG_INFO, "[wifi] MAC tail=%02X:%02X\r\n", s_mac[4], s_mac[5]);

    if (cfg->sta_ssid[0] != '\0') {
        start_sta(cfg);
    } else {
        start_softap(cfg);
    }
}

void bk_wifi_mgr_request_reconnect(void)
{
    s_reconnect_req = 1;
}

void bk_wifi_mgr_poll(void)
{
    bk_config_t *cfg = bk_config_get();
    uint32_t now = rtos_get_time();

    if (s_reconnect_req) {
        s_reconnect_req = 0;
        s_retry_count = 0;
        bk_wlan_stop(BK_STATION);
        bk_wlan_stop(BK_SOFT_AP);
        rtos_delay_milliseconds(200);
        if (cfg->sta_ssid[0] != '\0')
            start_sta(cfg);
        else
            start_softap(cfg);
        return;
    }

    if (s_mode == BK_WIFI_MODE_STA) {
        uint32_t elapsed = now - s_mode_start_ms;
        if (sta_has_ip_now()) {
            s_sta_got_ip = 1;
            s_sta_fail = 0;
            return;
        }
        if (!s_sta_got_ip && elapsed >= (uint32_t)cfg->sta_timeout_s * 1000u) {
            s_retry_count++;
            bk_log_sink_printf(BK_LOG_WARN,
                               "[wifi] STA timeout (evt=%lu, retry=%lu) -> SoftAP\r\n",
                               (unsigned long)s_last_evt, (unsigned long)s_retry_count);
            bk_wlan_stop(BK_STATION);
            rtos_delay_milliseconds(200);
            start_softap(cfg);
        }
    }
}

int bk_wifi_mgr_is_ready(void)
{
    if (s_mode == BK_WIFI_MODE_STA)
        return (s_sta_got_ip || sta_has_ip_now()) ? 1 : 0;
    if (s_mode == BK_WIFI_MODE_SOFTAP)
        return 1;
    return 0;
}

void bk_wifi_mgr_get_status(bk_wifi_status_t *out)
{
    IPStatusTypedef ip;
    LinkStatusTypeDef ls;

    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->mode = s_mode;
    out->last_event = (uint32_t)mhdr_get_station_status();
    memcpy(out->mac, s_mac, 6);
    strncpy(out->ssid, s_active_ssid, sizeof(out->ssid) - 1);

    if (s_mode == BK_WIFI_MODE_STA) {
        out->connected = (s_sta_got_ip || sta_has_ip_now()) ? 1u : 0u;
        memset(&ip, 0, sizeof(ip));
        if (bk_wlan_get_ip_status(&ip, BK_STATION) == kNoErr)
            strncpy(out->ip, ip.ip, sizeof(out->ip) - 1);
        memset(&ls, 0, sizeof(ls));
        if (bk_wlan_get_link_status(&ls) == kNoErr && ls.conn_state) {
            out->rssi = (int8_t)ls.wifi_strength;
            out->channel = (uint8_t)ls.channel;
        }
    } else if (s_mode == BK_WIFI_MODE_SOFTAP) {
        out->connected = 1u;
        strncpy(out->ip, "192.168.4.1", sizeof(out->ip) - 1);
    }
}
