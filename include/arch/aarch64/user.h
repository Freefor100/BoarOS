#ifndef BOAROS_ARCH_AARCH64_USER_H
#define BOAROS_ARCH_AARCH64_USER_H

#define AARCH64_USER_FRAME_SP 248
#define AARCH64_USER_FRAME_PC 256
#define AARCH64_USER_FRAME_PSTATE 264
#define AARCH64_USER_FRAME_TLS 272
#define AARCH64_USER_FRAME_ESR 280
#define AARCH64_USER_FRAME_FAR 288
/* Software event marker. Hardware never reports an all-ones ESR_EL1. */
#define AARCH64_USER_IRQ_SYNDROME (-1)
#define AARCH64_PSTATE_BTYPE 0xc00U
#define AARCH64_PSTATE_BTYPE_CALL 0x800U
#define AARCH64_PSTATE_SS    0x200000U
#define AARCH64_PSTATE_NZCV  0xf0000000U

#ifndef __ASSEMBLER__
#include <kernel/syscall.h>
#include <stddef.h>
#include <stdint.h>

struct aarch64_user_frame {
    uint64_t x[31];
    uint64_t sp, pc, pstate, tls, esr, far;
};

struct aarch64_fpsimd_state {
    uint64_t vector[32][2];
    uint64_t fpcr, fpsr;
} __attribute__((aligned(16)));

_Static_assert(offsetof(struct aarch64_fpsimd_state, fpcr) == 512, "FPSIMD registers");
_Static_assert(offsetof(struct aarch64_fpsimd_state, fpsr) == 520, "FPSIMD status");

_Static_assert(offsetof(struct aarch64_user_frame, sp) == AARCH64_USER_FRAME_SP, "user SP");
_Static_assert(offsetof(struct aarch64_user_frame, pc) == AARCH64_USER_FRAME_PC, "user PC");
_Static_assert(offsetof(struct aarch64_user_frame, pstate) == AARCH64_USER_FRAME_PSTATE, "user PSTATE");
_Static_assert(offsetof(struct aarch64_user_frame, tls) == AARCH64_USER_FRAME_TLS, "user TLS");
_Static_assert(offsetof(struct aarch64_user_frame, esr) == AARCH64_USER_FRAME_ESR, "user ESR");
_Static_assert(offsetof(struct aarch64_user_frame, far) == AARCH64_USER_FRAME_FAR, "user FAR");

/* Enter EL0 with a trusted integer frame. The next exception or IRQ
 * updates the same frame and returns on the original kernel stack. */
void aarch64_user_resume(struct aarch64_user_frame *, uint64_t root,
                         struct aarch64_fpsimd_state *);
/* Caller has installed the page-table root and FP state and masked local interrupts. */
void aarch64_user_enter_current(struct aarch64_user_frame *, unsigned debug_flags);
void aarch64_user_forget_fpsimd(struct aarch64_fpsimd_state *);
static inline int aarch64_user_syscall_frame_valid(const struct aarch64_user_frame *frame)
{
    return frame->esr >> 26 == 0x15 && !(frame->pstate & 15);
}

static inline int aarch64_user_syscall_request(const struct aarch64_user_frame *frame,
                                               struct kernel_syscall_request *request)
{
    if (!aarch64_user_syscall_frame_valid(frame)) return 0;
    *request = (struct kernel_syscall_request){
        .number = (uint32_t)frame->x[8],
        .arguments = {frame->x[0], frame->x[1], frame->x[2], frame->x[3], frame->x[4], frame->x[5]},
        .user_sp = frame->sp,
        .instruction_pointer = frame->pc,
    };
    return 1;
}
/* Lower-EL translation or permission fault with a valid fault address.
 * Returns one of ARCH_MMU_READ, ARCH_MMU_WRITE and ARCH_MMU_EXECUTE in access. */
int aarch64_user_fault_request(const struct aarch64_user_frame *, uint64_t *address, uint32_t *access);
#endif
#endif
