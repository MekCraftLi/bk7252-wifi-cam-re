#ifndef BK_CONFIG_H
#define BK_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BK_CFG_MAGIC_0      0x43u /* 'C' */
#define BK_CFG_MAGIC_1      0x46u /* 'F' */
#define BK_CFG_MAGIC_2      0x47u /* 'G' */
#define BK_CFG_MAGIC_3      0x32u /* '2' */
#define BK_CFG_VERSION      2u

#define BK_CFG_SSID_MAX     32u
#define BK_CFG_PSK_MAX      64u
#define BK_CFG_DEVID_MAX    23u
#define BK_CFG_KEY_MAX      32u

/* Config keys for RPC CFG_GET / CFG_SET. */
enum {
    BK_CFG_KEY_UART_BAUD     = 0x01,
    BK_CFG_KEY_LOG_LEVEL     = 0x02,
    BK_CFG_KEY_UART_MIRROR   = 0x03,
    BK_CFG_KEY_AUTH_REQUIRED = 0x04,
    BK_CFG_KEY_RPC_PORT      = 0x05,
    BK_CFG_KEY_STA_TIMEOUT_S = 0x06,
    BK_CFG_KEY_STA_SSID      = 0x10,
    BK_CFG_KEY_STA_PSK       = 0x11, /* write-only via RPC */
    BK_CFG_KEY_SOFTAP_PSK    = 0x12, /* write-only via RPC */
    BK_CFG_KEY_DEVICE_ID     = 0x13,
    BK_CFG_KEY_AUTH_KEY      = 0x20  /* write-only via RPC */
};

typedef struct __attribute__((packed)) {
    uint8_t  magic[4];                       /* "CFG2" */
    uint16_t version;                        /* 2 */
    uint16_t reserved0;                      /* 0 */
    uint32_t seq;                            /* monotonic save counter */
    uint32_t uart_baud;                      /* default 115200 */
    uint16_t rpc_port;                       /* default 4242 */
    uint16_t sta_timeout_s;                  /* default 25 */
    uint8_t  log_level;                      /* 0..4 (default 3=INFO) */
    uint8_t  uart_mirror;                    /* 0=RPC silent, 1=mirror text */
    uint8_t  auth_required;                  /* 0..1 */
    uint8_t  auth_key_len;                   /* 0 or 16..32 */
    char     sta_ssid[BK_CFG_SSID_MAX + 1];  /* NUL-terminated */
    char     sta_psk[BK_CFG_PSK_MAX + 1];    /* NUL-terminated */
    char     softap_psk[BK_CFG_PSK_MAX + 1]; /* NUL-terminated (empty=open) */
    char     device_id[BK_CFG_DEVID_MAX + 1];
    uint8_t  auth_key[BK_CFG_KEY_MAX];
    uint8_t  pad[1];                         /* align before crc32 */
    uint32_t crc32;                          /* IEEE CRC-32 over preceding bytes */
} bk_config_t;

_Static_assert(sizeof(bk_config_t) <= 512, "bk_config_t must stay compact");

void bk_config_defaults(bk_config_t *cfg);
int  bk_config_validate(const bk_config_t *cfg);
int  bk_config_serialize(const bk_config_t *cfg, uint8_t *out, size_t cap, size_t *out_len);
int  bk_config_deserialize(const uint8_t *in, size_t len, bk_config_t *cfg);
int  bk_config_pick(const uint8_t *slot_a, size_t len_a,
                    const uint8_t *slot_b, size_t len_b,
                    bk_config_t *out, int *picked_slot);

/* Flash-backed A/B config manager (0x1F8000 / 0x1F9000). */
int  bk_config_load(void);
int  bk_config_save(void);
bk_config_t *bk_config_get(void);
int  bk_config_get_kv(uint8_t key, uint8_t *out, size_t cap, size_t *out_len);
int  bk_config_set_kv(uint8_t key, const uint8_t *val, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* BK_CONFIG_H */
