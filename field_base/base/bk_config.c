#include "bk_config.h"
#include "bk_flash_safe.h"
#include "bk_storage_layout.h"
#include "rpc_v1.h"
#include <string.h>

#ifdef BK_HAS_LOCAL_WIFI_CFG
#include "local_wifi_cfg.h"
#endif

#ifndef BK_DEFAULT_STA_SSID
#define BK_DEFAULT_STA_SSID ""
#endif
#ifndef BK_DEFAULT_STA_PSK
#define BK_DEFAULT_STA_PSK ""
#endif
#ifndef BK_DEFAULT_SOFTAP_PSK
#define BK_DEFAULT_SOFTAP_PSK ""
#endif
#ifndef BK_DEFAULT_DEVICE_ID
#define BK_DEFAULT_DEVICE_ID "bkr1-001"
#endif
#ifndef BK_DEFAULT_UART_MIRROR
#define BK_DEFAULT_UART_MIRROR 1u
#endif
#ifndef BK_DEFAULT_AUTH_REQUIRED
#define BK_DEFAULT_AUTH_REQUIRED 0u
#endif

static bk_config_t s_cfg;
static int s_active_slot = -1;

static void copy_cstr(char *dst, size_t dst_cap, const char *src)
{
    size_t n;
    if (!dst || dst_cap == 0u)
        return;
    memset(dst, 0, dst_cap);
    if (!src)
        return;
    n = strlen(src);
    if (n >= dst_cap)
        n = dst_cap - 1u;
    memcpy(dst, src, n);
}

static int is_nul_terminated(const char *s, size_t cap)
{
    size_t i;
    for (i = 0; i < cap; i++)
        if (s[i] == '\0')
            return 1;
    return 0;
}

void bk_config_defaults(bk_config_t *cfg)
{
    if (!cfg)
        return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->magic[0] = BK_CFG_MAGIC_0;
    cfg->magic[1] = BK_CFG_MAGIC_1;
    cfg->magic[2] = BK_CFG_MAGIC_2;
    cfg->magic[3] = BK_CFG_MAGIC_3;
    cfg->version = BK_CFG_VERSION;
    cfg->reserved0 = 0u;
    cfg->seq = 0u;
    cfg->uart_baud = 115200u;
    cfg->rpc_port = 4242u;
    cfg->sta_timeout_s = 25u;
    cfg->log_level = 3u;
    cfg->uart_mirror = (uint8_t)BK_DEFAULT_UART_MIRROR;
    cfg->auth_required = (uint8_t)BK_DEFAULT_AUTH_REQUIRED;
    cfg->auth_key_len = 0u;
    copy_cstr(cfg->sta_ssid, sizeof(cfg->sta_ssid), BK_DEFAULT_STA_SSID);
    copy_cstr(cfg->sta_psk, sizeof(cfg->sta_psk), BK_DEFAULT_STA_PSK);
    copy_cstr(cfg->softap_psk, sizeof(cfg->softap_psk), BK_DEFAULT_SOFTAP_PSK);
    copy_cstr(cfg->device_id, sizeof(cfg->device_id), BK_DEFAULT_DEVICE_ID);
}

int bk_config_validate(const bk_config_t *cfg)
{
    if (!cfg)
        return -1;
    if (cfg->magic[0] != BK_CFG_MAGIC_0 || cfg->magic[1] != BK_CFG_MAGIC_1 ||
        cfg->magic[2] != BK_CFG_MAGIC_2 || cfg->magic[3] != BK_CFG_MAGIC_3)
        return -2;
    if (cfg->version != BK_CFG_VERSION || cfg->reserved0 != 0u)
        return -2;
    if (cfg->uart_baud < 9600u || cfg->uart_baud > 2000000u)
        return -3;
    if (cfg->rpc_port == 0u)
        return -3;
    if (cfg->sta_timeout_s < 5u || cfg->sta_timeout_s > 300u)
        return -3;
    if (cfg->log_level > 4u)
        return -3;
    if (cfg->uart_mirror > 1u)
        return -3;
    if (cfg->auth_required > 1u)
        return -3;
    if (!(cfg->auth_key_len == 0u ||
          (cfg->auth_key_len >= 16u && cfg->auth_key_len <= BK_CFG_KEY_MAX)))
        return -3;
    if (cfg->auth_required && cfg->auth_key_len == 0u)
        return -3;
    if (!is_nul_terminated(cfg->sta_ssid, sizeof(cfg->sta_ssid)) ||
        !is_nul_terminated(cfg->sta_psk, sizeof(cfg->sta_psk)) ||
        !is_nul_terminated(cfg->softap_psk, sizeof(cfg->softap_psk)) ||
        !is_nul_terminated(cfg->device_id, sizeof(cfg->device_id)))
        return -3;
    return 0;
}

int bk_config_serialize(const bk_config_t *cfg, uint8_t *out, size_t cap, size_t *out_len)
{
    bk_config_t tmp;
    int rc;
    size_t body_len = offsetof(bk_config_t, crc32);

    if (!cfg || !out || cap < sizeof(bk_config_t))
        return -1;
    rc = bk_config_validate(cfg);
    if (rc != 0)
        return rc;
    tmp = *cfg;
    tmp.pad[0] = 0u;
    tmp.crc32 = rpc_crc32((const uint8_t *)&tmp, body_len);
    memcpy(out, &tmp, sizeof(tmp));
    if (out_len)
        *out_len = sizeof(tmp);
    return 0;
}

int bk_config_deserialize(const uint8_t *in, size_t len, bk_config_t *cfg)
{
    bk_config_t tmp;
    uint32_t expected_crc;
    size_t body_len = offsetof(bk_config_t, crc32);

    if (!in || !cfg || len < sizeof(bk_config_t))
        return -1;
    memcpy(&tmp, in, sizeof(tmp));
    expected_crc = rpc_crc32((const uint8_t *)&tmp, body_len);
    if (expected_crc != tmp.crc32)
        return -4;
    if (bk_config_validate(&tmp) != 0)
        return -3;
    *cfg = tmp;
    return 0;
}

int bk_config_pick(const uint8_t *slot_a, size_t len_a,
                    const uint8_t *slot_b, size_t len_b,
                    bk_config_t *out, int *picked_slot)
{
    bk_config_t ca, cb;
    int ok_a, ok_b;

    if (!out || !picked_slot)
        return -1;
    ok_a = (bk_config_deserialize(slot_a, len_a, &ca) == 0);
    ok_b = (bk_config_deserialize(slot_b, len_b, &cb) == 0);
    if (!ok_a && !ok_b)
        return -5;
    if (ok_a && (!ok_b || (int32_t)(ca.seq - cb.seq) >= 0)) {
        *out = ca;
        *picked_slot = 0;
    } else {
        *out = cb;
        *picked_slot = 1;
    }
    return 0;
}

int bk_config_load(void)
{
    uint8_t buf_a[sizeof(bk_config_t)];
    uint8_t buf_b[sizeof(bk_config_t)];
    int ra, rb;

    ra = bk_flash_safe_read(BK_CFG_SLOT_A_ADDR, buf_a, sizeof(buf_a));
    rb = bk_flash_safe_read(BK_CFG_SLOT_B_ADDR, buf_b, sizeof(buf_b));
    if (ra == 0 && rb == 0 &&
        bk_config_pick(buf_a, sizeof(buf_a), buf_b, sizeof(buf_b),
                       &s_cfg, &s_active_slot) == 0) {
        return 0;
    }
    bk_config_defaults(&s_cfg);
    s_active_slot = -1;
    return 1; /* loaded defaults (no valid persisted config yet) */
}

int bk_config_save(void)
{
    uint8_t raw[sizeof(bk_config_t)];
    uint8_t verify[sizeof(bk_config_t)];
    uint32_t next_addr;
    int next_slot;
    size_t out_len = 0;
    int rc;

    next_slot = (s_active_slot == 0) ? 1 : 0;
    next_addr = (next_slot == 0) ? BK_CFG_SLOT_A_ADDR : BK_CFG_SLOT_B_ADDR;

    s_cfg.seq += 1u;
    rc = bk_config_serialize(&s_cfg, raw, sizeof(raw), &out_len);
    if (rc != 0) {
        s_cfg.seq -= 1u;
        return rc;
    }
    rc = bk_flash_safe_erase_4k(next_addr);
    if (rc != 0)
        return rc;
    rc = bk_flash_safe_write(next_addr, raw, (uint32_t)out_len);
    if (rc != 0)
        return rc;
    rc = bk_flash_safe_read(next_addr, verify, (uint32_t)out_len);
    if (rc != 0 || memcmp(raw, verify, out_len) != 0)
        return -6;
    s_active_slot = next_slot;
    return 0;
}

bk_config_t *bk_config_get(void)
{
    return &s_cfg;
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

int bk_config_get_kv(uint8_t key, uint8_t *out, size_t cap, size_t *out_len)
{
    size_t n;
    if (!out || !out_len)
        return -1;
    switch (key) {
    case BK_CFG_KEY_UART_BAUD:
        if (cap < 4u) return -2;
        memcpy(out, &s_cfg.uart_baud, 4u);
        *out_len = 4u;
        return 0;
    case BK_CFG_KEY_LOG_LEVEL:
        if (cap < 1u) return -2;
        out[0] = s_cfg.log_level;
        *out_len = 1u;
        return 0;
    case BK_CFG_KEY_UART_MIRROR:
        if (cap < 1u) return -2;
        out[0] = s_cfg.uart_mirror;
        *out_len = 1u;
        return 0;
    case BK_CFG_KEY_AUTH_REQUIRED:
        if (cap < 1u) return -2;
        out[0] = s_cfg.auth_required;
        *out_len = 1u;
        return 0;
    case BK_CFG_KEY_RPC_PORT:
        if (cap < 2u) return -2;
        memcpy(out, &s_cfg.rpc_port, 2u);
        *out_len = 2u;
        return 0;
    case BK_CFG_KEY_STA_TIMEOUT_S:
        if (cap < 2u) return -2;
        memcpy(out, &s_cfg.sta_timeout_s, 2u);
        *out_len = 2u;
        return 0;
    case BK_CFG_KEY_STA_SSID:
        n = strlen(s_cfg.sta_ssid);
        if (cap < n) return -2;
        memcpy(out, s_cfg.sta_ssid, n);
        *out_len = n;
        return 0;
    case BK_CFG_KEY_DEVICE_ID:
        n = strlen(s_cfg.device_id);
        if (cap < n) return -2;
        memcpy(out, s_cfg.device_id, n);
        *out_len = n;
        return 0;
    /* Write-only secrets: never echo back! */
    case BK_CFG_KEY_STA_PSK:
    case BK_CFG_KEY_SOFTAP_PSK:
    case BK_CFG_KEY_AUTH_KEY:
        return -4;
    default:
        return -3;
    }
}

int bk_config_set_kv(uint8_t key, const uint8_t *val, size_t len)
{
    bk_config_t next = s_cfg;
    if (len != 0u && !val)
        return -1;

    switch (key) {
    case BK_CFG_KEY_UART_BAUD:
        if (len != 4u) return -2;
        next.uart_baud = rd_le32(val);
        break;
    case BK_CFG_KEY_LOG_LEVEL:
        if (len != 1u) return -2;
        next.log_level = val[0];
        break;
    case BK_CFG_KEY_UART_MIRROR:
        if (len != 1u) return -2;
        next.uart_mirror = val[0];
        break;
    case BK_CFG_KEY_AUTH_REQUIRED:
        if (len != 1u) return -2;
        next.auth_required = val[0];
        break;
    case BK_CFG_KEY_RPC_PORT:
        if (len != 2u) return -2;
        next.rpc_port = rd_le16(val);
        break;
    case BK_CFG_KEY_STA_TIMEOUT_S:
        if (len != 2u) return -2;
        next.sta_timeout_s = rd_le16(val);
        break;
    case BK_CFG_KEY_STA_SSID:
        if (len > BK_CFG_SSID_MAX) return -2;
        memset(next.sta_ssid, 0, sizeof(next.sta_ssid));
        if (len) memcpy(next.sta_ssid, val, len);
        break;
    case BK_CFG_KEY_STA_PSK:
        if (len > BK_CFG_PSK_MAX) return -2;
        memset(next.sta_psk, 0, sizeof(next.sta_psk));
        if (len) memcpy(next.sta_psk, val, len);
        break;
    case BK_CFG_KEY_SOFTAP_PSK:
        if (len > BK_CFG_PSK_MAX || (len > 0u && len < 8u)) return -2;
        memset(next.softap_psk, 0, sizeof(next.softap_psk));
        if (len) memcpy(next.softap_psk, val, len);
        break;
    case BK_CFG_KEY_DEVICE_ID:
        if (len == 0u || len > BK_CFG_DEVID_MAX) return -2;
        memset(next.device_id, 0, sizeof(next.device_id));
        memcpy(next.device_id, val, len);
        break;
    case BK_CFG_KEY_AUTH_KEY:
        if (!(len == 0u || (len >= 16u && len <= BK_CFG_KEY_MAX))) return -2;
        memset(next.auth_key, 0, sizeof(next.auth_key));
        if (len) memcpy(next.auth_key, val, len);
        next.auth_key_len = (uint8_t)len;
        break;
    default:
        return -3;
    }

    if (bk_config_validate(&next) != 0)
        return -2;
    s_cfg = next;
    return 0;
}
