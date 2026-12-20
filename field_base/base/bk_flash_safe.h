#ifndef BK_FLASH_SAFE_H
#define BK_FLASH_SAFE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns 1 if [addr, addr+len) lies strictly within allowed write regions:
 * OTA download [0x132000, 0x1E0000) or metadata [0x1F8000, 0x1FC000). */
int bk_flash_safe_write_allowed(uint32_t addr, uint32_t len);

/* Guarded Flash operations. Return 0 on success, negative on error/denial. */
int bk_flash_safe_read(uint32_t addr, uint8_t *buf, uint32_t len);
int bk_flash_safe_erase_4k(uint32_t addr);
int bk_flash_safe_write(uint32_t addr, const uint8_t *buf, uint32_t len);

/* Backend hooks (implemented with SDK bk_flash_abs_addr_* on device, or
 * RAM array in host unit tests). */
typedef struct {
    int (*read)(uint32_t addr, uint8_t *buf, uint32_t len);
    int (*erase_4k)(uint32_t addr);
    int (*write)(uint32_t addr, const uint8_t *buf, uint32_t len);
} bk_flash_backend_t;

void bk_flash_safe_set_backend(const bk_flash_backend_t *backend);

#ifdef __cplusplus
}
#endif

#endif /* BK_FLASH_SAFE_H */
