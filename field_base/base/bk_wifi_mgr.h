#ifndef BK_WIFI_MGR_H
#define BK_WIFI_MGR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    BK_WIFI_MODE_IDLE   = 0,
    BK_WIFI_MODE_STA    = 1,
    BK_WIFI_MODE_SOFTAP = 2
};

typedef struct {
    uint8_t  mode;          /* IDLE / STA / SOFTAP */
    uint8_t  connected;     /* 1 if STA got IP or SoftAP active */
    int8_t   rssi;          /* dBm in STA mode */
    uint8_t  channel;
    char     ip[16];
    uint8_t  mac[6];
    char     ssid[33];
    uint32_t last_event;
} bk_wifi_status_t;

void bk_wifi_mgr_start(void);
void bk_wifi_mgr_poll(void);
void bk_wifi_mgr_get_status(bk_wifi_status_t *out);
int  bk_wifi_mgr_is_ready(void);
void bk_wifi_mgr_request_reconnect(void);

#ifdef __cplusplus
}
#endif

#endif /* BK_WIFI_MGR_H */
