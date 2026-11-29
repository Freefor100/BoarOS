#include <arch/riscv/direct_map.h>
#include <arch/riscv/memory_layout.h>
#include <kernel/page.h>

#include <stdint.h>

_Static_assert(RISCV_DIRECT_MAP_SIZE - 1U <=
                   UINT64_MAX - RISCV_DIRECT_MAP_BASE,
               "RISC-V direct map must not wrap");

void *riscv_direct_map_page_access(uint64_t physical_address)
{
    return (void *)(uintptr_t)riscv_direct_map_owned(physical_address, BOAROS_PAGE_SIZE);
}

static int range_within(uint64_t offset, uint64_t size, uint64_t limit)
{
    return size != 0U && offset < limit && size <= limit - offset;
}

enum riscv_direct_map_status riscv_direct_map_pa_to_va(
    uint64_t physical_address,
    uint64_t size,
    uint64_t *virtual_address)
{
    uint64_t mapped = riscv_direct_map_owned(physical_address, size);
    if (!virtual_address || !mapped) {
        return RISCV_DIRECT_MAP_STATUS_INVALID;
    }

    *virtual_address = mapped;
    return RISCV_DIRECT_MAP_STATUS_OK;
}

enum riscv_direct_map_status riscv_direct_map_va_to_pa(
    uint64_t virtual_address,
    uint64_t size,
    uint64_t *physical_address)
{
    uint64_t offset;

    if (physical_address == 0 || virtual_address < RISCV_DIRECT_MAP_BASE) {
        return RISCV_DIRECT_MAP_STATUS_INVALID;
    }
    offset = virtual_address - RISCV_DIRECT_MAP_BASE;
    if (!range_within(offset, size, RISCV_DIRECT_MAP_SIZE)) {
        return RISCV_DIRECT_MAP_STATUS_INVALID;
    }

    *physical_address = offset;
    return RISCV_DIRECT_MAP_STATUS_OK;
}

extern unsigned char __kernel_start[];
extern unsigned char __kernel_end[];

/* 重定位前由启动路径绑定：ABS 链接符号不能做 PC 相对引用。 */
static uint64_t image_load_offset;

void riscv_image_bind_load_offset(uint64_t offset)
{
    image_load_offset = offset;
}

enum riscv_direct_map_status riscv_image_va_to_pa(
    uint64_t virtual_address,
    uint64_t size,
    uint64_t *physical_address)
{
    uint64_t start = (uint64_t)(uintptr_t)__kernel_start;
    uint64_t end = (uint64_t)(uintptr_t)__kernel_end;

    if (image_load_offset == 0 || physical_address == 0 || size == 0 ||
        virtual_address < start || virtual_address >= end ||
        size > end - virtual_address) {
        return RISCV_DIRECT_MAP_STATUS_INVALID;
    }
    *physical_address = virtual_address - image_load_offset;
    return RISCV_DIRECT_MAP_STATUS_OK;
}

int arch_dma_image_address(uint64_t address,uint64_t size,uint64_t *physical)
{ return riscv_image_va_to_pa(address,size,physical)==RISCV_DIRECT_MAP_STATUS_OK; }
