#include "drivers/wifi_driver.hpp"

#include <cstdio>
#include <cstring>

#ifndef BK_HOST_TEST
extern "C" {
#include "include.h"
#include "rtos_pub.h"
#include "wlan_ui_pub.h"
#include "rw_msg_pub.h"
#include "param_config.h"
extern void wifi_get_mac_address(char* mac, u8 type);
}
#endif

namespace bk::drivers {

static volatile uint8_t s_sta_got_ip = 0;
static volatile uint8_t s_sta_fail = 0;
static uint8_t s_mode = 0;
static uint32_t s_mode_start_ms = 0;
static uint8_t s_mac[6] = {};
static char s_active_ssid[33] = {};
static bool s_ps_desired = false;
static bool s_ps_active = false;

#ifndef BK_HOST_TEST
static bool sta_has_ip_now() {
    if (mhdr_get_station_status() == RW_EVT_STA_GOT_IP) return true;
    IPStatusTypedef ip{};
    if (bk_wlan_get_ip_status(&ip, BK_STATION) == kNoErr && ip.ip[0] != '\0' &&
        std::strcmp(ip.ip, "0.0.0.0") != 0) {
        return true;
    }
    return false;
}

static void wifi_event_cb(void* arg) {
    rw_evt_type evt = RW_EVT_STA_IDLE;
    if (arg) evt = *reinterpret_cast<rw_evt_type*>(arg);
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

static void start_sta(const core::DeviceConfig& cfg) {
    network_InitTypeDef_st wcfg{};
    wcfg.wifi_mode = BK_STATION;
    wcfg.dhcp_mode = DHCP_CLIENT;
    wcfg.wifi_retry_interval = 1000;
    std::strncpy(wcfg.wifi_ssid, cfg.sta_ssid, sizeof(wcfg.wifi_ssid) - 1);
    std::strncpy(wcfg.wifi_key, cfg.sta_psk, sizeof(wcfg.wifi_key) - 1);
#if CFG_STA_AUTO_RECONNECT
    wcfg.auto_reconnect_count = 0;
#endif
    s_sta_got_ip = 0;
    s_sta_fail = 0;
    s_mode = 1;
    s_mode_start_ms = rtos_get_time();
    std::strncpy(s_active_ssid, cfg.sta_ssid, sizeof(s_active_ssid) - 1);
    s_active_ssid[32] = '\0';
    bk_wlan_start_sta(&wcfg);
}

static void start_softap(const core::DeviceConfig& cfg) {
    network_InitTypeDef_st apcfg{};
    char ap_ssid[33];
    std::snprintf(ap_ssid, sizeof(ap_ssid), "BKR1-%02X%02X", s_mac[4], s_mac[5]);
    apcfg.wifi_mode = BK_SOFT_AP;
    apcfg.dhcp_mode = DHCP_SERVER;
    std::strncpy(apcfg.wifi_ssid, ap_ssid, sizeof(apcfg.wifi_ssid) - 1);
    if (cfg.softap_psk[0] != '\0') {
        std::strncpy(apcfg.wifi_key, cfg.softap_psk, sizeof(apcfg.wifi_key) - 1);
    }
    std::strncpy(apcfg.local_ip_addr, "192.168.4.1", sizeof(apcfg.local_ip_addr) - 1);
    std::strncpy(apcfg.net_mask, "255.255.255.0", sizeof(apcfg.net_mask) - 1);
    std::strncpy(apcfg.gateway_ip_addr, "192.168.4.1", sizeof(apcfg.gateway_ip_addr) - 1);
    std::strncpy(apcfg.dns_server_ip_addr, "192.168.4.1", sizeof(apcfg.dns_server_ip_addr) - 1);
    s_mode = 2;
    s_mode_start_ms = rtos_get_time();
    std::strncpy(s_active_ssid, ap_ssid, sizeof(s_active_ssid) - 1);
    s_active_ssid[32] = '\0';
    bk_wlan_start_ap(&apcfg);
}
#endif

void WifiDriver::start(const core::DeviceConfig& cfg) {
#ifndef BK_HOST_TEST
    std::memset(s_mac, 0, sizeof(s_mac));
    wifi_get_mac_address(reinterpret_cast<char*>(s_mac), CONFIG_ROLE_STA);
    bk_wlan_status_register_cb(wifi_event_cb);
    if (cfg.sta_ssid[0] != '\0') {
        start_sta(cfg);
    } else {
        start_softap(cfg);
    }
#else
    (void)cfg;
#endif
}

void WifiDriver::stop() {
#ifndef BK_HOST_TEST
    if (s_mode == 1) {
        bk_wlan_stop(BK_STATION);
    } else if (s_mode == 2) {
        bk_wlan_stop(BK_SOFT_AP);
    }
    s_mode = 0;
    s_sta_got_ip = 0;
    s_sta_fail = 0;
    s_ps_active = false;
#endif
}

void WifiDriver::poll(const core::DeviceConfig& cfg,
                      bool allow_softap_fallback) {
#ifndef BK_HOST_TEST
    if (s_mode == 1) {
        if (sta_has_ip_now()) {
            s_sta_got_ip = 1;
            s_sta_fail = 0;
            if (s_ps_desired && !s_ps_active) {
                /*
                 * Intentionally keep MCU/DTIM power-save disabled while Wi-Fi
                 * is active: SDK dtim_rf_ps interacts with BLE PS and stalls
                 * TCP/UDP RPC. Low-power sleep runs only with Wi-Fi stopped.
                 */
                s_ps_active = false;
            }
        } else {
            s_ps_active = false;
            if (allow_softap_fallback &&
                (rtos_get_time() - s_mode_start_ms > 30000u) &&
                (s_sta_fail || cfg.sta_ssid[0] == '\0' ||
                 (rtos_get_time() - s_mode_start_ms > 35000u))) {
                start_softap(cfg);
            }
        }
    }
#else
    (void)cfg;
    (void)allow_softap_fallback;
#endif
}

void WifiDriver::set_power_save(bool enable) {
    s_ps_desired = enable;
    /* MCU/DTIM power-save disabled while BLE is stubbed out. */
    s_ps_active = false;
}

bool WifiDriver::power_save_enabled() const {
    return s_ps_active;
}

void WifiDriver::get_status(WifiStatus& out) const {
    out = WifiStatus{};
    out.mode = s_mode;
    std::memcpy(out.mac, s_mac, 6);
    std::strncpy(out.ssid, s_active_ssid, sizeof(out.ssid) - 1);
#ifndef BK_HOST_TEST
    IPStatusTypedef ip{};
    if (s_mode == 1) {
        out.connected = sta_has_ip_now() ? 1 : 0;
        if (bk_wlan_get_ip_status(&ip, BK_STATION) == kNoErr) {
            std::strncpy(out.ip, ip.ip, sizeof(out.ip) - 1);
        }
        LinkStatusTypeDef ls{};
        if (bk_wlan_get_link_status(&ls) == kNoErr) {
            out.rssi = static_cast<int8_t>(ls.wifi_strength);
        }
    } else if (s_mode == 2) {
        out.connected = 1;
        std::strncpy(out.ip, "192.168.4.1", sizeof(out.ip) - 1);
    }
#endif
}

bool WifiDriver::is_ready() const {
#ifndef BK_HOST_TEST
    if (s_mode == 1) return sta_has_ip_now();
    return s_mode == 2;
#else
    return false;
#endif
}

bool WifiDriver::is_started() const {
    return s_mode != 0;
}

}  // namespace bk::drivers
