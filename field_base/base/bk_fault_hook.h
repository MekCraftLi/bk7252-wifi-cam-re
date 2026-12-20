#ifndef BK_FAULT_HOOK_H
#define BK_FAULT_HOOK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BK_CRASH_MAGIC       0x48535243u /* "CRSH" */
#define BK_CRASH_VER         1u

enum {
    BK_EXC_UDEF  = 1,
    BK_EXC_PABT  = 2,
    BK_EXC_DABT  = 3
};

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t ver;
    uint16_t exc_type;
    uint32_t uptime_ms;
    uint16_t last_cmd;
    uint16_t reserved;
    uint32_t pc;
    uint32_t lr;
    uint32_t sp;
    uint32_t spsr;
    uint32_t r[13];
    uint32_t crc32;
} bk_crash_record_t;

void bk_fault_set_last_cmd(uint16_t cmd, uint32_t uptime_ms);
int  bk_fault_save(const bk_crash_record_t *rec);
int  bk_fault_load(bk_crash_record_t *rec);
int  bk_fault_clear(void);

#ifdef __cplusplus
}
#endif

#endif /* BK_FAULT_HOOK_H */
