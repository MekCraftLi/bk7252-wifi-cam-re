#ifndef BK_OTA_MGR_H
#define BK_OTA_MGR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Stock bootloader (RT-Thread OTA V0.2.8-beken) RBL header (96 B LE). */
#define BK_RBL_HDR_SIZE           96u
#define BK_RBL_ALGO_GZIP_PLAIN    0x0101u /* gzip (0x0100) + bit0=1 (pass !0 gate, skip AES) */

enum {
    BK_OTA_IDLE          = 0,
    BK_OTA_RECEIVING     = 1,
    BK_OTA_VERIFIED      = 2,
    BK_OTA_ERROR         = 3
};

typedef struct __attribute__((packed)) {
    uint8_t  magic[4];      /* "RBL\0" */
    uint16_t algo;          /* 0x0101 */
    uint16_t pad;           /* 0x0000 */
    uint32_t timestamp;
    char     part_name[16]; /* "app" */
    char     fw_ver[24];
    char     prod_code[24];
    uint32_t pkg_crc;       /* IEEE CRC-32 of [0x60 .. 0x60 + size_pkg) */
    uint32_t hash;          /* FNV1a-32 of decompressed raw app */
    uint32_t size_raw;      /* 1 .. 0x110000 */
    uint32_t size_pkg;      /* 1 .. 0x0AE000 - 96 */
    uint32_t hdr_crc;       /* IEEE CRC-32 of [0x00 .. 0x5B] */
} bk_rbl_hdr_t;

_Static_assert(sizeof(bk_rbl_hdr_t) == 96, "RBL header must be 96 bytes");

typedef struct {
    uint8_t  state;
    uint8_t  has_sha256;
    uint32_t total_len;
    uint32_t bytes_written;
    uint32_t last_err;
    uint8_t  expected_sha256[32];
    char     pending_ver[24];
} bk_ota_status_t;

uint32_t bk_fnv1a_32(const uint8_t *data, size_t len);
int      bk_ota_validate_rbl_hdr(const uint8_t raw_hdr[BK_RBL_HDR_SIZE],
                                 bk_rbl_hdr_t *out);

void     bk_ota_init(void);
int      bk_ota_begin(uint32_t total_len, const uint8_t *sha256_opt);
int      bk_ota_write_chunk(uint32_t offset, const uint8_t *data, uint16_t len);
int      bk_ota_commit(char out_ver[24]);
int      bk_ota_abort(void);
void     bk_ota_get_status(bk_ota_status_t *out);

#ifdef __cplusplus
}
#endif

#endif /* BK_OTA_MGR_H */
