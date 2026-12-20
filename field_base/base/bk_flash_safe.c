#include "bk_flash_safe.h"
#include "bk_storage_layout.h"

#ifdef BK_HOST_TEST
static const bk_flash_backend_t *s_backend = 0;

void bk_flash_safe_set_backend(const bk_flash_backend_t *backend)
{
    s_backend = backend;
}
#else
#include "include.h"
#include "BkDriverFlash.h"

extern int bk_flash_abs_addr_read(unsigned int off_set, unsigned char *outBuffer, unsigned int size);
extern int bk_flash_abs_addr_erase(unsigned int flashOffset, unsigned int size);
extern int bk_flash_abs_addr_write(unsigned int off_set, const unsigned char *inBuffer, unsigned int size, unsigned char eraseflag);

static int sdk_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    return (bk_flash_abs_addr_read(addr, buf, len) == 0) ? 0 : -2;
}

static int sdk_erase_4k(uint32_t addr)
{
    return (bk_flash_abs_addr_erase(addr, BK_FLASH_SECTOR_SIZE) == 0) ? 0 : -2;
}

static int sdk_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    return (bk_flash_abs_addr_write(addr, buf, len, 0) == 0) ? 0 : -2;
}

static const bk_flash_backend_t s_sdk_backend = {
    sdk_read, sdk_erase_4k, sdk_write
};
static const bk_flash_backend_t *s_backend = &s_sdk_backend;

void bk_flash_safe_set_backend(const bk_flash_backend_t *backend)
{
    s_backend = backend ? backend : &s_sdk_backend;
}
#endif

static int in_range(uint32_t addr, uint32_t len, uint32_t base, uint32_t end)
{
    if (len == 0u)
        return 0;
    if (addr < base || addr >= end)
        return 0;
    return len <= (end - addr);
}

int bk_flash_safe_write_allowed(uint32_t addr, uint32_t len)
{
    if (in_range(addr, len, BK_OTA_DL_BASE, BK_OTA_DL_END))
        return 1;
    if (in_range(addr, len, BK_META_BASE, BK_META_END))
        return 1;
    return 0;
}

int bk_flash_safe_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    if (!s_backend || !s_backend->read || !buf || len == 0u)
        return -1;
    if (!in_range(addr, len, 0u, BK_FLASH_TOTAL_SIZE))
        return -1;
    return s_backend->read(addr, buf, len);
}

int bk_flash_safe_erase_4k(uint32_t addr)
{
    if (!s_backend || !s_backend->erase_4k)
        return -1;
    if ((addr & (BK_FLASH_SECTOR_SIZE - 1u)) != 0u)
        return -1;
    if (!bk_flash_safe_write_allowed(addr, BK_FLASH_SECTOR_SIZE))
        return -3; /* Denied: protected region */
    return s_backend->erase_4k(addr);
}

int bk_flash_safe_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    if (!s_backend || !s_backend->write || !buf || len == 0u)
        return -1;
    if (!bk_flash_safe_write_allowed(addr, len))
        return -3; /* Denied: protected region */
    return s_backend->write(addr, buf, len);
}
