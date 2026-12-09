#include <arch/loongarch/uaccess.h>
#include <arch/task.h>
#include <arch/mmu.h>

struct la_uaccess_recovery {
    uintptr_t instruction;
    uintptr_t recovery;
};

extern const struct la_uaccess_recovery la_uaccess_fixups_start[];
extern const struct la_uaccess_recovery la_uaccess_fixups_end[];

int la_uaccess_fault(struct arch_trap_frame *frame)
{
    uint64_t code = (frame->estat >> 16) & 63U;
    if (frame->badv >= ARCH_MMU_USER_LIMIT ||
        (code != 1U && code != 2U && code != 4U && code != 5U &&
         code != 7U && code != 8U && code != 9U))
        return 0;
    for (const struct la_uaccess_recovery *entry = la_uaccess_fixups_start;
         entry < la_uaccess_fixups_end; entry++) {
        if (frame->era != entry->instruction) continue;
        /* $t5 ($r17) carries the hardware exception code to the recovery label. */
        frame->regs[17] = code;
        frame->era = entry->recovery;
        return 1;
    }
    return 0;
}
