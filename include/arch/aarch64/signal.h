#ifndef BOAROS_ARCH_AARCH64_SIGNAL_H
#define BOAROS_ARCH_AARCH64_SIGNAL_H

struct arch_trap_frame;
struct kernel_task;

void aarch64_signal_prepare_return(struct kernel_task *, struct arch_trap_frame *);
void aarch64_signal_restore(struct kernel_task *, struct arch_trap_frame *);

#endif
