#ifndef BOAROS_ARCH_BUS_H
#define BOAROS_ARCH_BUS_H
#include <stdint.h>
/* Only permanent kernel-image RAM may be borrowed for NIC SG DMA. */
int arch_dma_image_address(uint64_t,uint64_t,uint64_t *);
/* Publication/completion barriers are CPU facts; transport supplies bus accesses. */
static inline void arch_dma_barrier(void)
{
#if defined(BOAROS_ARCH_LOONGARCH)
    __asm__ volatile("dbar 0" ::: "memory");
#elif defined(BOAROS_ARCH_AARCH64)
    __asm__ volatile("dmb osh" ::: "memory");
#else
    __asm__ volatile("fence rw, rw" ::: "memory");
#endif
}
static inline void arch_io_barrier(void)
{
#if defined(BOAROS_ARCH_LOONGARCH)
    __asm__ volatile("dbar 0" ::: "memory");
#elif defined(BOAROS_ARCH_AARCH64)
    __asm__ volatile("dmb osh" ::: "memory");
#else
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif
}
#endif
