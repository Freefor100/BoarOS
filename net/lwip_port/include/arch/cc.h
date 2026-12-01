#ifndef BOAROS_LWIP_ARCH_CC_H
#define BOAROS_LWIP_ARCH_CC_H

#include <stdint.h>

#ifdef BOAROS_LWIP_SHARED_MEMORY
typedef uintptr_t sys_prot_t;
#endif
#define BYTE_ORDER LITTLE_ENDIAN
#if defined(__riscv)
/* Baseline RV64 has no byte-reversal instruction. The shift-and-mask
 * expression also lets constant fields fold without a compiler helper. */
static inline uint32_t boaros_lwip_swap32(uint32_t field)
{
    return ((field & 0xffUL) << 24) | ((field & 0xff00UL) << 8) |
           ((field & 0xff0000UL) >> 8) | ((field & 0xff000000UL) >> 24);
}
#define lwip_htons(x) __builtin_bswap16((uint16_t)(x))
#define lwip_htonl(x) boaros_lwip_swap32((uint32_t)(x))
#elif defined(__loongarch__)
/* Convert network-order fields with native byte-reversal instructions. */
#define lwip_htons(x) __builtin_bswap16((uint16_t)(x))
#define lwip_htonl(x) __builtin_bswap32((uint32_t)(x))
#endif
#define LWIP_NO_CTYPE_H 1
#define LWIP_NO_LIMITS_H 1
#define LWIP_NO_UNISTD_H 1
#define INT_MAX __INT_MAX__
#define LWIP_PLATFORM_DIAG(message) ((void)0)
#define LWIP_PLATFORM_ASSERT(message) __builtin_trap()
#define LWIP_RAND() boaros_lwip_random()
#define LWIP_CHKSUM(data, length) boaros_lwip_internet_sum((data), (length))
#define LWIP_CHKSUM_COPY(dst, src, len) boaros_lwip_internet_copy_sum((dst), (src), (len))

unsigned int boaros_lwip_random(void);
uint16_t boaros_lwip_internet_sum(const void *data, int length);
uint16_t boaros_lwip_internet_copy_sum(void *dst, const void *src, uint16_t length);

#endif
