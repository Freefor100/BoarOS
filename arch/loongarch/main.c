#include <platform/loongarch_virt.h>
#include <kernel/boot_logo.h>
#include <kernel/physical_page.h>
#include <kernel/page.h>
#include <arch/mmu.h>
#include <arch/timer.h>
#include <kernel/time.h>
#include <platform/loongarch_rtc.h>
#include <kernel/scheduler.h>
#include <kernel/cpu.h>
#include <kernel/cost.h>
#include <arch/loongarch/smp.h>
void la_trap_initialize(void);
void la_boot_tasks(struct physical_page_allocator *);
extern unsigned char __boot_stack_bottom[], __boot_stack_top[];
#if BOAROS_LA_CONTRACT
void la_heap_contract(struct physical_page_allocator *);
void la_mmu_contract(struct physical_page_allocator *);
void la_stack_window_contract(struct physical_page_allocator *);
#endif
static struct physical_page_allocator allocator;
extern unsigned char __kernel_start[], __kernel_end[];
void la_kernel_main(uint64_t systab, uint64_t cmdline)
{
    uint64_t cpu_id;
    __asm__ volatile("csrrd %0, 0x20" : "=r"(cpu_id));
    kernel_cpu_boot_initialize(cpu_id & 0x7ffU);
    la_virt_puts(boaros_boot_logo);
    la_virt_puts("BoarOS: LA64 QEMU virt, 16 KiB pages\n");
    la_trap_initialize();
    struct boot_memory_layout layout;
    if (!la_virt_boot_memory(systab, cmdline, (uintptr_t)__kernel_start - LA_DIRECT_BASE,
        (uintptr_t)__kernel_end - LA_DIRECT_BASE, &layout)) la_virt_fatal("boot memory");
    enum physical_page_status status = physical_page_allocator_init(&allocator, &layout);
    la_virt_puts("allocator init="); la_virt_hex(status); la_virt_puts(" ranges="); la_virt_hex(layout.usable_count); la_virt_puts("\n");
    if (status != PHYSICAL_PAGE_STATUS_OK) la_virt_fatal("allocator init");
    if (la_mmu_direct_map_initialize(&allocator, &layout) != ARCH_MMU_STATUS_OK)
        la_virt_fatal("paged physical map");
    status = physical_page_allocator_bind_access(&allocator, la_virt_page_access);
    if (status != PHYSICAL_PAGE_STATUS_OK) la_virt_fatal("allocator access");
    status = physical_page_allocator_finalize(&allocator);
    la_virt_puts("allocator finalize="); la_virt_hex(status); la_virt_puts("\n");
    if (status != PHYSICAL_PAGE_STATUS_OK) la_virt_fatal("allocator finalize");
#if BOAROS_LA_CONTRACT
    uint64_t before = physical_page_available(&allocator), page;
    if (physical_page_allocate(&allocator, &page) != PHYSICAL_PAGE_STATUS_OK) la_virt_fatal("allocate");
    uint64_t *data = la_virt_page_access(page);
    for (unsigned i = 0; i < BOAROS_PAGE_SIZE/8; i++) data[i] = page ^ i;
    for (unsigned i = 0; i < BOAROS_PAGE_SIZE/8; i++) if (data[i] != (page ^ i)) la_virt_fatal("RAM contents");
    if (physical_page_release(&allocator, page) != PHYSICAL_PAGE_STATUS_OK ||
        physical_page_available(&allocator) != before) la_virt_fatal("page recovery");
    la_virt_puts("LA boot contracts passed; available pages="); la_virt_hex(before); la_virt_puts("\n");
    la_heap_contract(&allocator);
#endif
    la_mmu_initialize();
#if BOAROS_LA_CONTRACT
    la_mmu_contract(&allocator);
#endif
    if(la_mmu_kernel_window_initialize(&allocator)!=ARCH_MMU_STATUS_OK)la_virt_fatal("kernel stack page tables");
#if BOAROS_LA_CONTRACT
    la_stack_window_contract(&allocator);
#endif
    uint64_t realtime=0;
#if BOAROS_COST_DIAGNOSTICS
    kernel_cost_set_timebase(la_timer_frequency());
#endif
    int rtc=la_virt_rtc_initialize(&realtime);
    la_virt_puts(rtc ? "LA RTC unavailable; realtime uses boot-relative epoch\n" : "LA RTC UTC seconds resolution=1 boot-ns=");
    if(!rtc){la_virt_hex(realtime);la_virt_puts("\n");}
    if (kernel_time_init(la_timer_frequency(),rtc?0:&realtime)!=KERNEL_TIME_STATUS_OK ||
        kernel_scheduler_init(&allocator,(uintptr_t)__boot_stack_bottom,(uintptr_t)__boot_stack_top)!=KERNEL_SCHEDULER_STATUS_OK) la_virt_fatal("scheduler init");
#if BOAROS_MAX_CPUS > 1
    la_smp_start(la_timer_frequency());
#endif
    la_boot_tasks(&allocator);
    la_virt_shutdown();
}
