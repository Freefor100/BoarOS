#ifndef BOAROS_RISCV_PLIC_H
#define BOAROS_RISCV_PLIC_H
#include <stdint.h>
int riscv_plic_init(volatile void *base, uint64_t size, uint32_t context, uint32_t sources);
int riscv_plic_register(uint32_t source, void (*handle)(void *), void *owner);
void riscv_plic_unregister(uint32_t source, void *owner);
void riscv_plic_dispatch(void);
int riscv_plic_in_interrupt(void);
struct dtb_irq_info;
struct dtb_cpu_info;
int riscv_aia_init(const struct dtb_irq_info *, const struct dtb_cpu_info *);
int riscv_imsic_enabled(void);
void riscv_imsic_cpu_enable(void);
uint32_t riscv_imsic_map(void *, uint16_t, unsigned, int, void (*)(void *), void *, uint64_t *, uint32_t *);
void riscv_imsic_unmap(void *, uint32_t, void *);
#endif
