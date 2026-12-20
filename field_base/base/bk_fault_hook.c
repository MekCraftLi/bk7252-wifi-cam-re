#include "bk_fault_hook.h"
#include "bk_flash_safe.h"
#include "bk_storage_layout.h"
#include "rpc_v1.h"
#include <stddef.h>
#include <string.h>

static volatile uint16_t s_last_cmd = 0;
static volatile uint32_t s_last_uptime_ms = 0;

void bk_fault_set_last_cmd(uint16_t cmd, uint32_t uptime_ms)
{
    s_last_cmd = cmd;
    s_last_uptime_ms = uptime_ms;
}

static int crash_valid(const bk_crash_record_t *rec)
{
    uint32_t crc;
    if (rec->magic != BK_CRASH_MAGIC || rec->ver != BK_CRASH_VER)
        return 0;
    crc = rpc_crc32((const uint8_t *)rec, offsetof(bk_crash_record_t, crc32));
    return crc == rec->crc32;
}

int bk_fault_save(const bk_crash_record_t *rec)
{
    bk_crash_record_t tmp;
    if (!rec)
        return -1;
    tmp = *rec;
    tmp.magic = BK_CRASH_MAGIC;
    tmp.ver = BK_CRASH_VER;
    tmp.crc32 = rpc_crc32((const uint8_t *)&tmp, offsetof(bk_crash_record_t, crc32));
    if (bk_flash_safe_erase_4k(BK_CRASH_REC_ADDR) != 0)
        return -2;
    return bk_flash_safe_write(BK_CRASH_REC_ADDR, (const uint8_t *)&tmp, sizeof(tmp));
}

int bk_fault_load(bk_crash_record_t *rec)
{
    bk_crash_record_t tmp;
    if (!rec)
        return -1;
    if (bk_flash_safe_read(BK_CRASH_REC_ADDR, (uint8_t *)&tmp, sizeof(tmp)) != 0)
        return -2;
    if (!crash_valid(&tmp))
        return 1; /* no valid crash record */
    *rec = tmp;
    return 0;
}

int bk_fault_clear(void)
{
    return bk_flash_safe_erase_4k(BK_CRASH_REC_ADDR);
}

#ifndef BK_HOST_TEST
#include "include.h"
#include "intc.h"

extern void __real_bk_trap_udef(struct arm_registers *regs);
extern void __real_bk_trap_pabt(struct arm_registers *regs);
extern void __real_bk_trap_dabt(struct arm_registers *regs);

static volatile int s_in_fault = 0;

static void capture_and_persist(uint16_t exc_type, struct arm_registers *regs)
{
    bk_crash_record_t rec;
    if (s_in_fault)
        return;
    s_in_fault = 1;
    memset(&rec, 0, sizeof(rec));
    rec.exc_type = exc_type;
    rec.uptime_ms = s_last_uptime_ms;
    rec.last_cmd = s_last_cmd;
    if (regs) {
        rec.r[0] = regs->r0;  rec.r[1] = regs->r1;  rec.r[2] = regs->r2;
        rec.r[3] = regs->r3;  rec.r[4] = regs->r4;  rec.r[5] = regs->r5;
        rec.r[6] = regs->r6;  rec.r[7] = regs->r7;  rec.r[8] = regs->r8;
        rec.r[9] = regs->r9;  rec.r[10] = regs->r10;
        rec.r[11] = regs->fp; rec.r[12] = regs->ip;
        rec.sp = regs->sp;
        rec.lr = regs->lr;
        rec.pc = regs->pc;
        rec.spsr = regs->spsr;
    }
    (void)bk_fault_save(&rec);
}

void __wrap_bk_trap_udef(struct arm_registers *regs)
{
    capture_and_persist(BK_EXC_UDEF, regs);
    __real_bk_trap_udef(regs);
}

void __wrap_bk_trap_pabt(struct arm_registers *regs)
{
    capture_and_persist(BK_EXC_PABT, regs);
    __real_bk_trap_pabt(regs);
}

void __wrap_bk_trap_dabt(struct arm_registers *regs)
{
    capture_and_persist(BK_EXC_DABT, regs);
    __real_bk_trap_dabt(regs);
}
#endif
