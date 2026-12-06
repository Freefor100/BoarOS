#ifndef BOAROS_ARCH_AARCH64_TASK_H
#define BOAROS_ARCH_AARCH64_TASK_H

#include <arch/aarch64/mmu.h>
#include <arch/aarch64/gcs.h>
#include <arch/aarch64/hwdebug.h>
#include <arch/aarch64/pauth.h>
#include <arch/aarch64/pmu.h>
#include <arch/aarch64/switch.h>
#include <arch/aarch64/user.h>
#include <arch/aarch64/sme.h>

#define ARCH_KERNEL_STACK_WINDOW_BASE AARCH64_KERNEL_STACK_WINDOW_BASE
#define ARCH_KERNEL_STACK_WINDOW_SIZE AARCH64_KERNEL_STACK_WINDOW_SIZE
#define ARCH_KERNEL_STACK_SLOT_SIZE AARCH64_KERNEL_STACK_SLOT_SIZE
#define ARCH_TRAP_FRAME_SIZE 832
#define ARCH_DIRECT_MAP_STATUS_OK 0
#define AARCH64_NT_ARM_TLS 0x401
#define AARCH64_NT_ARM_FPMR 0x40e

struct aarch64_sve_buffer;
struct arch_fpu_state {
    struct aarch64_fpsimd_state *image;
    struct aarch64_sve_buffer *sve;
    uint64_t fpmr;
    uint16_t sve_vl, sve_onexec;
    uint8_t sve_live, sve_inherit, signal_restore_pending, has_fpmr;
    struct aarch64_sme_state sme;
};

struct arch_thread_state {
    uintptr_t kernel_sp, user_sp;
    uint64_t user_mode, page_root;
    struct aarch64_pauth_state pauth;
    struct aarch64_gcs_state gcs;
    struct aarch64_pmu_counts pmu;
    unsigned tagged_addr_ctrl;
    unsigned mte_async_fault;
    unsigned debug_flags;
    struct aarch64_hwdebug *hwdebug;
    struct aarch64_breakpoint_event *breakpoint_events;
    uint64_t debug_generation;
    uint8_t debug_reserved[2], debug_replay_banks;
};

struct arch_trap_frame {
    struct aarch64_user_frame user;
    uintptr_t task;
    /* Only user tasks reserve this space on their owned kernel stack. */
    struct aarch64_fpsimd_state fpsimd;
} __attribute__((aligned(16)));

_Static_assert(sizeof(struct arch_trap_frame) == ARCH_TRAP_FRAME_SIZE, "AArch64 task trap frame");

enum arch_context_status { ARCH_CONTEXT_STATUS_OK, ARCH_CONTEXT_STATUS_INVALID_ARGUMENT };

enum arch_context_status arch_context_init(struct arch_switch_context *, uintptr_t stack,
    void (*entry)(void *), void *argument, void *task);
enum arch_context_status arch_context_init_user(struct arch_switch_context *, uintptr_t frame, void *task);
void arch_fpu_switch(struct arch_fpu_state *previous, struct arch_fpu_state *next);
void aarch64_task_fp_save(struct arch_fpu_state *);
void arch_process_prepare_initial(struct kernel_task *, uintptr_t entry, uintptr_t stack, uintptr_t tls);
void arch_process_prepare_exec(struct kernel_task *, uintptr_t entry, uintptr_t stack, uintptr_t tls);
enum kernel_scheduler_status arch_process_prepare_clone(struct kernel_task *, struct kernel_task *,
    const struct arch_trap_frame *, uint64_t stack, int set_tls, uint64_t tls);
int arch_direct_map_va_to_pa(uint64_t address, uint64_t size, uint64_t *physical);

static inline uint64_t arch_thread_mm(const struct arch_thread_state *thread)
{ return thread->page_root; }
static inline void arch_thread_set_mm(struct arch_thread_state *thread, uint64_t root)
{ thread->page_root = root; }
static inline uintptr_t arch_frame_pc(const struct arch_trap_frame *frame)
{ return frame->user.pc; }
static inline uintptr_t arch_frame_task(const struct arch_trap_frame *frame)
{ return frame->task; }

static inline unsigned aarch64_debug_flags(const struct arch_thread_state *thread)
{ return __atomic_load_n(&thread->debug_flags, __ATOMIC_RELAXED); }

static inline unsigned aarch64_debug_single_step(const struct arch_thread_state *thread)
{ return aarch64_debug_flags(thread) & AARCH64_DEBUG_STEP; }

static inline void aarch64_debug_set_step(struct arch_thread_state *thread, int enable)
{
    if (enable) __atomic_fetch_or(&thread->debug_flags, AARCH64_DEBUG_STEP, __ATOMIC_RELAXED);
    else __atomic_fetch_and(&thread->debug_flags, ~AARCH64_DEBUG_STEP, __ATOMIC_RELAXED);
}

static inline uint64_t aarch64_debug_step_pstate(const struct arch_thread_state *thread, uint64_t pstate)
{
    return (pstate & ~(uint64_t)AARCH64_PSTATE_SS) |
        (aarch64_debug_single_step(thread) ? AARCH64_PSTATE_SS : 0);
}

#endif
