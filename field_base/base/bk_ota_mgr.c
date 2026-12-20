#include "bk_ota_mgr.h"
#include "bk_boot_guard.h"
#include "bk_flash_safe.h"
#include "bk_storage_layout.h"
#include "rpc_v1.h"
#include <string.h>

/* Reuse verified SHA-256 and IEEE CRC-32 primitives from bkr1_protocol. */
extern int bkr1_sha256(const uint8_t *data, size_t len, uint8_t out[32]);

static bk_ota_status_t s_ota;
static uint8_t s_hdr_buf[BK_RBL_HDR_SIZE];
static uint8_t s_hdr_mask[BK_RBL_HDR_SIZE]; /* 1 if byte written */
static uint32_t s_erased_end = 0;

/* Incremental IEEE CRC-32 for streaming Flash readback verification. */
static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    size_t i, b;
    for (i = 0; i < len; i++) {
        crc ^= data[i];
        for (b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return crc;
}

uint32_t bk_fnv1a_32(const uint8_t *data, size_t len)
{
    uint32_t h = 0x811C9DC5u;
    size_t i;
    for (i = 0; i < len; i++) {
        h ^= data[i];
        h *= 0x01000193u;
    }
    return h;
}

int bk_ota_validate_rbl_hdr(const uint8_t raw_hdr[BK_RBL_HDR_SIZE],
                            bk_rbl_hdr_t *out)
{
    bk_rbl_hdr_t h;
    uint32_t calc_crc;

    if (!raw_hdr)
        return -1;
    memcpy(&h, raw_hdr, sizeof(h));
    if (h.magic[0] != 'R' || h.magic[1] != 'B' || h.magic[2] != 'L' || h.magic[3] != '\0')
        return -2;
    calc_crc = rpc_crc32(raw_hdr, 0x5Cu);
    if (calc_crc != h.hdr_crc)
        return -3;
    /* Must pass stock bootloader ota_main (0x9a32): (algo & 0x0F) != 0.
     * In this minimal base, only gzip + plaintext+PKCS7 (0x0101) is accepted. */
    if (h.algo != BK_RBL_ALGO_GZIP_PLAIN)
        return -4;
    if (strncmp(h.part_name, "app", 16) != 0)
        return -5;
    if (h.size_raw == 0u || h.size_raw > BK_APP_LOGIC_MAX_SIZE)
        return -6;
    if (h.size_pkg == 0u || h.size_pkg > (BK_OTA_DL_SIZE - BK_RBL_HDR_SIZE))
        return -7;
    /* PKCS7 block alignment check (16-byte blocks for bootloader 0x60d0). */
    if ((h.size_pkg & 0x0Fu) != 0u)
        return -8;
    if (out)
        *out = h;
    return 0;
}

void bk_ota_init(void)
{
    memset(&s_ota, 0, sizeof(s_ota));
    memset(s_hdr_buf, 0xFF, sizeof(s_hdr_buf));
    memset(s_hdr_mask, 0, sizeof(s_hdr_mask));
    s_erased_end = 0;
}

int bk_ota_begin(uint32_t total_len, const uint8_t *sha256_opt)
{
    uint32_t aligned_len, addr;
    if (total_len <= BK_RBL_HDR_SIZE || total_len > BK_OTA_DL_SIZE) {
        s_ota.last_err = 1u;
        return RPC_ERR_OTA_TOO_LARGE;
    }

    bk_ota_init();
    aligned_len = (total_len + BK_FLASH_SECTOR_SIZE - 1u) & ~(BK_FLASH_SECTOR_SIZE - 1u);
    /* Erase only needed sectors in download partition; leave header unwritten in RAM. */
    for (addr = BK_OTA_DL_BASE; addr < BK_OTA_DL_BASE + aligned_len; addr += BK_FLASH_SECTOR_SIZE) {
        if (bk_flash_safe_erase_4k(addr) != 0) {
            s_ota.state = BK_OTA_ERROR;
            s_ota.last_err = 2u;
            return RPC_ERR_OTA_VERIFY;
        }
    }

    s_erased_end = BK_OTA_DL_BASE + aligned_len;
    s_ota.total_len = total_len;
    s_ota.state = BK_OTA_RECEIVING;
    if (sha256_opt) {
        memcpy(s_ota.expected_sha256, sha256_opt, 32u);
        s_ota.has_sha256 = 1u;
    }
    return RPC_OK;
}

int bk_ota_write_chunk(uint32_t offset, const uint8_t *data, uint16_t len)
{
    uint32_t cur_off = offset;
    const uint8_t *cur_ptr = data;
    uint32_t rem = len;

    if (s_ota.state != BK_OTA_RECEIVING)
        return RPC_ERR_BAD_ARG;
    if (!data || len == 0u)
        return RPC_ERR_BAD_ARG;
    if (offset >= s_ota.total_len || (uint32_t)len > (s_ota.total_len - offset))
        return RPC_ERR_BAD_LEN;

    /* Hold bytes [0..95] (RBL header) in RAM until atomic commit! */
    if (cur_off < BK_RBL_HDR_SIZE) {
        uint32_t hdr_take = BK_RBL_HDR_SIZE - cur_off;
        if (hdr_take > rem)
            hdr_take = rem;
        memcpy(s_hdr_buf + cur_off, cur_ptr, hdr_take);
        memset(s_hdr_mask + cur_off, 1, hdr_take);
        cur_off += hdr_take;
        cur_ptr += hdr_take;
        rem -= hdr_take;
    }

    /* Write payload bytes [96..] straight to raw download partition. */
    if (rem > 0u) {
        uint32_t dst = BK_OTA_DL_BASE + cur_off;
        if (dst + rem > s_erased_end)
            return RPC_ERR_OTA_TOO_LARGE;
        if (bk_flash_safe_write(dst, cur_ptr, rem) != 0) {
            s_ota.state = BK_OTA_ERROR;
            s_ota.last_err = 3u;
            return RPC_ERR_OTA_VERIFY;
        }
    }

    if (offset + len > s_ota.bytes_written)
        s_ota.bytes_written = offset + len;
    return RPC_OK;
}

int bk_ota_commit(char out_ver[24])
{
    bk_rbl_hdr_t hdr;
    uint8_t chunk[256];
    uint32_t i, remaining, pos, crc;
    uint8_t verify_hdr[BK_RBL_HDR_SIZE];

    if (s_ota.state != BK_OTA_RECEIVING)
        return RPC_ERR_BAD_ARG;
    for (i = 0; i < BK_RBL_HDR_SIZE; i++) {
        if (!s_hdr_mask[i]) {
            s_ota.last_err = 4u;
            return RPC_ERR_OTA_VERIFY;
        }
    }
    if (bk_ota_validate_rbl_hdr(s_hdr_buf, &hdr) != 0) {
        s_ota.last_err = 5u;
        return RPC_ERR_OTA_VERIFY;
    }
    if (BK_RBL_HDR_SIZE + hdr.size_pkg != s_ota.total_len ||
        s_ota.bytes_written < s_ota.total_len) {
        s_ota.last_err = 6u;
        return RPC_ERR_OTA_VERIFY;
    }

    /* Stream-verify pkg_crc (IEEE CRC-32) over Flash payload [0x60 .. 0x60+size_pkg). */
    crc = 0xFFFFFFFFu;
    pos = 0u;
    remaining = hdr.size_pkg;
    while (remaining > 0u) {
        uint32_t step = (remaining > sizeof(chunk)) ? (uint32_t)sizeof(chunk) : remaining;
        if (bk_flash_safe_read(BK_OTA_DL_BASE + BK_RBL_HDR_SIZE + pos, chunk, step) != 0) {
            s_ota.last_err = 7u;
            return RPC_ERR_OTA_VERIFY;
        }
        crc = crc32_update(crc, chunk, step);
        pos += step;
        remaining -= step;
    }
    crc ^= 0xFFFFFFFFu;
    if (crc != hdr.pkg_crc) {
        s_ota.state = BK_OTA_ERROR;
        s_ota.last_err = 8u;
        return RPC_ERR_OTA_VERIFY;
    }

    /* Atomic activation: write 96 B RBL header LAST and verify readback. */
    if (bk_flash_safe_write(BK_OTA_DL_BASE, s_hdr_buf, BK_RBL_HDR_SIZE) != 0) {
        s_ota.state = BK_OTA_ERROR;
        s_ota.last_err = 9u;
        return RPC_ERR_OTA_VERIFY;
    }
    if (bk_flash_safe_read(BK_OTA_DL_BASE, verify_hdr, BK_RBL_HDR_SIZE) != 0 ||
        memcmp(verify_hdr, s_hdr_buf, BK_RBL_HDR_SIZE) != 0) {
        s_ota.state = BK_OTA_ERROR;
        s_ota.last_err = 10u;
        return RPC_ERR_OTA_VERIFY;
    }

    memcpy(s_ota.pending_ver, hdr.fw_ver, 24u);
    s_ota.pending_ver[23] = '\0';
    if (out_ver) {
        memcpy(out_ver, s_ota.pending_ver, 24u);
    }
    s_ota.state = BK_OTA_VERIFIED;
    s_ota.last_err = 0u;
    (void)bk_boot_guard_set_ota_pending(s_ota.pending_ver);
    return RPC_OK;
}

int bk_ota_abort(void)
{
    /* Ensure download header sector cannot trigger bootloader upgrade. */
    if (s_erased_end >= BK_OTA_DL_BASE + BK_FLASH_SECTOR_SIZE) {
        (void)bk_flash_safe_erase_4k(BK_OTA_DL_BASE);
    }
    bk_ota_init();
    return RPC_OK;
}

void bk_ota_get_status(bk_ota_status_t *out)
{
    if (out)
        *out = s_ota;
}
