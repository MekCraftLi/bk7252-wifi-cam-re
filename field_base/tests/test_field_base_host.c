#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bk_boot_guard.h"
#include "bk_config.h"
#include "bk_fault_hook.h"
#include "bk_flash_safe.h"
#include "bk_log_sink.h"
#include "bk_ota_mgr.h"
#include "bk_storage_layout.h"
#include "rpc_dispatch.h"
#include "rpc_stream_rx.h"
#include "rpc_v1.h"

/* Minimal standalone IEEE CRC-32 & stub HMAC for host test (matches bkr1_protocol). */
uint32_t bkr1_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i, b;
    for (i = 0; i < len; i++) {
        crc ^= data[i];
        for (b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

int bkr1_hmac_sha256_parts(const uint8_t *key, size_t key_len,
                           const uint8_t *a, size_t alen,
                           const uint8_t *b, size_t blen,
                           uint8_t out[32])
{
    (void)key; (void)key_len; (void)a; (void)alen; (void)b; (void)blen;
    memset(out, 0xAB, 32);
    return 0;
}

int bkr1_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    (void)data; (void)len;
    memset(out, 0xCD, 32);
    return 0;
}

static uint8_t s_flash[BK_FLASH_TOTAL_SIZE];

static int mock_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    memcpy(buf, s_flash + addr, len);
    return 0;
}

static int mock_erase(uint32_t addr)
{
    memset(s_flash + addr, 0xFF, BK_FLASH_SECTOR_SIZE);
    return 0;
}

static int mock_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    uint32_t i;
    for (i = 0; i < len; i++)
        s_flash[addr + i] &= buf[i]; /* model NOR 1->0 semantics! */
    return 0;
}

static const bk_flash_backend_t s_mock_backend = { mock_read, mock_erase, mock_write };

static void test_flash_safe(void)
{
    uint8_t tmp[16] = {0};
    assert(bk_flash_safe_write_allowed(0x000000, 16) == 0);
    assert(bk_flash_safe_write_allowed(0x011000, 16) == 0);
    assert(bk_flash_safe_write_allowed(0x1E0000, 16) == 0);
    assert(bk_flash_safe_write_allowed(0x1FE000, 16) == 0);
    assert(bk_flash_safe_write_allowed(BK_OTA_DL_BASE, BK_OTA_DL_SIZE) == 1);
    assert(bk_flash_safe_write_allowed(BK_OTA_DL_BASE, BK_OTA_DL_SIZE + 1) == 0);
    assert(bk_flash_safe_write_allowed(BK_META_BASE, 4 * BK_FLASH_SECTOR_SIZE) == 1);
    assert(bk_flash_safe_erase_4k(0x000000) < 0);
    assert(bk_flash_safe_erase_4k(0x1E0000) < 0);
    assert(bk_flash_safe_erase_4k(0x1FE000) < 0);
    assert(bk_flash_safe_write(0x1E0000, tmp, 4) < 0);
    printf("[OK] flash_safe\n");
}

static void test_config(void)
{
    bk_config_t cfg, out;
    uint8_t a[sizeof(bk_config_t)], b[sizeof(bk_config_t)];
    size_t la = 0, lb = 0;
    int picked = -1;

    memset(s_flash, 0xFF, sizeof(s_flash));
    assert(bk_config_load() == 1); /* defaults */

    bk_config_defaults(&cfg);
    cfg.auth_required = 2; /* invalid! */
    assert(bk_config_serialize(&cfg, a, sizeof(a), &la) < 0);

    bk_config_defaults(&cfg);
    cfg.seq = 10;
    assert(bk_config_serialize(&cfg, a, sizeof(a), &la) == 0);
    cfg.seq = 11;
    assert(bk_config_serialize(&cfg, b, sizeof(b), &lb) == 0);
    assert(bk_config_pick(a, la, b, lb, &out, &picked) == 0 && picked == 1 && out.seq == 11);
    b[50] ^= 0xFF; /* corrupt slot B */
    assert(bk_config_pick(a, la, b, lb, &out, &picked) == 0 && picked == 0 && out.seq == 10);

    assert(bk_config_set_kv(BK_CFG_KEY_STA_SSID, (const uint8_t *)"TestAP", 6) == 0);
    assert(bk_config_set_kv(BK_CFG_KEY_STA_PSK, (const uint8_t *)"secret123", 9) == 0);
    assert(bk_config_save() == 0);
    assert(bk_config_load() == 0);
    assert(strcmp(bk_config_get()->sta_ssid, "TestAP") == 0);
    /* secret PSK must not be readable via get_kv */
    assert(bk_config_get_kv(BK_CFG_KEY_STA_PSK, a, sizeof(a), &la) == -4);
    printf("[OK] config CFG2 A/B & validation\n");
}

static void test_boot_guard_and_fault(void)
{
    bk_crash_record_t rec, loaded;
    memset(s_flash, 0xFF, sizeof(s_flash));
    assert(bk_boot_guard_early_init(0, 1, 0) == 0);
    assert(bk_boot_guard_is_safe_mode() == 0 && bk_boot_guard_get_state()->fail_cnt == 1);
    assert(bk_boot_guard_early_init(0, 1, 0) == 0);
    assert(bk_boot_guard_is_safe_mode() == 0 && bk_boot_guard_get_state()->fail_cnt == 2);
    assert(bk_boot_guard_early_init(0, 1, 0) == 0);
    assert(bk_boot_guard_is_safe_mode() == 1 && bk_boot_guard_get_state()->fail_cnt == 3);
    assert(bk_boot_guard_confirm_healthy() == 0);
    assert(bk_boot_guard_get_state()->fail_cnt == 0);
    assert(bk_boot_guard_early_init(1, 0, 0) == 0);
    assert(bk_boot_guard_is_safe_mode() == 1);

    memset(&rec, 0, sizeof(rec));
    rec.exc_type = BK_EXC_DABT;
    rec.pc = 0x00012345u;
    rec.last_cmd = RPC_CMD_PING;
    assert(bk_fault_save(&rec) == 0);
    assert(bk_fault_load(&loaded) == 0 && loaded.pc == 0x00012345u && loaded.last_cmd == RPC_CMD_PING);
    assert(bk_fault_clear() == 0);
    assert(bk_fault_load(&loaded) == 1);
    printf("[OK] boot_guard & fault_hook\n");
}

static void test_log_ring(void)
{
    uint8_t out[64];
    uint32_t total = 0;
    size_t i, n;
    bk_log_sink_init(BK_LOG_INFO, 0);
    bk_log_sink_write(BK_LOG_DEBUG, "skip", 4);
    assert(bk_log_sink_dropped() == 1);
    bk_log_sink_write(BK_LOG_INFO, "hello ", 6);
    bk_log_sink_write(BK_LOG_INFO, "world", 5);
    n = bk_log_sink_read(0, out, sizeof(out), &total);
    assert(n == 11 && total == 11 && memcmp(out, "hello world", 11) == 0);
    /* Force wrap-around */
    for (i = 0; i < 300; i++)
        bk_log_sink_write(BK_LOG_INFO, "0123456789ABCDEF0123456789ABCDEF", 32);
    n = bk_log_sink_read(BK_LOG_RING_SIZE - 8, out, sizeof(out), &total);
    assert(total == BK_LOG_RING_SIZE && n == 8 && memcmp(out, "89ABCDEF", 8) == 0);
    printf("[OK] log_sink ring\n");
}

static void test_stream_rx(void)
{
    rpc_stream_rx_t rx;
    rpc_frame_view_t v;
    uint8_t f1[32], f2[32], combo[128], out[RPC_MAX_FRAME_SIZE];
    size_t l1 = 0, l2 = 0, pos = 0, got = 0, i;

    assert(rpc_frame_encode(RPC_TYPE_REQ, RPC_CMD_PING, 0, 7, NULL, 0, NULL, 0, 0, f1, sizeof(f1), &l1) == 0);
    assert(rpc_frame_encode(RPC_TYPE_REQ, RPC_CMD_SYS_INFO, 0, 8, NULL, 0, NULL, 0, 0, f2, sizeof(f2), &l2) == 0);
    /* garbage + bad-magic + f1 + corrupted byte + f2 */
    memcpy(combo, "JUNK\x42\x00", 6); pos = 6;
    memcpy(combo + pos, f1, l1); pos += l1;
    combo[pos++] = 0x42;
    memcpy(combo + pos, f2, l2); pos += l2;

    rpc_stream_rx_init(&rx);
    for (i = 0; i < pos; i++) {
        size_t used = 0;
        if (rpc_stream_rx_feed(&rx, combo + i, 1, &used, &v, out, sizeof(out)) == 1) {
            got++;
            if (got == 1) assert(v.cmd == RPC_CMD_PING && v.seq == 7);
            if (got == 2) assert(v.cmd == RPC_CMD_SYS_INFO && v.seq == 8);
        }
        assert(used == 1);
    }
    assert(got == 2);
    printf("[OK] rpc_stream_rx resync\n");
}

static void test_ota_with_real_rbl(const char *rbl_path)
{
    FILE *f = fopen(rbl_path, "rb");
    uint8_t *buf;
    long sz;
    uint32_t off = 0;
    char ver[24];
    int i;
    bk_rbl_hdr_t bad;

    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = malloc((size_t)sz);
    assert(buf && fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);

    /* Reject algo=0x0100 */
    memcpy(&bad, buf, 96);
    bad.algo = 0x0100;
    bad.hdr_crc = bkr1_crc32((const uint8_t *)&bad, 0x5C);
    assert(bk_ota_validate_rbl_hdr((const uint8_t *)&bad, NULL) < 0);

    /* Reject oversize */
    assert(bk_ota_begin(BK_OTA_DL_SIZE + 1, NULL) == RPC_ERR_OTA_TOO_LARGE);

    memset(s_flash, 0xFF, sizeof(s_flash));
    assert(bk_ota_begin((uint32_t)sz, NULL) == RPC_OK);
    while (off < (uint32_t)sz) {
        uint16_t step = ((uint32_t)sz - off > 512) ? 512 : (uint16_t)((uint32_t)sz - off);
        assert(bk_ota_write_chunk(off, buf + off, step) == RPC_OK);
        off += step;
    }
    /* CRITICAL: RBL header MUST still be 0xFF in Flash BEFORE commit! */
    for (i = 0; i < 96; i++)
        assert(s_flash[BK_OTA_DL_BASE + i] == 0xFF);

    assert(bk_ota_commit(ver) == RPC_OK);
    assert(memcmp(s_flash + BK_OTA_DL_BASE, buf, (size_t)sz) == 0);
    assert(bk_boot_guard_get_state()->ota_state == BK_OTA_ST_PENDING_CONFIRM);

    /* Abort test must erase header */
    assert(bk_ota_begin((uint32_t)sz, NULL) == RPC_OK);
    assert(bk_ota_write_chunk(0, buf, 96) == RPC_OK);
    assert(bk_ota_abort() == RPC_OK);
    assert(s_flash[BK_OTA_DL_BASE] == 0xFF);
    free(buf);
    printf("[OK] ota_mgr end-to-end (%ld B, header deferred until commit, ver=%s)\n", sz, ver);
}

int main(int argc, char **argv)
{
    bk_flash_safe_set_backend(&s_mock_backend);
    test_flash_safe();
    test_config();
    test_boot_guard_and_fault();
    test_log_ring();
    test_stream_rx();
    if (argc >= 2)
        test_ota_with_real_rbl(argv[1]);
    printf("ALL HOST TESTS PASSED!\n");
    return 0;
}
