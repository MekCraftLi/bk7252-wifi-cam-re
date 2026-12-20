#ifndef BK_BOOT_GUARD_H
#define BK_BOOT_GUARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BK_BOOT_STATE_MAGIC     0x54534B42u /* "BKST" */
#define BK_BOOT_STATE_VER       1u
#define BK_SAFE_FAIL_THRESHOLD  3u

/* safe_mode_flags */
#define BK_SAFE_FLAG_GPIO12     (1u << 0)
#define BK_SAFE_FLAG_FAIL_CNT   (1u << 1)
#define BK_SAFE_FLAG_MANUAL     (1u << 2)
#define BK_SAFE_FLAG_CRASH      (1u << 3)

/* ota_state */
enum {
    BK_OTA_ST_IDLE            = 0,
    BK_OTA_ST_PENDING_CONFIRM = 1,
    BK_OTA_ST_CONFIRMED       = 2
};

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t ver;
    uint16_t fail_cnt;
    uint32_t last_reset_reason;
    uint32_t safe_mode_flags;
    uint32_t ota_state;
    char     pending_ver[24];
    uint32_t crc32;
} bk_boot_state_t;

int  bk_boot_guard_early_init(int gpio12_pressed, uint32_t reset_reason, int has_crash);
int  bk_boot_guard_is_safe_mode(void);
int  bk_boot_guard_confirm_healthy(void);
int  bk_boot_guard_set_ota_pending(const char *ver);
int  bk_boot_guard_save(void);
const bk_boot_state_t *bk_boot_guard_get_state(void);

#ifdef __cplusplus
}
#endif

#endif /* BK_BOOT_GUARD_H */
