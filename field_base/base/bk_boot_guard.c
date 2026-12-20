#include "bk_boot_guard.h"
#include "bk_flash_safe.h"
#include "bk_storage_layout.h"
#include "rpc_v1.h"
#include <stddef.h>
#include <string.h>

static bk_boot_state_t s_state;
static int s_safe_mode = 0;

static void state_defaults(bk_boot_state_t *st)
{
    memset(st, 0, sizeof(*st));
    st->magic = BK_BOOT_STATE_MAGIC;
    st->ver = BK_BOOT_STATE_VER;
    st->ota_state = BK_OTA_ST_IDLE;
}

static int state_valid(const bk_boot_state_t *st)
{
    uint32_t crc;
    if (st->magic != BK_BOOT_STATE_MAGIC || st->ver != BK_BOOT_STATE_VER)
        return 0;
    crc = rpc_crc32((const uint8_t *)st, offsetof(bk_boot_state_t, crc32));
    return crc == st->crc32;
}

int bk_boot_guard_save(void)
{
    s_state.magic = BK_BOOT_STATE_MAGIC;
    s_state.ver = BK_BOOT_STATE_VER;
    s_state.crc32 = rpc_crc32((const uint8_t *)&s_state,
                              offsetof(bk_boot_state_t, crc32));
    if (bk_flash_safe_erase_4k(BK_BOOT_STATE_ADDR) != 0)
        return -1;
    return bk_flash_safe_write(BK_BOOT_STATE_ADDR,
                               (const uint8_t *)&s_state, sizeof(s_state));
}

int bk_boot_guard_early_init(int gpio12_pressed, uint32_t reset_reason, int has_crash)
{
    bk_boot_state_t loaded;
    if (bk_flash_safe_read(BK_BOOT_STATE_ADDR, (uint8_t *)&loaded, sizeof(loaded)) == 0 &&
        state_valid(&loaded)) {
        s_state = loaded;
    } else {
        state_defaults(&s_state);
    }

    s_state.last_reset_reason = reset_reason;
    if (s_state.fail_cnt < 0xFFFFu)
        s_state.fail_cnt++;

    s_state.safe_mode_flags = 0u;
    if (gpio12_pressed)
        s_state.safe_mode_flags |= BK_SAFE_FLAG_GPIO12;
    if (s_state.fail_cnt >= BK_SAFE_FAIL_THRESHOLD)
        s_state.safe_mode_flags |= BK_SAFE_FLAG_FAIL_CNT;
    if (has_crash)
        s_state.safe_mode_flags |= BK_SAFE_FLAG_CRASH;

    s_safe_mode = (s_state.safe_mode_flags &
                   (BK_SAFE_FLAG_GPIO12 | BK_SAFE_FLAG_FAIL_CNT | BK_SAFE_FLAG_MANUAL)) ? 1 : 0;
    return bk_boot_guard_save();
}

int bk_boot_guard_is_safe_mode(void)
{
    return s_safe_mode;
}

int bk_boot_guard_confirm_healthy(void)
{
    int dirty = 0;
    if (s_state.fail_cnt != 0u) {
        s_state.fail_cnt = 0u;
        dirty = 1;
    }
    if (s_state.ota_state == BK_OTA_ST_PENDING_CONFIRM) {
        s_state.ota_state = BK_OTA_ST_CONFIRMED;
        dirty = 1;
    }
    return dirty ? bk_boot_guard_save() : 0;
}

int bk_boot_guard_set_ota_pending(const char *ver)
{
    size_t n = 0;
    memset(s_state.pending_ver, 0, sizeof(s_state.pending_ver));
    if (ver) {
        n = strlen(ver);
        if (n >= sizeof(s_state.pending_ver))
            n = sizeof(s_state.pending_ver) - 1u;
        memcpy(s_state.pending_ver, ver, n);
    }
    s_state.ota_state = BK_OTA_ST_PENDING_CONFIRM;
    s_state.fail_cnt = 0u;
    return bk_boot_guard_save();
}

const bk_boot_state_t *bk_boot_guard_get_state(void)
{
    return &s_state;
}
